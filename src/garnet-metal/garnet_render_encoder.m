/*
 * garnet_render_encoder.m - Production RDNA4RenderEncoder ObjC ABI shell over
 * core/gm_render_compute_encode and core/gm_binding_encode: lazy VkRenderPass /
 * continuation-pass lifecycle (allowing pre-pass texture layout transitions),
 * full Vulkan 1.3 + EDS3 dynamic depth/stencil/raster state, persistent draw-cache
 * deduplication, unified VS+FS ABI v4 Set-0/Set-1 binding, indexed & indirect draws,
 * read-only NoCopy enforcement, counter sampling, and occlusion query pool management.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_gl_surface_pure.h"
#include "pm4/gm_pm4_gfx3d.h"
#include <dlfcn.h>
#include <string.h>

typedef int (*gm_radv_export_gfx3d_pm4_v1_fn)(VkDevice device, VkPipeline pipeline,
                                              radv_darwin_gfx3d_pso_v1 *out);
typedef int (*gm_radv_export_surface_pm4_v1_fn)(VkDevice device, VkImageView image_view,
                                                uint32_t aspect_flags,
                                                radv_darwin_surface_desc_v1 *out);
static gm_radv_export_gfx3d_pm4_v1_fn g_radvExportGfx3dPm4V1 = NULL;
static gm_radv_export_surface_pm4_v1_fn g_radvExportSurfacePm4V1 = NULL;

@interface RDNA4CommandBuffer (GarnetRenderEncoderCrossTU)
- (uint64_t)rdna4LogBufferAddress;
- (RDNA4RenderScratch *)rdna4AcquireRenderScratch:(BOOL *)ownedOut;
- (void)rdna4ReleaseRenderScratch:(RDNA4RenderScratch *)sc owned:(BOOL)owned;
@end

static PFN_vkCreateRenderPass2 g_vkCreateRenderPass2 = NULL;
static PFN_vkCmdBindVertexBuffers2 g_vkCmdBindVertexBuffers2 = NULL;
static pthread_once_t g_renderExtProcsOnce = PTHREAD_ONCE_INIT;

static void gm_render_resolve_ext_procs(void) {
    if (!RDNA4R.ok || !vkGetDeviceProcAddr) return;
    g_vkCreateRenderPass2 = (PFN_vkCreateRenderPass2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCreateRenderPass2");
    if (!g_vkCreateRenderPass2) {
        g_vkCreateRenderPass2 = (PFN_vkCreateRenderPass2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCreateRenderPass2KHR");
    }
    g_vkCmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdBindVertexBuffers2");
    if (!g_vkCmdBindVertexBuffers2) {
        g_vkCmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdBindVertexBuffers2EXT");
    }
    if (RDNA4R.coreDev.vk.radv_export_compute_pm4_v1) {
        Dl_info dli;
        memset(&dli, 0, sizeof(dli));
        if (dladdr((const void *)RDNA4R.coreDev.vk.radv_export_compute_pm4_v1, &dli) && dli.dli_fname) {
            void *h = dlopen(dli.dli_fname, RTLD_NOLOAD | RTLD_LOCAL);
            if (h) {
                g_radvExportGfx3dPm4V1 =
                    (gm_radv_export_gfx3d_pm4_v1_fn)dlsym(h, "radv_darwin_export_gfx3d_pm4_v1");
                g_radvExportSurfacePm4V1 =
                    (gm_radv_export_surface_pm4_v1_fn)dlsym(h, "radv_darwin_export_surface_pm4_v1");
                dlclose(h);
            }
        }
    }
}

static gm_mtl_ms_depth_resolve_filter_t gm_mtl_depth_resolve_filter_to_dr(NSUInteger f) {
    if (f == 1u) return GM_MTL_DEPTH_RESOLVE_MIN;
    if (f == 2u) return GM_MTL_DEPTH_RESOLVE_MAX;
    return GM_MTL_DEPTH_RESOLVE_SAMPLE0;
}

static VkResolveModeFlagBits gm_mtl_depth_resolve_mode_vk(NSUInteger f) {
    if (f == 1u) return VK_RESOLVE_MODE_MIN_BIT;
    if (f == 2u) return VK_RESOLVE_MODE_MAX_BIT;
    return VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
}

static inline uint64_t gm_render_log_buffer_addr(RDNA4CommandBuffer *cb) {
    if (cb && [cb respondsToSelector:@selector(rdna4LogBufferAddress)]) {
        return [cb rdna4LogBufferAddress];
    }
    return 0ull;
}

static inline BOOL gm_render_counter_index_ok(RDNA4CounterSampleBuffer *csb, NSUInteger idx) {
    return (idx == MTLCounterDontSample || idx < (NSUInteger)csb->_state.sample_count) ? YES : NO;
}

static inline void gm_render_stage_set_tex(RDNA4StageState *st, uint32_t idx, RDNA4Texture *t) {
    if (!st || idx >= 128u) return;
    st->tex[idx] = t;
    if (idx < 64u) {
        if (t) st->texMaskLo |= (1ull << idx);
        else st->texMaskLo &= ~(1ull << idx);
    } else {
        if (t) st->texMaskHi |= (1ull << (idx - 64u));
        else st->texMaskHi &= ~(1ull << (idx - 64u));
    }
}

static inline void gm_render_stage_set_smp(RDNA4StageState *st, uint32_t idx, RDNA4SamplerState *s) {
    if (!st || idx >= 16u) return;
    st->smp[idx] = s;
    if (s) st->smpMask |= (1u << idx);
    else st->smpMask &= ~(1u << idx);
}

static void gm_render_stage_seed_from_slots(RDNA4StageState *st, const gm_stage_slots_t *slots, id dev) {
    if (!st || !slots) return;
    memset(st, 0, sizeof(*st));
    for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS && i < 31u; ++i) {
        if (((slots->buf_mask >> i) & 1u) && slots->bufs[i].buf_id) {
            RDNA4Buffer *b = (__bridge RDNA4Buffer *)(void *)(uintptr_t)slots->bufs[i].buf_id;
            if (b && [b isKindOfClass:RDNA4Buffer.class]) {
                gm_render_stage_set_buf(st, i, b, slots->bufs[i].offset);
            }
        }
    }
    for (uint32_t i = 0u; i < GM_STAGE_MAX_TEXS && i < 128u; ++i) {
        const uint64_t mask = (i < 64u) ? slots->tex_mask_lo : slots->tex_mask_hi;
        const uint32_t bit = (i < 64u) ? i : (i - 64u);
        if (((mask >> bit) & 1ull) && slots->tex_res_ids[i]) {
            RDNA4Texture *t = rdna4_v4_lookup_texture(slots->tex_res_ids[i], dev);
            if (t) gm_render_stage_set_tex(st, i, t);
        }
    }
    for (uint32_t i = 0u; i < GM_STAGE_MAX_SAMPS && i < 16u; ++i) {
        if (((slots->samp_mask >> i) & 1u) && slots->samp_res_ids[i]) {
            RDNA4SamplerState *s = rdna4_v4_lookup_sampler(slots->samp_res_ids[i], dev);
            if (s) gm_render_stage_set_smp(st, i, s);
        }
    }
}

static inline NSNumber *gm_render_own_key(uint32_t kind, BOOL fragment, NSUInteger index) {
    return @(((uint64_t)kind << 24) | ((uint64_t)(fragment ? 1u : 0u) << 16) | (uint64_t)(index & 0xFFFFu));
}

#define GM_RP_CACHE_CAP 64u

typedef struct {
    VkDevice                  dev;
    uint32_t                  attCount;
    VkAttachmentDescription   atts[18];
    VkSubpassDescriptionFlags subFlags;
    uint32_t                  colorCount;
    VkAttachmentReference     colorRefs[8];
    bool                      hasResolve;
    VkAttachmentReference     resolveRefs[8];
    bool                      hasInput;
    VkAttachmentReference     inputRefs[8];
    bool                      hasDs;
    VkAttachmentReference     dsRef;
    uint32_t                  nDeps;
    VkSubpassDependency       deps[3];
} gm_rp_cache_key_t;

typedef struct {
    gm_rp_cache_key_t key;
    VkRenderPass      rp;
} gm_rp_cache_entry_t;

static pthread_mutex_t     g_rpCacheMu = PTHREAD_MUTEX_INITIALIZER;
static gm_rp_cache_entry_t g_rpCache[GM_RP_CACHE_CAP];
static uint32_t            g_rpCacheCount = 0u;

static VkResult gm_rp_cache_get_or_create(const VkRenderPassCreateInfo *rpci,
                                          VkRenderPass *outRp,
                                          bool *outCached) {
    *outRp = VK_NULL_HANDLE;
    *outCached = false;
    if (!rpci || !RDNA4R.ok || !RDNA4R.coreDev.vk.create_render_pass) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const bool cacheable = (rpci->pNext == NULL && rpci->flags == 0u &&
                            rpci->subpassCount == 1u && rpci->pSubpasses != NULL &&
                            rpci->attachmentCount <= 18u && rpci->dependencyCount <= 3u &&
                            rpci->pSubpasses[0].colorAttachmentCount <= 8u &&
                            rpci->pSubpasses[0].preserveAttachmentCount == 0u &&
                            (rpci->pSubpasses[0].inputAttachmentCount == 0u ||
                             rpci->pSubpasses[0].inputAttachmentCount == rpci->pSubpasses[0].colorAttachmentCount));
    if (!cacheable) {
        return RDNA4R.coreDev.vk.create_render_pass(RDNA4R.dev, rpci, NULL, outRp);
    }

    gm_rp_cache_key_t key;
    memset(&key, 0, sizeof(key));
    key.dev = RDNA4R.dev;
    key.attCount = rpci->attachmentCount;
    if (key.attCount > 0u) {
        memcpy(key.atts, rpci->pAttachments, key.attCount * sizeof(VkAttachmentDescription));
    }
    const VkSubpassDescription *sub = &rpci->pSubpasses[0];
    key.subFlags = sub->flags;
    key.colorCount = sub->colorAttachmentCount;
    if (key.colorCount > 0u && sub->pColorAttachments) {
        memcpy(key.colorRefs, sub->pColorAttachments, key.colorCount * sizeof(VkAttachmentReference));
    }
    if (key.colorCount > 0u && sub->pResolveAttachments) {
        key.hasResolve = true;
        memcpy(key.resolveRefs, sub->pResolveAttachments, key.colorCount * sizeof(VkAttachmentReference));
    }
    if (sub->inputAttachmentCount > 0u && sub->pInputAttachments) {
        key.hasInput = true;
        memcpy(key.inputRefs, sub->pInputAttachments, sub->inputAttachmentCount * sizeof(VkAttachmentReference));
    }
    if (sub->pDepthStencilAttachment) {
        key.hasDs = true;
        key.dsRef = *sub->pDepthStencilAttachment;
    }
    key.nDeps = rpci->dependencyCount;
    if (key.nDeps > 0u && rpci->pDependencies) {
        memcpy(key.deps, rpci->pDependencies, key.nDeps * sizeof(VkSubpassDependency));
    }

    pthread_mutex_lock(&g_rpCacheMu);
    for (uint32_t i = 0u; i < g_rpCacheCount; ++i) {
        if (memcmp(&g_rpCache[i].key, &key, sizeof(key)) == 0) {
            *outRp = g_rpCache[i].rp;
            *outCached = true;
            pthread_mutex_unlock(&g_rpCacheMu);
            return VK_SUCCESS;
        }
    }
    pthread_mutex_unlock(&g_rpCacheMu);

    VkRenderPass created = VK_NULL_HANDLE;
    VkResult r = RDNA4R.coreDev.vk.create_render_pass(RDNA4R.dev, rpci, NULL, &created);
    if (r != VK_SUCCESS || created == VK_NULL_HANDLE) return r;

    pthread_mutex_lock(&g_rpCacheMu);
    for (uint32_t i = 0u; i < g_rpCacheCount; ++i) {
        if (memcmp(&g_rpCache[i].key, &key, sizeof(key)) == 0) {
            *outRp = g_rpCache[i].rp;
            *outCached = true;
            pthread_mutex_unlock(&g_rpCacheMu);
            if (RDNA4R.coreDev.vk.destroy_render_pass) {
                RDNA4R.coreDev.vk.destroy_render_pass(RDNA4R.dev, created, NULL);
            }
            return VK_SUCCESS;
        }
    }
    if (g_rpCacheCount < GM_RP_CACHE_CAP) {
        g_rpCache[g_rpCacheCount].key = key;
        g_rpCache[g_rpCacheCount].rp = created;
        g_rpCacheCount++;
        *outRp = created;
        *outCached = true;
    } else {
        *outRp = created;
        *outCached = false;
    }
    pthread_mutex_unlock(&g_rpCacheMu);
    return VK_SUCCESS;
}

static VkAttachmentLoadOp gm_mtl_load_op(MTLLoadAction a) {
    switch (a) {
    case MTLLoadActionLoad:  return VK_ATTACHMENT_LOAD_OP_LOAD;
    case MTLLoadActionClear: return VK_ATTACHMENT_LOAD_OP_CLEAR;
    default:                 return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
}

static VkAttachmentStoreOp gm_mtl_store_op(MTLStoreAction a, BOOL hasResolve) {
    return gm_store_action_vk((uint32_t)a, hasResolve ? true : false);
}

static gm_mtl_load_action_t gm_mtl_load_to_dr(MTLLoadAction a) {
    switch (a) {
    case MTLLoadActionLoad:  return GM_MTL_LOAD_LOAD;
    case MTLLoadActionClear: return GM_MTL_LOAD_CLEAR;
    default:                 return GM_MTL_LOAD_DONT_CARE;
    }
}

static gm_mtl_store_action_t gm_mtl_store_to_dr(MTLStoreAction a) {
    switch (a) {
    case MTLStoreActionStore:                      return GM_MTL_STORE_STORE;
    case MTLStoreActionMultisampleResolve:         return GM_MTL_STORE_MS_RESOLVE;
    case MTLStoreActionStoreAndMultisampleResolve: return GM_MTL_STORE_STORE_AND_MS_RESOLVE;
    case MTLStoreActionUnknown:                    return GM_MTL_STORE_UNKNOWN;
    case MTLStoreActionCustomSampleDepthStore:     return GM_MTL_STORE_CUSTOM_SAMPLE_DEPTH;
    default:                                       return GM_MTL_STORE_DONT_CARE;
    }
}

static gm_pm4_ws2d_blend_t gm_blend_to_ws2d(const VkPipelineColorBlendAttachmentState *b) {
    if (!b || b->blendEnable == VK_FALSE) return GM_PM4_WS2D_BLEND_OPAQUE;
    if (b->colorBlendOp == VK_BLEND_OP_ADD && b->alphaBlendOp == VK_BLEND_OP_ADD) {
        if (b->srcColorBlendFactor == VK_BLEND_FACTOR_ONE &&
            b->dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) {
            return GM_PM4_WS2D_BLEND_PREMUL_SRC_OVER;
        }
        if (b->srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA &&
            b->dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA) {
            return GM_PM4_WS2D_BLEND_SRC_OVER;
        }
    }
    return GM_PM4_WS2D_BLEND_CUSTOM;
}

static inline void gm_stage_cache_tex_meta(gm_stage_slots_t *slots, uint32_t idx, RDNA4Texture *t) {
    if (!t) {
        memset(&slots->tex_meta[idx], 0, sizeof(slots->tex_meta[idx]));
        return;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
    slots->tex_meta[idx].levels = (uint32_t)(t->_mips ?: 1);
    slots->tex_meta[idx].level_base = rdna4_v4_texture_level_base(t);
    slots->tex_meta[idx].int_channels = rdna4x_v4_query_int_channels(xl, (uint32_t)t->_pf);
    slots->tex_meta[idx].bicubic = rdna4x_v4_query_bicubic_texels(xl, (uint32_t)t->_pf, t->_swizzlePacked);
}

static inline gm_draw_dyn_procs_t gm_render_dyn_procs(void) {
    return (gm_draw_dyn_procs_t){
        .cmd_set_cull_mode = RDNA4R.cmdSetCullMode,
        .cmd_set_front_face = RDNA4R.cmdSetFrontFace,
        .cmd_set_primitive_topology = RDNA4R.cmdSetPrimitiveTopology,
        .cmd_set_primitive_restart_enable = RDNA4R.cmdSetPrimitiveRestartEnable,
        .cmd_set_polygon_mode = RDNA4R.cmdSetPolygonMode,
        .cmd_set_depth_clamp_enable = RDNA4R.cmdSetDepthClampEnable,
        .cmd_set_depth_clip_enable = RDNA4R.cmdSetDepthClipEnable,
        .cmd_set_depth_test_enable = RDNA4R.cmdSetDepthTestEnable,
        .cmd_set_depth_write_enable = rdna4_vkCmdSetDepthWriteEnable,
        .cmd_set_depth_compare_op = rdna4_vkCmdSetDepthCompareOp,
        .cmd_set_stencil_test_enable = rdna4_vkCmdSetStencilTestEnable,
        .cmd_set_stencil_op = RDNA4R.cmdSetStencilOp,
        .cmd_set_logic_op_enable = RDNA4R.cmdSetLogicOpEnable,
        .cmd_set_logic_op = RDNA4R.cmdSetLogicOp,
        .cmd_set_provoking_vertex_mode = RDNA4R.cmdSetProvokingVertexMode,
        .cmd_set_sample_mask = RDNA4R.cmdSetSampleMask,
    };
}

typedef struct {
    BOOL active;
    BOOL yInvert;
    uint32_t srcSlice;
    uint32_t srcLevel;
    uint32_t dstSlice;
    uint32_t dstLevel;
    VkImageAspectFlags aspect;
} GMRenderYInvMeta;

static inline VkViewport gm_mtl_to_vk_viewport(MTLViewport vp) {
    return (VkViewport){
        .x = (float)vp.originX,
        .y = (float)(vp.originY + vp.height),
        .width = (float)vp.width,
        .height = -(float)vp.height,
        .minDepth = (float)vp.znear,
        .maxDepth = (float)vp.zfar,
    };
}

static inline VkRect2D gm_mtl_to_vk_scissor(MTLScissorRect r) {
    return (VkRect2D){ { (int32_t)r.x, (int32_t)r.y }, { (uint32_t)r.width, (uint32_t)r.height } };
}

static inline gm_pm4_gfx3d_load_op_t gm_dr_load_to_gfx3d(gm_mtl_load_action_t a) {
    if (a == GM_MTL_LOAD_LOAD) return GM_PM4_GFX3D_LOAD_LOAD;
    if (a == GM_MTL_LOAD_CLEAR) return GM_PM4_GFX3D_LOAD_CLEAR;
    return GM_PM4_GFX3D_LOAD_DONT_CARE;
}

static inline gm_pm4_gfx3d_store_op_t gm_dr_store_to_gfx3d(gm_mtl_store_action_t a) {
    if (a == GM_MTL_STORE_STORE) return GM_PM4_GFX3D_STORE_STORE;
    if (a == GM_MTL_STORE_MS_RESOLVE) return GM_PM4_GFX3D_STORE_RESOLVE;
    if (a == GM_MTL_STORE_STORE_AND_MS_RESOLVE) return GM_PM4_GFX3D_STORE_STORE_AND_RESOLVE;
    return GM_PM4_GFX3D_STORE_DONT_CARE;
}

static inline gm_pm4_gfx3d_topology_t gm_mtl_prim_to_gfx3d(MTLPrimitiveType t) {
    switch (t) {
        case MTLPrimitiveTypePoint:         return GM_PM4_GFX3D_TOPO_POINT_LIST;
        case MTLPrimitiveTypeLine:          return GM_PM4_GFX3D_TOPO_LINE_LIST;
        case MTLPrimitiveTypeLineStrip:     return GM_PM4_GFX3D_TOPO_LINE_STRIP;
        case MTLPrimitiveTypeTriangle:      return GM_PM4_GFX3D_TOPO_TRIANGLE_LIST;
        case MTLPrimitiveTypeTriangleStrip: return GM_PM4_GFX3D_TOPO_TRIANGLE_STRIP;
        default:                            return GM_PM4_GFX3D_TOPO_PATCH_LIST;
    }
}

@implementation RDNA4RenderEncoder {
    RDNA4RenderScratch *_sc;
    BOOL _scOwned;
    RDNA4RTStageSlots *_vRt;
    RDNA4RTStageSlots *_fRt;
    NSMutableDictionary<NSNumber *, id> *_ownedRes;
    BOOL _resSnapDirty;
    RDNA4CounterSampleBuffer *_csbEnd[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    NSUInteger _csbEndV[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    NSUInteger _csbEndF[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    uint32_t _nCsbEnd;
    BOOL _visAccumulate;
    NSMutableSet<RDNA4Texture *> *_passBoundTexs;
    NSMutableSet<RDNA4Texture *> *_passWrittenTexs;
    BOOL _hasDsResolve;
    VkAttachmentDescription _dsResolveAttDesc;
    VkAttachmentReference _dsResolveRef;
    VkResolveModeFlagBits _depthResolveMode;
    VkResolveModeFlagBits _stencilResolveMode;
    VkImageView _attViews[18];
    BOOL _sampleLocEmitted;
    float _lineWidth;
    float _pointSize;
    float _alphaTestRef;
    BOOL _primRestartOverride;
    BOOL _primRestartEnabled;
    NSUInteger _primRestartIndex;
    BOOL _provokingVertexActive;
    VkProvokingVertexModeEXT _provokingVertexMode;
    BOOL _viewportTransformDisabled;
    BOOL _depthCleared;
    BOOL _stencilCleared;
    RDNA4Texture *_colorAttTex[8];
    uint32_t _colorAttSlice[8];
    uint32_t _colorAttLevel[8];
    uint32_t _colorResAttIdx[8];
    RDNA4Texture *_dsAttTex;
    uint32_t _dsAttSlice;
    uint32_t _dsAttLevel;
    RDNA4Texture *_yInvColorDst[8];
    RDNA4Texture *_yInvColorTmp[8];
    GMRenderYInvMeta _yInvColorMeta[8];
    RDNA4Texture *_yInvDepthDst;
    RDNA4Texture *_yInvDepthTmp;
    GMRenderYInvMeta _yInvDepthMeta;
    RDNA4Texture *_yInvStencilDst;
    RDNA4Texture *_yInvStencilTmp;
    GMRenderYInvMeta _yInvStencilMeta;
    RDNA4Texture *_lateColorDst[8];
    GMRenderYInvMeta _lateColorMeta[8];
    gm_mtl_store_action_t _lateColorStore[8];
    RDNA4Texture *_lateDepthDst;
    GMRenderYInvMeta _lateDepthMeta;
    gm_mtl_store_action_t _lateDepthStore;
    RDNA4Texture *_lateStencilDst;
    GMRenderYInvMeta _lateStencilMeta;
    gm_mtl_store_action_t _lateStencilStore;
    RDNA4RenderPipelineState *_basePso;
    uint64_t _vAttAliasMask[2];
    uint64_t _fAttAliasMask[2];
    BOOL _passAttAliased;
    BOOL _pendingFenceBarrier;
    BOOL _gfx3dCandidate;
    BOOL _gfx3dPassBegun;
    BOOL _gfx3dSubmitted;
    BOOL _gfx3dPsoValid;
    gm_pm4_gfx3d_encoder_t *_gfx3dEnc;
    gm_pm4_gfx3d_pass_desc_t _gfx3dPass;
    radv_darwin_surface_desc_v1 _gfx3dColorSurfs[RADV_DARWIN_GFX3D_MAX_RTS];
    radv_darwin_surface_desc_v1 _gfx3dDsSurf;
    radv_darwin_gfx3d_pso_v1 _gfx3dPso;
}

+ (void)load {
    const char *n[] = { "MTLRenderCommandEncoder", "MTLRenderCommandEncoderSPI", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 3u, "RDNA4RenderEncoder");
}

- (gm_eds3_state_t *)rdna4EnsureEds3 GM_OBJC_DIRECT {
    if (!_eds3) {
        _eds3 = (gm_eds3_state_t *)calloc(1u, sizeof(gm_eds3_state_t));
        if (_eds3) gm_eds3_reset(_eds3);
    }
    return _eds3;
}

- (RDNA4RTStageSlots *)rdna4EnsureVRt GM_OBJC_DIRECT {
    if (!_vRt) _vRt = (RDNA4RTStageSlots *)calloc(1u, sizeof(RDNA4RTStageSlots));
    return _vRt;
}

- (RDNA4RTStageSlots *)rdna4EnsureFRt GM_OBJC_DIRECT {
    if (!_fRt) _fRt = (RDNA4RTStageSlots *)calloc(1u, sizeof(RDNA4RTStageSlots));
    return _fRt;
}

- (void)rdna4DisarmFailedPass:(int)errCode GM_OBJC_DIRECT {
    bool dropped = false;
    VkCommandBuffer cmd = _vkCmd;
    (void)gm_render_pass_begin_fail(_cb ? &_cb->_core : NULL, errCode, &dropped, &cmd);
    _hostWriteDropped = dropped ? YES : NO;
    _vkCmd = cmd;
    _ws2dCandidate = NO;
    _gfx3dCandidate = NO;
    _gfx3dPassBegun = NO;
    _gfx3dPsoValid = NO;
    if (_gfx3dEnc) {
        gm_pm4_gfx3d_encoder_destroy(_gfx3dEnc);
        free(_gfx3dEnc);
        _gfx3dEnc = NULL;
    }
    _attCount = 0u;
    _colorCount = 0u;
    _na = 0u;
    _hasDepthAtt = NO;
    _hasStencilAtt = NO;
    _hasResolve = NO;
    _hasDsResolve = NO;
    _hasSamplePos = NO;
    _samplePosCount = 0u;
    _nCsbEnd = 0u;
    [_passAtts removeAllObjects];
    if (_pb) {
        _pb->dr_desc.color_count = 0u;
        _pb->dr_built.color_count = 0u;
        _pb->dr_built.has_depth = false;
        _pb->dr_built.has_stencil = false;
    }
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d {
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    if (cb) {
        _pb = [cb rdna4AcquireRenderPassBuf:&_pbOwned];
    } else {
        _pb = (gm_render_pass_buf_t *)calloc(1u, sizeof(gm_render_pass_buf_t));
        _pbOwned = (_pb != NULL);
    }
    if (!_pb) {
        _ended = YES;
        [super endEncoding];
        return nil;
    }
    gm_draw_cache_reset(&_dc);
    gm_draw_dirty_init(&_dd);
    rdna4dc_enc_reset_bound(&_encCache.dc);
    _dynDirty = GARNET_DYN_ALL;
    _cull = VK_CULL_MODE_NONE;
    _front = VK_FRONT_FACE_CLOCKWISE;
    _tessFactorScale = 1.0f;
    _lineWidth = 1.0f;
    _pointSize = 1.0f;
    _alphaTestRef = 1.0f;
    _primRestartIndex = 0xFFFFFFFFu;
    _provokingVertexMode = VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
    if (RDNA4R.cmdSetProvokingVertexMode && RDNA4R.eds3ProvokingVertexMode) {
        _provokingVertexActive = YES;
        gm_draw_dirty_set_provoking_vertex(&_dd, _provokingVertexMode, true);
    }
    for (uint32_t i = 0u; i < 8u; ++i) _colorResAttIdx[i] = UINT32_MAX;
    _ampCount = 1u;
    _nvp = 1u;
    _nsr = 1u;
    _rtW = (uint32_t)(d.renderTargetWidth ?: 0);
    _rtH = (uint32_t)(d.renderTargetHeight ?: 0);
    _rtLayers = (uint32_t)(d.renderTargetArrayLength ?: 1);
    _passAtts = [NSMutableArray array];
    _passBoundTexs = [NSMutableSet set];
    _passWrittenTexs = [NSMutableSet set];
    _dsRef = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
    _dsResolveRef = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
    _hasDsResolve = NO;
    _depthResolveMode = VK_RESOLVE_MODE_NONE;
    _stencilResolveMode = VK_RESOLVE_MODE_NONE;
    memset(&_ws2dPass, 0, sizeof(_ws2dPass));
    _useDynamicRendering = gm_dr_is_enabled(&RDNA4R.coreDev) ? YES : NO;
    if (gm_eds3_is_enabled(&RDNA4R.coreDev)) (void)[self rdna4EnsureEds3];
    pthread_once(&g_renderExtProcsOnce, gm_render_resolve_ext_procs);

    if (!cb || ![cb rdna4EnsureRecording]) return self;
    _vkCmd = [cb vk];
    [cb rdna4FlushPendingBarrierForGraphics];

    const bool unifiedLayouts = gm_dr_unified_layouts_enabled(&RDNA4R.coreDev);
    const VkImageLayout colorLayout = unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const VkImageLayout dsLayout = unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    BOOL colorRO[8] = { NO };
    uint32_t colorCount = 0u;
    VkImageView views[18];
    uint32_t nAtts = 0u;
    BOOL hasResolve = NO;
    RDNA4Texture *firstColorTex = nil;

    for (NSUInteger i = 0; i < 8; ++i) {
        _colorRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
        _resolveRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
        _inputRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
        _colorAttViews[i] = VK_NULL_HANDLE;
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca.texture || ![ca.texture isKindOfClass:RDNA4Texture.class]) continue;
        RDNA4Texture *t = (RDNA4Texture *)ca.texture;
        _colorAttTex[i] = t;
        _colorAttSlice[i] = (uint32_t)ca.slice;
        _colorAttLevel[i] = (uint32_t)ca.level;
        if (i == 0u) firstColorTex = t;
        colorRO[i] = t->_hostReadOnly;
        if (colorRO[i]) _hostWriteDropped = YES;
        colorCount = (uint32_t)(i + 1u);
        [cb rdna4Retain:t];
        const uint32_t attW = (uint32_t)((t->_w >> ca.level) ?: 1);
        const uint32_t attH = (uint32_t)((t->_h >> ca.level) ?: 1);
        if (!_rtW) _rtW = attW;
        if (!_rtH) _rtH = attH;
        const BOOL fullClearOverwrite = (ca.loadAction == MTLLoadActionClear &&
                                         ca.level == 0u && ca.slice == 0u &&
                                         _rtW >= attW && _rtH >= attH);
        if (ca.storeAction != MTLStoreActionDontCare) {
            [cb rdna4IOWritten:t skipIoAccelPageon:fullClearOverwrite];
        } else if (!fullClearOverwrite) {
            [cb rdna4TouchLinearTexture:t skipIoAccelPageon:NO forWrite:NO];
        }
        [_passAtts addObject:t];
        if (!_encSamples) _encSamples = (uint32_t)(t->_samples ?: 1u);

        const RDNA4Fmt *f = rdna4_fmt(t->_pf);
        VkImageView colorView = [t rdna4AttachmentViewLevel:ca.level slice:ca.slice layerCount:_rtLayers];
        if (!f || colorView == VK_NULL_HANDLE) {
            [self rdna4DisarmFailedPass:43];
            [_cb rdna4Fail:rdna4_err(43, @"invalid color attachment view")];
            return self;
        }
        const BOOL isIos = [t rdna4IsIOS];
        const BOOL preserveOutsideClear = (isIos && ca.loadAction == MTLLoadActionClear &&
                                           (_rtW < attW || _rtH < attH));
        const BOOL needIosUpload = (ca.loadAction == MTLLoadActionLoad ||
                                    (isIos && (ca.loadAction != MTLLoadActionClear || preserveOutsideClear)));
        if (needIosUpload) {
            rdna4_cb_sync_texture_upload(cb, _vkCmd, t, NO, cb ? cb->_core.cb_id : 0ull);
        }
        const MTLLoadAction effLoadAction = (isIos && ca.loadAction == MTLLoadActionDontCare)
            ? MTLLoadActionLoad : ca.loadAction;
        VkImageLayout cLay = rdna4_use_layout(t, colorLayout);
        rdna4_tex_to(_vkCmd, t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        uint32_t ci = nAtts++;
        /* Always STORE color attachments (including MTLStorageModeMemoryless, which RADV backs
         * in DEVICE_LOCAL VRAM without a lazy heap) so mid-pass splits preserve prior draws and
         * MRT coverage buffers when the continuation pass resumes with LOAD_OP_LOAD. */
        _pb->att_descs[ci] = (VkAttachmentDescription){
            .format = f->vk,
            .samples = (VkSampleCountFlagBits)(t->_samples ?: 1),
            .loadOp = gm_mtl_load_op(effLoadAction),
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = cLay,
            .finalLayout = cLay,
        };
        views[ci] = colorView;
        _colorAttViews[i] = colorView;
        double rgba[4] = { ca.clearColor.red, ca.clearColor.green, ca.clearColor.blue, ca.clearColor.alpha };
        memset(&_pb->clears[ci], 0, sizeof(_pb->clears[ci]));
        if (!gm_intfmt_clear_value((uint32_t)t->_pf, rgba, &_pb->clears[ci].color)) {
            _pb->clears[ci].color.float32[0] = (float)rgba[(f->flags & RDNA4F_A8) ? 3 : 0];
            _pb->clears[ci].color.float32[1] = (float)rgba[1];
            _pb->clears[ci].color.float32[2] = (float)rgba[2];
            _pb->clears[ci].color.float32[3] = (float)rgba[3];
        }
        _colorRefs[i] = (VkAttachmentReference){ ci, cLay };
        _inputRefs[i] = (VkAttachmentReference){ ci, VK_IMAGE_LAYOUT_GENERAL };

        /* Preserve MSAA samples and memoryless MRT coverage buffers across potential mid-pass
         * splits on real VRAM so LOAD_OP_LOAD continuations never resume from discarded contents. */
        gm_mtl_store_action_t drColorStore = gm_mtl_store_to_dr(ca.storeAction);
        _lateColorStore[i] = drColorStore;
        drColorStore = gm_dr_split_safe_store_action(drColorStore, ca.resolveTexture != nil);
        _pb->dr_desc.color[i] = (gm_dr_color_att_desc_t){
            .view = colorView,
            .resolve_view = VK_NULL_HANDLE,
            .format = f->vk,
            .sample_count = (uint32_t)(t->_samples ?: 1),
            .load_action = gm_mtl_load_to_dr(effLoadAction),
            .store_action = drColorStore,
            .clear_color = _pb->clears[ci].color,
            .memoryless = false,
            .is_read_only = t->_hostReadOnly ? true : false,
        };

        if (ca.resolveTexture && [ca.resolveTexture isKindOfClass:RDNA4Texture.class]) {
            RDNA4Texture *rt = (RDNA4Texture *)ca.resolveTexture;
            const BOOL caYInv = ([ca respondsToSelector:NSSelectorFromString(@"yInvert")] &&
                                 ((BOOL (*)(id, SEL))objc_msgSend)(ca, NSSelectorFromString(@"yInvert"))) ? YES : NO;
            if (rt->_hostReadOnly) _hostWriteDropped = YES;
            [cb rdna4Retain:rt];
            const BOOL fullResolveOverwrite = gm_dr_is_full_resolve_overwrite(
                gm_mtl_store_to_dr(ca.storeAction),
                (uint32_t)ca.resolveLevel, (uint32_t)ca.resolveSlice,
                _rtW, _rtH, (uint32_t)rt->_w, (uint32_t)rt->_h) ? YES : NO;
            [cb rdna4IOWritten:rt skipIoAccelPageon:fullResolveOverwrite];
            [_passAtts addObject:rt];
            RDNA4Texture *passResTex = rt;
            uint32_t passResLevel = (uint32_t)ca.resolveLevel;
            uint32_t passResSlice = (uint32_t)ca.resolveSlice;
            if (caYInv) {
                if (t->_samples > 1u) {
                    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t->_pf
                                                                                                  width:attW
                                                                                                 height:attH
                                                                                              mipmapped:NO];
                    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    td.storageMode = MTLStorageModePrivate;
                    RDNA4Texture *tmp = (RDNA4Texture *)[_dev newTextureWithDescriptor:td];
                    if (tmp) {
                        [cb rdna4Retain:tmp];
                        [_passAtts addObject:tmp];
                        _yInvColorDst[i] = rt;
                        _yInvColorTmp[i] = tmp;
                        _yInvColorMeta[i] = (GMRenderYInvMeta){
                            .active = YES,
                            .yInvert = YES,
                            .srcSlice = 0u,
                            .srcLevel = 0u,
                            .dstSlice = (uint32_t)ca.resolveSlice,
                            .dstLevel = (uint32_t)ca.resolveLevel,
                            .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                        };
                        passResTex = tmp;
                        passResLevel = 0u;
                        passResSlice = 0u;
                    }
                } else {
                    _yInvColorDst[i] = rt;
                    _yInvColorTmp[i] = nil;
                    _yInvColorMeta[i] = (GMRenderYInvMeta){
                        .active = YES,
                        .yInvert = YES,
                        .srcSlice = (uint32_t)ca.slice,
                        .srcLevel = (uint32_t)ca.level,
                        .dstSlice = (uint32_t)ca.resolveSlice,
                        .dstLevel = (uint32_t)ca.resolveLevel,
                        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                    };
                    passResTex = nil;
                }
            }
            const RDNA4Fmt *rf = passResTex ? rdna4_fmt(passResTex->_pf) : NULL;
            VkImageView resView = passResTex
                ? [passResTex rdna4AttachmentViewLevel:passResLevel slice:passResSlice layerCount:_rtLayers]
                : VK_NULL_HANDLE;
            if (rf && resView != VK_NULL_HANDLE) {
                VkImageLayout rLay = rdna4_use_layout(passResTex, colorLayout);
                rdna4_tex_to(_vkCmd, passResTex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                uint32_t ri = nAtts++;
                _colorResAttIdx[i] = ri;
                _pb->att_descs[ri] = (VkAttachmentDescription){
                    .format = rf->vk,
                    .samples = VK_SAMPLE_COUNT_1_BIT,
                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                    .initialLayout = rLay,
                    .finalLayout = rLay,
                };
                views[ri] = resView;
                memset(&_pb->clears[ri], 0, sizeof(_pb->clears[ri]));
                _resolveRefs[i] = (VkAttachmentReference){ ri, rLay };
                _pb->dr_desc.color[i].resolve_view = resView;
                hasResolve = YES;
            }
        }
    }

    RDNA4Texture *depthTex = (d.depthAttachment.texture && [d.depthAttachment.texture isKindOfClass:RDNA4Texture.class])
                             ? (RDNA4Texture *)d.depthAttachment.texture : nil;
    RDNA4Texture *stencilTex = (d.stencilAttachment.texture && [d.stencilAttachment.texture isKindOfClass:RDNA4Texture.class])
                               ? (RDNA4Texture *)d.stencilAttachment.texture : nil;
    BOOL depthRO = depthTex ? depthTex->_hostReadOnly : NO;
    BOOL stencilRO = stencilTex ? stencilTex->_hostReadOnly : NO;
    if (depthRO || stencilRO) _hostWriteDropped = YES;

    RDNA4Texture *depthResTex = (d.depthAttachment.resolveTexture && [d.depthAttachment.resolveTexture isKindOfClass:RDNA4Texture.class])
                                ? (RDNA4Texture *)d.depthAttachment.resolveTexture : nil;
    RDNA4Texture *stencilResTex = (d.stencilAttachment.resolveTexture && [d.stencilAttachment.resolveTexture isKindOfClass:RDNA4Texture.class])
                                  ? (RDNA4Texture *)d.stencilAttachment.resolveTexture : nil;
    if ((depthResTex && depthResTex->_hostReadOnly) || (stencilResTex && stencilResTex->_hostReadOnly)) {
        _hostWriteDropped = YES;
    }

    if (_hostWriteDropped) {
        [self rdna4DisarmFailedPass:60];
        [_cb rdna4Fail:rdna4_err(60, @"read-only NoCopy render target attachment rejected")];
        return self;
    }
    if (!gm_render_validate_attachments(&cb->_core, (const bool *)colorRO, colorCount, depthRO ? true : false, stencilRO ? true : false)) {
        [self rdna4DisarmFailedPass:60];
        [_cb rdna4Fail:rdna4_err(60, @"read-only render attachment rejected")];
        return self;
    }

    RDNA4Texture *dsTex = depthTex ?: stencilTex;
    if (dsTex) {
        _dsAttTex = dsTex;
        [cb rdna4TrackResourceWrite:dsTex];
        [_passAtts addObject:dsTex];
        const NSUInteger dsLevel = depthTex ? d.depthAttachment.level : d.stencilAttachment.level;
        const NSUInteger dsSlice = depthTex ? d.depthAttachment.slice : d.stencilAttachment.slice;
        _dsAttSlice = (uint32_t)dsSlice;
        _dsAttLevel = (uint32_t)dsLevel;
        if (!_rtW) _rtW = (uint32_t)((dsTex->_w >> dsLevel) ?: 1);
        if (!_rtH) _rtH = (uint32_t)((dsTex->_h >> dsLevel) ?: 1);
        if (!_encSamples) _encSamples = (uint32_t)(dsTex->_samples ?: 1u);
        const RDNA4Fmt *dsf = rdna4_fmt(dsTex->_pf);
        if (dsf) _dsVkFmt = dsf->vk;
        VkImageView dsView = [dsTex rdna4AttachmentViewLevel:dsLevel slice:dsSlice layerCount:_rtLayers];
        if (dsf && dsView != VK_NULL_HANDLE) {
            VkImageLayout dsLay = rdna4_use_layout(dsTex, dsLayout);
            rdna4_tex_to(_vkCmd, dsTex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            uint32_t di = nAtts++;
            _hasDepthAtt = (depthTex != nil);
            _hasStencilAtt = (stencilTex != nil);

            const BOOL wantsDepthResolve = (_hasDepthAtt && depthResTex != nil && dsTex->_samples > 1u &&
                (d.depthAttachment.storeAction == MTLStoreActionMultisampleResolve ||
                 d.depthAttachment.storeAction == MTLStoreActionStoreAndMultisampleResolve));
            const BOOL wantsStencilResolve = (_hasStencilAtt && stencilResTex != nil && dsTex->_samples > 1u &&
                (d.stencilAttachment.storeAction == MTLStoreActionMultisampleResolve ||
                 d.stencilAttachment.storeAction == MTLStoreActionStoreAndMultisampleResolve));
            const NSUInteger dResFilter = (depthTex && [d.depthAttachment respondsToSelector:@selector(depthResolveFilter)])
                ? (NSUInteger)d.depthAttachment.depthResolveFilter : 0u;
            const NSUInteger sResFilter = (stencilTex && [d.stencilAttachment respondsToSelector:@selector(stencilResolveFilter)])
                ? (NSUInteger)d.stencilAttachment.stencilResolveFilter : 0u;
            (void)sResFilter;

            VkImageView depthResView = VK_NULL_HANDLE;
            VkImageView stencilResView = VK_NULL_HANDLE;
            RDNA4Texture *legacyDsResTex = nil;
            VkImageView legacyDsResView = VK_NULL_HANDLE;
            VkImageLayout legacyDsResLay = dsLay;
            if (wantsDepthResolve) {
                [cb rdna4Retain:depthResTex];
                [cb rdna4IOWritten:depthResTex];
                [_passAtts addObject:depthResTex];
                depthResView = [depthResTex rdna4AttachmentViewLevel:d.depthAttachment.resolveLevel
                                                               slice:d.depthAttachment.resolveSlice
                                                          layerCount:_rtLayers];
                if (depthResView != VK_NULL_HANDLE) {
                    VkImageLayout drLay = rdna4_use_layout(depthResTex, dsLayout);
                    rdna4_tex_to(_vkCmd, depthResTex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                    legacyDsResTex = depthResTex;
                    legacyDsResView = depthResView;
                    legacyDsResLay = drLay;
                    _depthResolveMode = gm_mtl_depth_resolve_mode_vk(dResFilter);
                }
            }
            if (wantsStencilResolve) {
                if (stencilResTex != depthResTex) {
                    [cb rdna4Retain:stencilResTex];
                    [cb rdna4IOWritten:stencilResTex];
                    [_passAtts addObject:stencilResTex];
                }
                stencilResView = [stencilResTex rdna4AttachmentViewLevel:d.stencilAttachment.resolveLevel
                                                                   slice:d.stencilAttachment.resolveSlice
                                                              layerCount:_rtLayers];
                if (stencilResView != VK_NULL_HANDLE) {
                    VkImageLayout srLay = rdna4_use_layout(stencilResTex, dsLayout);
                    rdna4_tex_to(_vkCmd, stencilResTex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                    if (!legacyDsResTex) {
                        legacyDsResTex = stencilResTex;
                        legacyDsResView = stencilResView;
                        legacyDsResLay = srLay;
                    }
                    _stencilResolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
                }
            }

            /* Always STORE depth/stencil attachments (including MTLStorageModeMemoryless, which
             * RADV backs in DEVICE_LOCAL VRAM without a lazy heap) and pass .memoryless = false so
             * mid-pass splits (e.g. binding a texture after writing a stencil clip mask) round-trip
             * through STORE + LOAD instead of discarding stencil/depth to DONT_CARE. */
            _pb->att_descs[di] = (VkAttachmentDescription){
                .format = dsf->vk,
                .samples = (VkSampleCountFlagBits)(dsTex->_samples ?: 1),
                .loadOp = gm_continuation_load_op(_hasDepthAtt ? true : false, gm_mtl_load_op(d.depthAttachment.loadAction)),
                .storeOp = _hasDepthAtt ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .stencilLoadOp = gm_continuation_load_op(_hasStencilAtt ? true : false, gm_mtl_load_op(d.stencilAttachment.loadAction)),
                .stencilStoreOp = _hasStencilAtt ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = dsLay,
                .finalLayout = dsLay,
            };
            views[di] = dsView;
            _pb->clears[di].depthStencil.depth = (float)d.depthAttachment.clearDepth;
            _pb->clears[di].depthStencil.stencil = d.stencilAttachment.clearStencil;
            _dsRef = (VkAttachmentReference){ di, dsLay };

            if (legacyDsResTex && legacyDsResView != VK_NULL_HANDLE) {
                const RDNA4Fmt *drf = rdna4_fmt(legacyDsResTex->_pf);
                if (drf && nAtts < 18u) {
                    uint32_t dri = nAtts++;
                    _dsResolveAttDesc = (VkAttachmentDescription){
                        .format = drf->vk,
                        .samples = VK_SAMPLE_COUNT_1_BIT,
                        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                        .storeOp = (depthResView != VK_NULL_HANDLE) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                        .stencilStoreOp = (stencilResView != VK_NULL_HANDLE) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                        .initialLayout = legacyDsResLay,
                        .finalLayout = legacyDsResLay,
                    };
                    if (dri < 18u) _pb->att_descs[dri] = _dsResolveAttDesc;
                    views[dri] = legacyDsResView;
                    if (dri < 18u) memset(&_pb->clears[dri], 0, sizeof(_pb->clears[dri]));
                    _dsResolveRef = (VkAttachmentReference){ dri, legacyDsResLay };
                    _hasDsResolve = YES;
                }
            }

            if (_hasDepthAtt) {
                gm_mtl_store_action_t dStore = gm_mtl_store_to_dr(d.depthAttachment.storeAction);
                _lateDepthStore = dStore;
                dStore = gm_dr_split_safe_store_action(dStore, depthResView != VK_NULL_HANDLE);
                _pb->dr_desc.depth = (gm_dr_depth_att_desc_t){
                    .view = dsView,
                    .resolve_view = depthResView,
                    .format = dsf->vk,
                    .sample_count = (uint32_t)(dsTex->_samples ?: 1),
                    .load_action = gm_mtl_load_to_dr(d.depthAttachment.loadAction),
                    .store_action = dStore,
                    .resolve_filter = gm_mtl_depth_resolve_filter_to_dr(dResFilter),
                    .clear_depth = (float)d.depthAttachment.clearDepth,
                    .memoryless = false,
                    .is_read_only = dsTex->_hostReadOnly ? true : false,
                };
            }
            if (_hasStencilAtt) {
                gm_mtl_store_action_t sStore = gm_mtl_store_to_dr(d.stencilAttachment.storeAction);
                _lateStencilStore = sStore;
                sStore = gm_dr_split_safe_store_action(sStore, stencilResView != VK_NULL_HANDLE);
                _pb->dr_desc.stencil = (gm_dr_stencil_att_desc_t){
                    .view = dsView,
                    .resolve_view = stencilResView,
                    .format = dsf->vk,
                    .sample_count = (uint32_t)(dsTex->_samples ?: 1),
                    .load_action = gm_mtl_load_to_dr(d.stencilAttachment.loadAction),
                    .store_action = sStore,
                    .clear_stencil = d.stencilAttachment.clearStencil,
                    .memoryless = false,
                    .is_read_only = dsTex->_hostReadOnly ? true : false,
                };
            }
        }
    }

    _attCount = nAtts;
    _colorCount = colorCount;
    _na = colorCount;
    _hasResolve = hasResolve;
    if (!_encSamples) _encSamples = 1u;

    if (d && [d respondsToSelector:@selector(getSamplePositions:count:)]) {
        NSUInteger spc = [d getSamplePositions:NULL count:0];
        if (spc > 0u) {
            if (!gm_render_validate_sample_positions(RDNA4R.sampleLocationsExt ? true : false,
                                                     RDNA4R.sampleLocationCounts,
                                                     _encSamples, (uint32_t)spc)) {
                RDNA4LOG_WARN("render pass: programmable sample positions count %lu for %u samples unsupported (ext %d counts 0x%x); refused",
                              (unsigned long)spc, _encSamples, RDNA4R.sampleLocationsExt, RDNA4R.sampleLocationCounts);
                [self rdna4DisarmFailedPass:43];
                [_cb rdna4Fail:rdna4_err(43, @"unsupported programmable sample positions")];
                return self;
            }
            [d getSamplePositions:_samplePos count:spc];
            _samplePosCount = (uint32_t)spc;
            _hasSamplePos = YES;
        }
    }

    if (d && [d respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLRenderPassSampleBufferAttachmentDescriptorArray *sbas = d.sampleBufferAttachments;
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++k) {
            MTLRenderPassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            RDNA4CounterSampleBuffer *csb = [att.sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class]
                ? (RDNA4CounterSampleBuffer *)att.sampleBuffer : nil;
            if (!csb || csb->_dev != _dev ||
                !gm_render_counter_index_ok(csb, att.startOfVertexSampleIndex) ||
                !gm_render_counter_index_ok(csb, att.endOfVertexSampleIndex) ||
                !gm_render_counter_index_ok(csb, att.startOfFragmentSampleIndex) ||
                !gm_render_counter_index_ok(csb, att.endOfFragmentSampleIndex)) {
                RDNA4LOG_WARN("render pass: sampleBufferAttachments[%lu] invalid; refused", (unsigned long)k);
                [self rdna4DisarmFailedPass:43];
                [_cb rdna4Fail:rdna4_err(43, @"invalid render pass sample buffer attachment")];
                return self;
            }
        }
    }

    if (d.visibilityResultBuffer && [d.visibilityResultBuffer isKindOfClass:RDNA4Buffer.class]) {
        _visBuf = (RDNA4Buffer *)d.visibilityResultBuffer;
        SEL visTypeSel = sel_registerName("visibilityResultType");
        _visAccumulate = ([d respondsToSelector:visTypeSel] &&
                          ((NSInteger (*)(id, SEL))objc_msgSend)(d, visTypeSel) == 1) ? YES : NO;
        [cb rdna4Retain:_visBuf];
        /* Defer both gm_occ_t (6.2 KiB) and VkQueryPool allocation until setVisibilityResultMode:
         * actually enables a query so OpenGL's per-pass default visibilityResultBuffer pays zero alloc/bzero. */
    }

    if (!_rtW) _rtW = 1u;
    if (!_rtH) _rtH = 1u;
    _w = _rtW;
    _h = _rtH;

    _pb->dr_desc.render_area = (VkRect2D){ { 0, 0 }, { _rtW, _rtH } };
    _pb->dr_desc.layer_count = _rtLayers ? _rtLayers : 1u;
    _pb->dr_desc.color_count = colorCount;

    /* Opt-in WindowServer native 2D PM4 pass setup (GARNET_NATIVE_PM4_WS=1 +
     * GARNET_NATIVE_PM4_WS_MODE=compute|kgq; stays OFF by default).
     * Requires a resident linear GPU VA for dst_gpu_va (fails closed if unavailable). */
    if (rdna4_is_ws() && RDNA4R.hotpathRouter.pm4_ws_enabled &&
        RDNA4R.hotpathRouter.submit_ops.submit_ib_fn != NULL &&
        colorCount == 1u && !_hasDepthAtt && !_hasStencilAtt && !hasResolve &&
        !_visBuf && firstColorTex && gm_pm4_ws2d_format_supported((uint32_t)firstColorTex->_pf) &&
        firstColorTex->_samples <= 1u) {
        uint64_t dstVa = 0ull;
        if (firstColorTex->_parentBuf) {
            uint64_t baseVa = [firstColorTex->_parentBuf rdna4InternalGpuAddress];
            if (baseVa != 0ull) dstVa = baseVa + (uint64_t)firstColorTex->_bufOff;
        }
        if (dstVa != 0ull) {
            _ws2dLayers = (gm_pm4_ws2d_layer_t *)calloc(GM_PM4_WS2D_MAX_LAYERS, sizeof(gm_pm4_ws2d_layer_t));
        }
        if (dstVa != 0ull && _ws2dLayers != NULL) {
            const RDNA4Fmt *cf = rdna4_fmt(firstColorTex->_pf);
            const uint32_t bpp = (cf && cf->bpp) ? (uint32_t)cf->bpp : 4u;
            _ws2dPass.gc_version = RDNA4R.hotpathRouter.gc_version;
            _ws2dPass.mode = RDNA4R.hotpathRouter.ws_pm4_mode;
            _ws2dPass.dst_gpu_va = dstVa;
            _ws2dPass.dst_mtl_format = (uint32_t)firstColorTex->_pf;
            _ws2dPass.dst_width = _rtW;
            _ws2dPass.dst_height = _rtH;
            _ws2dPass.dst_pitch_bytes = (uint32_t)(firstColorTex->_bufBpr
                ? firstColorTex->_bufBpr
                : (firstColorTex->_iosBpr ? firstColorTex->_iosBpr : (_rtW * bpp)));
            _ws2dPass.color_target_count = 1u;
            _ws2dPass.sample_count = 1u;
            _ws2dPass.has_depth_stencil = false;
            _ws2dPass.layers = _ws2dLayers;
            if (RDNA4R.pm4CacheReady) {
                static const char kWs2dComputeTag[] = "garnet.ws2d.compute.v1";
                uint8_t ckey[GM_PM4_SHA256_BYTES];
                gm_pm4_sha256(kWs2dComputeTag, sizeof(kWs2dComputeTag) - 1u, ckey);
                _ws2dPass.compute_shader = gm_hotpath_lookup_pm4_shader(&RDNA4R.hotpathRouter, ckey);
            }
            _ws2dCandidate = YES;
        }
    }

    /* Tier-3 common 3D (VS+FS) direct GFX12 PM4 candidate setup.
     * Exports RADV-computed CB/DB/FDCC/HiZ descriptors from VkImageView and fails
     * closed to RADV for any unsupported attachment, clear/resolve, or missing export. */
    if (!_ws2dCandidate && !rdna4_is_ws() && RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE &&
        RDNA4R.pm4CtxId != 0u && RDNA4R.hotpathRouter.submit_ops.submit_ib_fn != NULL &&
        g_radvExportGfx3dPm4V1 != NULL && g_radvExportSurfacePm4V1 != NULL &&
        gm_pm4_gfx3d_runtime_enabled(NULL, NULL, NULL) &&
        _encSamples == 1u && !hasResolve && !_hasDsResolve && !_hasSamplePos && !_visBuf &&
        _nCsbEnd == 0u && (_rtLayers <= 1u) && colorCount <= RADV_DARWIN_GFX3D_MAX_RTS &&
        (colorCount > 0u || _hasDepthAtt || _hasStencilAtt) &&
        !_yInvDepthDst && !_yInvStencilDst && !_lateDepthDst && !_lateStencilDst) {
        BOOL surfOk = YES;
        memset(&_gfx3dPass, 0, sizeof(_gfx3dPass));
        _gfx3dPass.gc_version = RDNA4R.hotpathRouter.gc_version;
        _gfx3dPass.render_width = _rtW;
        _gfx3dPass.render_height = _rtH;
        _gfx3dPass.color_target_count = colorCount;
        _gfx3dPass.sample_count = 1u;
        _gfx3dPass.layer_count = 1u;

        for (uint32_t i = 0u; i < colorCount && surfOk; ++i) {
            if (_yInvColorDst[i] || _lateColorDst[i] || _colorAttViews[i] == VK_NULL_HANDLE) {
                surfOk = NO;
                break;
            }
            memset(&_gfx3dColorSurfs[i], 0, sizeof(_gfx3dColorSurfs[i]));
            _gfx3dColorSurfs[i].struct_size = sizeof(_gfx3dColorSurfs[i]);
            if (g_radvExportSurfacePm4V1(RDNA4R.dev, _colorAttViews[i],
                                         VK_IMAGE_ASPECT_COLOR_BIT, &_gfx3dColorSurfs[i]) != 0) {
                surfOk = NO;
                break;
            }
            _gfx3dPass.color_targets[i] = &_gfx3dColorSurfs[i];
            _gfx3dPass.color_load_ops[i] = gm_dr_load_to_gfx3d(_pb->dr_desc.color[i].load_action);
            _gfx3dPass.color_store_ops[i] = gm_dr_store_to_gfx3d(_pb->dr_desc.color[i].store_action);
        }

        if (surfOk && (_hasDepthAtt || _hasStencilAtt)) {
            VkImageView dsViewExport = _hasDepthAtt ? _pb->dr_desc.depth.view : _pb->dr_desc.stencil.view;
            VkImageAspectFlags dsAsp = (_hasDepthAtt ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) |
                                       (_hasStencilAtt ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
            memset(&_gfx3dDsSurf, 0, sizeof(_gfx3dDsSurf));
            _gfx3dDsSurf.struct_size = sizeof(_gfx3dDsSurf);
            if (dsViewExport == VK_NULL_HANDLE ||
                g_radvExportSurfacePm4V1(RDNA4R.dev, dsViewExport, dsAsp, &_gfx3dDsSurf) != 0) {
                surfOk = NO;
            } else {
                _gfx3dPass.has_depth_stencil = true;
                _gfx3dPass.depth_stencil_target = &_gfx3dDsSurf;
                _gfx3dPass.depth_load_op = _hasDepthAtt
                    ? gm_dr_load_to_gfx3d(_pb->dr_desc.depth.load_action)
                    : GM_PM4_GFX3D_LOAD_DONT_CARE;
                _gfx3dPass.depth_store_op = _hasDepthAtt
                    ? gm_dr_store_to_gfx3d(_pb->dr_desc.depth.store_action)
                    : GM_PM4_GFX3D_STORE_DONT_CARE;
                _gfx3dPass.stencil_load_op = _hasStencilAtt
                    ? gm_dr_load_to_gfx3d(_pb->dr_desc.stencil.load_action)
                    : GM_PM4_GFX3D_LOAD_DONT_CARE;
                _gfx3dPass.stencil_store_op = _hasStencilAtt
                    ? gm_dr_store_to_gfx3d(_pb->dr_desc.stencil.store_action)
                    : GM_PM4_GFX3D_STORE_DONT_CARE;
            }
        }

        if (surfOk && gm_pm4_gfx3d_check_pass_eligibility(&_gfx3dPass, NULL) == GM_PM4_OK) {
            _gfx3dCandidate = YES;
        }
    }

    memset(_attViews, 0, sizeof(_attViews));
    for (uint32_t i = 0u; i < nAtts && i < 18u; ++i) _attViews[i] = views[i];

    /* When VK_KHR_dynamic_rendering is active, build VkRenderingInfo directly and skip
     * VkRenderPass / VkFramebuffer creation; otherwise preserve the legacy render-pass path. */
    if (_useDynamicRendering && RDNA4R.ok && nAtts > 0u) {
        if (!gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built)) {
            _useDynamicRendering = NO;
        }
    }
    if (!_useDynamicRendering && RDNA4R.ok && nAtts > 0u &&
        RDNA4R.coreDev.vk.create_render_pass && RDNA4R.coreDev.vk.create_framebuffer) {
        VkResult rpRes = VK_ERROR_INITIALIZATION_FAILED;
        if (_hasDsResolve && g_vkCreateRenderPass2) {
            VkAttachmentDescription2 atts2[18];
            for (uint32_t i = 0u; i < nAtts && i < 18u; ++i) {
                const VkAttachmentDescription src = (i == _dsResolveRef.attachment) ? _dsResolveAttDesc : _pb->att_descs[i];
                atts2[i] = (VkAttachmentDescription2){
                    .sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
                    .flags = src.flags,
                    .format = src.format,
                    .samples = src.samples,
                    .loadOp = src.loadOp,
                    .storeOp = src.storeOp,
                    .stencilLoadOp = src.stencilLoadOp,
                    .stencilStoreOp = src.stencilStoreOp,
                    .initialLayout = src.initialLayout,
                    .finalLayout = src.finalLayout,
                };
            }
            VkAttachmentReference2 col2[8], res2[8];
            for (uint32_t i = 0u; i < colorCount && i < 8u; ++i) {
                col2[i] = (VkAttachmentReference2){
                    .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2,
                    .attachment = _colorRefs[i].attachment,
                    .layout = _colorRefs[i].layout,
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                };
                res2[i] = (VkAttachmentReference2){
                    .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2,
                    .attachment = _resolveRefs[i].attachment,
                    .layout = _resolveRefs[i].layout,
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                };
            }
            VkAttachmentReference2 ds2 = {
                .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2,
                .attachment = _dsRef.attachment,
                .layout = _dsRef.layout,
                .aspectMask = (_hasDepthAtt ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) |
                              (_hasStencilAtt ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u),
            };
            VkAttachmentReference2 dsRes2 = {
                .sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2,
                .attachment = _dsResolveRef.attachment,
                .layout = _dsResolveRef.layout,
                .aspectMask = (_depthResolveMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) |
                              (_stencilResolveMode != VK_RESOLVE_MODE_NONE ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u),
            };
            VkSubpassDescriptionDepthStencilResolve dsResInfo = {
                .sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE,
                .depthResolveMode = _depthResolveMode,
                .stencilResolveMode = _stencilResolveMode,
                .pDepthStencilResolveAttachment = &dsRes2,
            };
            VkSubpassDescription2 sub2 = {
                .sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2,
                .pNext = &dsResInfo,
                .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                .colorAttachmentCount = colorCount,
                .pColorAttachments = colorCount ? col2 : NULL,
                .pResolveAttachments = (colorCount && hasResolve) ? res2 : NULL,
                .pDepthStencilAttachment = (_dsRef.attachment != VK_ATTACHMENT_UNUSED) ? &ds2 : NULL,
            };
            VkSubpassDependency deps[3];
            uint32_t nDeps = gm_fill_render_pass_deps(_dsRef.attachment != VK_ATTACHMENT_UNUSED, NO, deps);
            VkSubpassDependency2 deps2[3];
            for (uint32_t i = 0u; i < nDeps; ++i) {
                deps2[i] = (VkSubpassDependency2){
                    .sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2,
                    .srcSubpass = deps[i].srcSubpass,
                    .dstSubpass = deps[i].dstSubpass,
                    .srcStageMask = deps[i].srcStageMask,
                    .dstStageMask = deps[i].dstStageMask,
                    .srcAccessMask = deps[i].srcAccessMask,
                    .dstAccessMask = deps[i].dstAccessMask,
                    .dependencyFlags = deps[i].dependencyFlags,
                };
            }
            VkRenderPassCreateInfo2 rpci2 = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2,
                .attachmentCount = nAtts,
                .pAttachments = atts2,
                .subpassCount = 1u,
                .pSubpasses = &sub2,
                .dependencyCount = nDeps,
                .pDependencies = deps2,
            };
            rpRes = g_vkCreateRenderPass2(RDNA4R.dev, &rpci2, NULL, &_rp);
        }
        bool rpCached = false;
        if (rpRes != VK_SUCCESS) {
            uint32_t legacyAttCount = (_hasDsResolve && _dsResolveRef.attachment == nAtts - 1u) ? (nAtts - 1u) : nAtts;
            VkSubpassDescription sub = {
                .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                .colorAttachmentCount = colorCount,
                .pColorAttachments = colorCount ? _colorRefs : NULL,
                .pResolveAttachments = (colorCount && hasResolve) ? _resolveRefs : NULL,
                .pDepthStencilAttachment = (_dsRef.attachment != VK_ATTACHMENT_UNUSED) ? &_dsRef : NULL,
            };
            VkSubpassDependency deps[3];
            uint32_t nDeps = gm_fill_render_pass_deps(_dsRef.attachment != VK_ATTACHMENT_UNUSED, NO, deps);
            VkRenderPassCreateInfo rpci = {
                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
                .attachmentCount = legacyAttCount,
                .pAttachments = _pb->att_descs,
                .subpassCount = 1u,
                .pSubpasses = &sub,
                .dependencyCount = nDeps,
                .pDependencies = deps,
            };
            rpRes = gm_rp_cache_get_or_create(&rpci, &_rp, &rpCached);
            if (rpRes == VK_SUCCESS) nAtts = legacyAttCount;
        }
        if (rpRes == VK_SUCCESS) {
            VkFramebufferCreateInfo fbci = {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = _rp,
                .attachmentCount = nAtts,
                .pAttachments = views,
                .width = _rtW,
                .height = _rtH,
                .layers = _rtLayers ? _rtLayers : 1u,
            };
            VkRenderPass deferRp = rpCached ? VK_NULL_HANDLE : _rp;
            if (RDNA4R.coreDev.vk.create_framebuffer(RDNA4R.dev, &fbci, NULL, &_fb) == VK_SUCCESS) {
                [cb rdna4DeferFramebuffer:_fb renderPass:deferRp];
            } else {
                [cb rdna4DeferFramebuffer:VK_NULL_HANDLE renderPass:deferRp];
            }
        }
    }

    _vp = (MTLViewport){ 0.0, 0.0, (double)_rtW, (double)_rtH, 0.0, 1.0 };
    _sr = (MTLScissorRect){ 0, 0, _rtW, _rtH };
    VkViewport initVp = gm_mtl_to_vk_viewport(_vp);
    VkRect2D initSr = gm_mtl_to_vk_scissor(_sr);
    gm_draw_dirty_set_viewports(&_dd, &initVp, 1u);
    gm_draw_dirty_set_scissors(&_dd, &initSr, 1u);

    if (d && [d respondsToSelector:@selector(sampleBufferAttachments)] && _vkCmd != VK_NULL_HANDLE) {
        MTLRenderPassSampleBufferAttachmentDescriptorArray *sbas = d.sampleBufferAttachments;
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++k) {
            MTLRenderPassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            RDNA4CounterSampleBuffer *csb = (RDNA4CounterSampleBuffer *)att.sampleBuffer;
            if (att.startOfVertexSampleIndex != MTLCounterDontSample) {
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                    sampleIndex:att.startOfVertexSampleIndex barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                            who:"render-pass-start-vertex"];
            }
            if (att.startOfFragmentSampleIndex != MTLCounterDontSample) {
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                    sampleIndex:att.startOfFragmentSampleIndex barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_VERTEX_SHADER_BIT
                                            who:"render-pass-start-fragment"];
            }
            if ((att.endOfVertexSampleIndex != MTLCounterDontSample ||
                 att.endOfFragmentSampleIndex != MTLCounterDontSample) &&
                _nCsbEnd < RDNA4CNT_MAX_PASS_ATTACHMENTS) {
                _csbEnd[_nCsbEnd] = csb;
                _csbEndV[_nCsbEnd] = att.endOfVertexSampleIndex;
                _csbEndF[_nCsbEnd] = att.endOfFragmentSampleIndex;
                _nCsbEnd++;
            }
        }
    }
    _resSnapDirty = YES;
    return self;
}

- (RDNA4RenderScratch *)rdna4EnsureScratch {
    if (!_sc) {
        if (_cb && [_cb respondsToSelector:@selector(rdna4AcquireRenderScratch:)]) {
            _sc = [_cb rdna4AcquireRenderScratch:&_scOwned];
        } else {
            _sc = (RDNA4RenderScratch *)calloc(1u, sizeof(RDNA4RenderScratch));
            _scOwned = (_sc != NULL);
        }
        if (_sc) {
            if (_pb) {
                gm_render_stage_seed_from_slots(&_sc->sv, &_pb->vslots, _dev);
                gm_render_stage_seed_from_slots(&_sc->sf, &_pb->fslots, _dev);
            }
            if (_dcOn) rdna4dc_enc_reset_bound(&_sc->dc);
        }
    }
    return _sc;
}

- (void)rdna4ReleasePassBuf GM_OBJC_DIRECT {
    if (_pb) {
        if (_cb) {
            [_cb rdna4ReleaseRenderPassBuf:_pb owned:_pbOwned];
        } else if (_pbOwned) {
            free(_pb);
        }
        _pb = NULL;
        _pbOwned = NO;
    }
}

- (void)rdna4ReleaseScratch GM_OBJC_DIRECT {
    if (_sc) {
        if (_cb && [_cb respondsToSelector:@selector(rdna4ReleaseRenderScratch:owned:)]) {
            [_cb rdna4ReleaseRenderScratch:_sc owned:_scOwned];
        } else if (_scOwned) {
            free(_sc);
        }
        _sc = NULL;
        _scOwned = NO;
    }
}

- (void)dealloc {
    [self rdna4ReleaseScratch];
    [self rdna4ReleasePassBuf];
    free(_occ);        _occ = NULL;
    free(_eds3);       _eds3 = NULL;
    free(_ws2dLayers); _ws2dLayers = NULL;
    if (_gfx3dEnc) {
        gm_pm4_gfx3d_encoder_destroy(_gfx3dEnc);
        free(_gfx3dEnc);
        _gfx3dEnc = NULL;
    }
    free(_extraVps);   _extraVps = NULL;
    free(_extraSrs);   _extraSrs = NULL;
    free(_vRt);        _vRt = NULL;
    free(_fRt);        _fRt = NULL;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d {
    return [self initWithCB:cb descriptor:d];
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (void)setLineWidth:(float)w {
    float clamped = 1.0f;
    if (RDNA4R.ok) {
        clamped = rdna4gl_clamp_line_width(w,
                                           RDNA4R.coreDev.props.limits.lineWidthRange[0],
                                           RDNA4R.coreDev.props.limits.lineWidthRange[1]);
    }
    _lineWidth = clamped;
    if (!_ended && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.cmd_set_line_width) {
        RDNA4R.coreDev.cmd_set_line_width(_vkCmd, _lineWidth);
    }
}

- (void)rdna4EmitDepthStencilState:(VkCommandBuffer)cmd GM_OBJC_DIRECT {
    if (cmd == VK_NULL_HANDLE) return;
    if (_dsState) {
        const gm_depth_stencil_state_t *st = [_dsState rdna4State];
        if (RDNA4R.cmdSetDepthTestEnable) RDNA4R.cmdSetDepthTestEnable(cmd, st->depth_test_enable ? VK_TRUE : VK_FALSE);
        if (rdna4_vkCmdSetDepthWriteEnable) rdna4_vkCmdSetDepthWriteEnable(cmd, st->depth_write_enable ? VK_TRUE : VK_FALSE);
        if (rdna4_vkCmdSetDepthCompareOp) rdna4_vkCmdSetDepthCompareOp(cmd, st->depth_compare_op);
        if (rdna4_vkCmdSetStencilTestEnable) rdna4_vkCmdSetStencilTestEnable(cmd, st->stencil_test_enable ? VK_TRUE : VK_FALSE);
        if (RDNA4R.cmdSetStencilOp) {
            RDNA4R.cmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT,
                                   st->front.failOp, st->front.passOp, st->front.depthFailOp, st->front.compareOp);
            RDNA4R.cmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT,
                                   st->back.failOp, st->back.passOp, st->back.depthFailOp, st->back.compareOp);
        }
        if (RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_stencil_compare_mask && RDNA4R.coreDev.vk.cmd_set_stencil_write_mask) {
            RDNA4R.coreDev.vk.cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, st->front.compareMask);
            RDNA4R.coreDev.vk.cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_BACK_BIT, st->back.compareMask);
            RDNA4R.coreDev.vk.cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, st->front.writeMask);
            RDNA4R.coreDev.vk.cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_BACK_BIT, st->back.writeMask);
        }
    } else {
        if (RDNA4R.cmdSetDepthTestEnable) RDNA4R.cmdSetDepthTestEnable(cmd, VK_FALSE);
        if (rdna4_vkCmdSetDepthWriteEnable) rdna4_vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
        if (rdna4_vkCmdSetDepthCompareOp) rdna4_vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_ALWAYS);
        if (rdna4_vkCmdSetStencilTestEnable) rdna4_vkCmdSetStencilTestEnable(cmd, VK_FALSE);
        if (RDNA4R.cmdSetStencilOp) {
            RDNA4R.cmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                   VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
        }
    }
    _dsStateEmitted = YES;
}

- (void)rdna4FlushDynamicState GM_OBJC_DIRECT {
    VkCommandBuffer cmd = _vkCmd;
    if (cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (_boundShaderObj) {
        /* Shader-object draws emit viewport/scissor via *WithCount in gm_so_cmd_emit_mandatory_state. */
        _dd.dirty &= ~(GM_DD_VIEWPORT | GM_DD_SCISSOR);
    } else if (_pso && [_pso rdna4UsesViewportWithCount]) {
        if ((_dd.dirty & GM_DD_VIEWPORT) && RDNA4R.coreDev.vk.cmd_set_viewport_with_count && _dd.viewport_count > 0u) {
            RDNA4R.coreDev.vk.cmd_set_viewport_with_count(cmd, _dd.viewport_count, _dd.viewports);
            _dd.dirty &= ~GM_DD_VIEWPORT;
            _dd.vk_dyn_emitted++;
        }
        if ((_dd.dirty & GM_DD_SCISSOR) && RDNA4R.coreDev.vk.cmd_set_scissor_with_count && _dd.scissor_count > 0u) {
            RDNA4R.coreDev.vk.cmd_set_scissor_with_count(cmd, _dd.scissor_count, _dd.scissors);
            _dd.dirty &= ~GM_DD_SCISSOR;
            _dd.vk_dyn_emitted++;
        }
    }
    gm_draw_dyn_procs_t ext = gm_render_dyn_procs();
    (void)gm_draw_dirty_flush(&_dd, &RDNA4R.coreDev.vk, &ext, cmd);
    _dsStateEmitted = _dd.ds_emitted ? YES : NO;
    _dynDirty = 0u;
}

static inline void gm_sync_eds3_from_pso(gm_eds3_state_t *eds3,
                                         RDNA4RenderPipelineState *rp,
                                         uint32_t passColorCount) {
    if (!eds3 || !rp) return;
    const uint32_t sm = rp->_hasSampleMaskOverride ? rp->_sampleMaskVal : 0xFFFFFFFFu;
    gm_eds3_sync_from_pipeline(eds3,
                               passColorCount,
                               rp->_na,
                               rp->_cba,
                               (VkSampleCountFlagBits)(rp->_pc.samples ? rp->_pc.samples : 1u),
                               sm,
                               rp->_pc.alphaToCoverage ? true : false);
}

static inline void gm_resync_eds3_after_reset(gm_eds3_state_t *eds3,
                                              RDNA4RenderPipelineState *rp,
                                              uint32_t passColorCount,
                                              BOOL fillLine,
                                              BOOL depthClamp) {
    if (!eds3) return;
    gm_eds3_reset(eds3);
    gm_eds3_set_polygon_mode(eds3, fillLine ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    gm_eds3_set_depth_clamp(eds3, depthClamp ? true : false);
    gm_eds3_set_depth_clip(eds3, depthClamp ? false : true);
    if (rp) gm_sync_eds3_from_pso(eds3, rp, passColorCount);
}

- (void)rdna4EnsurePassForEnding:(BOOL)forEnding GM_OBJC_DIRECT {
    const BOOL blockedByEnd = (!forEnding && _ended) ? YES : NO;
    if (_inPass ||
        !gm_render_should_emit_commands(blockedByEnd ? true : false,
                                        _hostWriteDropped ? true : false, _vkCmd) ||
        !RDNA4R.ok)
        return;
    [_cb rdna4FlushPendingBarrierForGraphics];

    /* If a prior KGQ native PM4 pass modified GFX registers, invalidate all cached
     * state so RADV re-emits full pipeline, dynamic state, and descriptor buffer bindings. */
    if (gm_hotpath_consume_radv_reemit(&RDNA4R.hotpathRouter)) {
        gm_draw_cache_reset(&_dc);
        rdna4dc_enc_reset_bound(&_encCache.dc);
        gm_draw_dirty_on_subcb_rollover(&_dd);
        gm_resync_eds3_after_reset(_eds3, _pso, _colorCount, _fillLine, _depthClamp);
        _boundShaderObj = NO;
        _boundVsSo = VK_NULL_HANDLE;
        _boundFsSo = VK_NULL_HANDLE;
        _dynDirty = GARNET_DYN_ALL;
        _dsStateEmitted = NO;
        if (_cb) _cb->_dbRingsBound = NO;
    }

    if (_useDynamicRendering) {
        if (!_pb) return;
        if (_passStartedOnce) {
            for (uint32_t i = 0u; i < _pb->dr_desc.color_count && i < GM_DR_MAX_COLOR_ATTACHMENTS; ++i) {
                if (_pb->dr_desc.color[i].view != VK_NULL_HANDLE) {
                    _pb->dr_desc.color[i].load_action = GM_MTL_LOAD_LOAD;
                }
            }
            if (_pb->dr_desc.depth.view != VK_NULL_HANDLE) _pb->dr_desc.depth.load_action = GM_MTL_LOAD_LOAD;
            if (_pb->dr_desc.stencil.view != VK_NULL_HANDLE) _pb->dr_desc.stencil.load_action = GM_MTL_LOAD_LOAD;
            (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
        }
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier && _passAtts.count) {
            /* Match legacy VkRenderPass deps[0] so sibling-mip sampling and bindless textures
             * observe prior attachment/shader/transfer writes before vkCmdBeginRendering. */
            VkMemoryBarrier preMb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_READ_BIT |
                                 VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
            };
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                _vkCmd,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
                0u, 1u, &preMb, 0u, NULL, 0u, NULL);
        }
        if (gm_dr_begin(&RDNA4R.coreDev, _vkCmd, &_pb->dr_built)) {
            if (_fetch && gm_dr_local_read_enabled(&RDNA4R.coreDev)) {
                gm_dr_local_read_identity(&_pb->local_read_map, _colorCount);
                (void)gm_dr_cmd_apply_local_read(&RDNA4R.coreDev, _vkCmd, &_pb->local_read_map);
            }
            if (_passStartedOnce) {
                gm_draw_cache_reset(&_dc);
                rdna4dc_enc_reset_bound(&_encCache.dc);
                _boundShaderObj = NO;
                _boundVsSo = VK_NULL_HANDLE;
                _boundFsSo = VK_NULL_HANDLE;
            }
            _passStartedOnce = YES;
            _inPass = YES;
            _sampleLocEmitted = NO;
            _dynDirty = GARNET_DYN_ALL;
            gm_draw_dirty_on_pass_begin(&_dd);
            if (_eds3) _eds3->dirty_mask = GM_EDS3_DIRTY_ALL;
        }
        return;
    }

    if (!RDNA4R.coreDev.vk.cmd_begin_render_pass) return;

    if (!_passStartedOnce && (_rp == VK_NULL_HANDLE || _fb == VK_NULL_HANDLE) && _attCount > 0u) {
        [self rdna4RebuildInitialRenderPass];
    }
    const gm_legacy_pass_action_t legacyAct = gm_dr_plan_legacy_pass_begin(
        _passStartedOnce ? true : false,
        _attCount,
        _pb != NULL,
        _rp != VK_NULL_HANDLE,
        _fb != VK_NULL_HANDLE);
    if (legacyAct == GM_LEGACY_PASS_ACTION_ABORT) return;

    VkSampleLocationEXT vkSL[8];
    if (_hasSamplePos) {
        for (uint32_t s = 0u; s < _samplePosCount && s < 8u; ++s) {
            vkSL[s] = (VkSampleLocationEXT){ _samplePos[s].x, _samplePos[s].y };
        }
    }
    VkSampleLocationsInfoEXT slInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
        .sampleLocationsPerPixel = (VkSampleCountFlagBits)(_encSamples ?: 1u),
        .sampleLocationGridSize = { 1u, 1u },
        .sampleLocationsCount = _samplePosCount,
        .pSampleLocations = vkSL,
    };
    const BOOL hasDsAtt = (_dsRef.attachment != VK_ATTACHMENT_UNUSED);
    VkAttachmentSampleLocationsEXT attLoc = {
        .attachmentIndex = hasDsAtt ? _dsRef.attachment : 0u,
        .sampleLocationsInfo = slInfo,
    };
    VkSubpassSampleLocationsEXT postLoc = {
        .subpassIndex = 0u,
        .sampleLocationsInfo = slInfo,
    };
    VkRenderPassSampleLocationsBeginInfoEXT rpSL = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_SAMPLE_LOCATIONS_BEGIN_INFO_EXT,
        .attachmentInitialSampleLocationsCount = hasDsAtt ? 1u : 0u,
        .pAttachmentInitialSampleLocations = hasDsAtt ? &attLoc : NULL,
        .postSubpassSampleLocationsCount = 1u,
        .pPostSubpassSampleLocations = &postLoc,
    };

    if (legacyAct == GM_LEGACY_PASS_ACTION_BEGIN_INITIAL) {
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .pNext = _hasSamplePos ? &rpSL : NULL,
            .renderPass = _rp,
            .framebuffer = _fb,
            .renderArea = { { 0, 0 }, { _rtW ?: 1u, _rtH ?: 1u } },
            .clearValueCount = _attCount,
            .pClearValues = _pb->clears,
        };
        RDNA4R.coreDev.vk.cmd_begin_render_pass(_vkCmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        _passStartedOnce = YES;
        _inPass = YES;
        _sampleLocEmitted = NO;
        _dynDirty = GARNET_DYN_ALL;
        gm_draw_dirty_on_pass_begin(&_dd);
        if (_eds3) _eds3->dirty_mask = GM_EDS3_DIRTY_ALL;
        return;
    }

    /* Resuming after a mid-pass split (including dynamic rendering -> programmable blending):
     * build a continuation render pass with LOAD_OP_LOAD so prior draws are preserved. */
    if (_contRp == VK_NULL_HANDLE && RDNA4R.coreDev.vk.create_render_pass) {
        VkAttachmentDescription contAtts[18];
        for (uint32_t i = 0u; i < _attCount; ++i) {
            contAtts[i] = _pb->att_descs[i];
            if (_dsRef.attachment != VK_ATTACHMENT_UNUSED && i == _dsRef.attachment) {
                contAtts[i].loadOp = gm_continuation_load_op(_hasDepthAtt ? true : false, VK_ATTACHMENT_LOAD_OP_LOAD);
                contAtts[i].stencilLoadOp = gm_continuation_load_op(_hasStencilAtt ? true : false, VK_ATTACHMENT_LOAD_OP_LOAD);
            } else {
                contAtts[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            }
        }
        VkSubpassDescription sub = {
            .flags = (_fetch && RDNA4R.orderedColorAccess)
                ? VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT : 0u,
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .inputAttachmentCount = _fetch ? _colorCount : 0u,
            .pInputAttachments = (_fetch && _colorCount) ? _inputRefs : NULL,
            .colorAttachmentCount = _colorCount,
            .pColorAttachments = _colorCount ? _colorRefs : NULL,
            .pResolveAttachments = (_colorCount && _hasResolve) ? _resolveRefs : NULL,
            .pDepthStencilAttachment = (_dsRef.attachment != VK_ATTACHMENT_UNUSED) ? &_dsRef : NULL,
        };
        VkSubpassDependency deps[3];
        uint32_t nDeps = gm_fill_render_pass_deps(_dsRef.attachment != VK_ATTACHMENT_UNUSED, _fetch, deps);
        VkRenderPassCreateInfo rpci = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = _attCount,
            .pAttachments = contAtts,
            .subpassCount = 1u,
            .pSubpasses = &sub,
            .dependencyCount = nDeps,
            .pDependencies = deps,
        };
        bool contRpCached = false;
        VkRenderPass builtContRp = VK_NULL_HANDLE;
        if (gm_rp_cache_get_or_create(&rpci, &builtContRp, &contRpCached) == VK_SUCCESS &&
            builtContRp != VK_NULL_HANDLE) {
            VkFramebuffer contFb = VK_NULL_HANDLE;
            if (RDNA4R.coreDev.vk.create_framebuffer) {
                VkFramebufferCreateInfo fbci = {
                    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                    .renderPass = builtContRp,
                    .attachmentCount = _attCount,
                    .pAttachments = _attViews,
                    .width = _rtW ?: 1u,
                    .height = _rtH ?: 1u,
                    .layers = _rtLayers ?: 1u,
                };
                if (RDNA4R.coreDev.vk.create_framebuffer(RDNA4R.dev, &fbci, NULL, &contFb) == VK_SUCCESS &&
                    contFb != VK_NULL_HANDLE) {
                    _contRp = builtContRp;
                    _fb = contFb;
                }
            }
            [_cb rdna4DeferFramebuffer:contFb renderPass:contRpCached ? VK_NULL_HANDLE : builtContRp];
        }
    }
    VkRenderPass useRp = (_contRp != VK_NULL_HANDLE) ? _contRp : _rp;
    if (useRp == VK_NULL_HANDLE || _fb == VK_NULL_HANDLE) return;
    VkRenderPassBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .pNext = _hasSamplePos ? &rpSL : NULL,
        .renderPass = useRp,
        .framebuffer = _fb,
        .renderArea = { { 0, 0 }, { _rtW ?: 1u, _rtH ?: 1u } },
    };
    RDNA4R.coreDev.vk.cmd_begin_render_pass(_vkCmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    _inPass = YES;
    _sampleLocEmitted = NO;
    _dynDirty = GARNET_DYN_ALL;
    gm_draw_cache_reset(&_dc);
    gm_draw_dirty_on_pass_begin(&_dd);
    rdna4dc_enc_reset_bound(&_encCache.dc);
    _boundShaderObj = NO;
    _boundVsSo = VK_NULL_HANDLE;
    _boundFsSo = VK_NULL_HANDLE;
    if (_eds3) _eds3->dirty_mask = GM_EDS3_DIRTY_ALL;
}

- (void)rdna4EnsurePass GM_OBJC_DIRECT {
    [self rdna4EnsurePassForEnding:NO];
}

static BOOL gm_tex_aliases_pass_att(RDNA4RenderEncoder *enc, RDNA4Texture *t) {
    if (!enc || !t || !enc->_passAtts.count) return NO;
    RDNA4Texture *root = rdna4_tex_root(t);
    const VkImage img = root ? root->_img : t->_img;
    for (RDNA4Texture *att in enc->_passAtts) {
        if (!att) continue;
        RDNA4Texture *attRoot = rdna4_tex_root(att);
        if (att == t || (root && (att == root || attRoot == root))) return YES;
        if (img != VK_NULL_HANDLE && (att->_img == img || (attRoot && attRoot->_img == img))) return YES;
    }
    return NO;
}

- (void)rdna4TransitionBoundTexture:(RDNA4Texture *)t GM_OBJC_DIRECT GM_OBJC_EXT_RETAINED {
    if (!t || t->_img == VK_NULL_HANDLE || _vkCmd == VK_NULL_HANDLE) return;
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (gm_tex_aliases_pass_att(self, t)) {
        _passAttAliased = YES;
        return;
    }
    RDNA4Texture *trk = root ? root : t;
    if (trk->_shadowWaitSem != VK_NULL_HANDLE && trk->_shadowWaitVal != 0ull) {
        [_cb rdna4Retain:trk];
        [_cb rdna4AddExternalTimelineWait:trk->_shadowWaitSem
                                    value:trk->_shadowWaitVal
                                    stage:VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                          VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                          VK_PIPELINE_STAGE_TRANSFER_BIT];
        _ws2dCandidate = NO;
    }
    const BOOL writable = rdna4_texture_shader_writable(t);
    const VkImageLayout semWant = writable
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const VkImageLayout want = rdna4_use_layout(t, semWant);
    const uint64_t cbId = _cb ? _cb->_core.cb_id : 0ull;
    BOOL needUpload = rdna4_cb_needs_texture_upload(_cb, t, cbId);
    /* Host-coherent linear textures (_iosLinear / _bufLinear) do not record GPU copies;
     * kernel GFX submit preamble ACQUIRE_MEM provides Vulkan §6.9 submit-time host visibility,
     * so sync CPU seed state in-place without splitting an active render pass. */
    if (needUpload && (trk->_iosLinear || trk->_bufLinear)) {
        rdna4_tex_sync_linear_in_pass_for_cb(t, cbId);
        needUpload = NO;
    }
    if (trk->_vsOwned && trk->_vsId) {
        rdna4_vs_sync_tex_state(trk);
    }
    rdna4_ioaccel_vram_sync_tex_state(trk);
    const VkImageLayout curLay = trk->_layout;
    const BOOL unified = gm_dr_unified_layouts_enabled(&RDNA4R.coreDev) ? YES : NO;
    const BOOL hicDirty = atomic_load_explicit(&trk->_hicHostDirty, memory_order_acquire) ? YES : NO;

    /* Avoid splitting an active render pass repeatedly for a texture already
     * transitioned in this pass segment (e.g. ShaderRead|ShaderWrite storage images).
     * Explicit intra-pass ordering comes from memoryBarrierWithScope: / textureBarrier. */
    if ([_passBoundTexs containsObject:trk] && !needUpload && !hicDirty && !trk->_writtenDirty &&
        (curLay == want || (unified && curLay == VK_IMAGE_LAYOUT_GENERAL))) {
        return;
    }

    const BOOL dirty = trk->_writtenDirty || hicDirty;
    if (unified) {
        const gm_layout_use_t nextUse = writable ? GM_LAYOUT_USE_STORAGE : GM_LAYOUT_USE_SHADER_READ;
        if (trk->_layoutTracker.image != trk->_img) {
            const RDNA4Fmt *f = rdna4_fmt(trk->_pf);
            gm_dr_tracker_init(&trk->_layoutTracker, trk->_img,
                               f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT, true);
            trk->_layoutTracker.current_layout = trk->_layout;
        }
        if (!needUpload && !dirty && !gm_dr_needs_memory_barrier(&trk->_layoutTracker, nextUse)) {
            [_passBoundTexs addObject:trk];
            return;
        }
        if (_inPass) [self rdna4EndPass];
        if (needUpload) rdna4_cb_sync_texture_upload(_cb, _vkCmd, t, NO, cbId);
        rdna4_tex_to(_vkCmd, t, semWant);
        [_passBoundTexs addObject:trk];
        return;
    }
    if (!needUpload && curLay == want && !dirty) {
        [_passBoundTexs addObject:trk];
        return;
    }
    if (_inPass) [self rdna4EndPass];
    if (needUpload) rdna4_cb_sync_texture_upload(_cb, _vkCmd, t, NO, cbId);
    rdna4_tex_to(_vkCmd, t, semWant);
    [_passBoundTexs addObject:trk];
}

static inline void gm_sync_ds_for_pso(gm_draw_dirty_t *dd, RDNA4DepthStencilState *dsState,
                                      RDNA4RenderPipelineState *pso) {
    if (!dd) return;
    const gm_depth_stencil_state_t *base = dsState ? [dsState rdna4State] : NULL;
    if (pso && pso->_depthStencilWriteDisabled) {
        gm_depth_stencil_state_t eff;
        if (base) {
            eff = *base;
        } else {
            memset(&eff, 0, sizeof(eff));
            eff.depth_compare_op = VK_COMPARE_OP_ALWAYS;
            eff.front.compareOp = VK_COMPARE_OP_ALWAYS;
            eff.back.compareOp = VK_COMPARE_OP_ALWAYS;
        }
        eff.depth_write_enable = false;
        eff.front.writeMask = 0u;
        eff.back.writeMask = 0u;
        gm_draw_dirty_set_depth_stencil(dd, &eff);
        return;
    }
    gm_draw_dirty_set_depth_stencil(dd, base);
}

static inline BOOL gm_pso_can_use_shader_object(RDNA4RenderPipelineState *rp, BOOL provokingActive) {
    if (!rp || !rp->_useShaderObj) return NO;
    if (rp->_logicOpEnabled && !rp->_logicOpFloatSkip && !RDNA4R.cmdSetLogicOp) return NO;
    if (provokingActive && !RDNA4R.cmdSetProvokingVertexMode) return NO;
    return YES;
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pso {
    if (![pso isKindOfClass:RDNA4RenderPipelineState.class]) return;
    RDNA4RenderPipelineState *rp = (RDNA4RenderPipelineState *)pso;
    _basePso = rp;
    _pso = rp;
    [_cb rdna4Retain:rp];
    gm_sync_ds_for_pso(&_dd, _dsState, rp);
    if (_ws2dCandidate) {
        _ws2dPass.vs_shader = rp->_pm4VsShader;
        _ws2dPass.ps_shader = rp->_pm4PsShader;
    }
    if (_gfx3dCandidate) {
        _gfx3dPsoValid = NO;
        if (!rp->_isTess && !rp->_fetch && !rp->_icb && !rp->_rastOff && !rp->_rasterizerDisabled &&
            !rp->_logicOpEnabled && !rp->_isRenderFallback && !rp->_hasAddressRegistry &&
            rp->_hasFrag && rp->_maxAmp <= 1u && rp->_v5Facts.mask == 0ull &&
            !rp->_rtV.as.present && !rp->_rtV.ift.present &&
            !rp->_rtF.as.present && !rp->_rtF.ift.present &&
            g_radvExportGfx3dPm4V1 != NULL && RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE) {
            VkPipeline gfx3dVkp = [rp rdna4VkPipelineForDynamicRendering:_useDynamicRendering
                                                        sampleLocations:_hasSamplePos];
            if (gfx3dVkp != VK_NULL_HANDLE) {
                radv_darwin_gfx3d_pso_v1 tmpPso;
                memset(&tmpPso, 0, sizeof(tmpPso));
                tmpPso.struct_size = sizeof(tmpPso);
                if (g_radvExportGfx3dPm4V1(RDNA4R.dev, gfx3dVkp, &tmpPso) == 0 &&
                    gm_pm4_gfx3d_check_pso_eligibility(&tmpPso, RDNA4R.hotpathRouter.gc_version,
                                                       _colorCount, NULL) == GM_PM4_OK) {
                    _gfx3dPso = tmpPso;
                    _gfx3dPsoValid = YES;
                }
            }
        }
    }
    if (gm_eds3_is_enabled(&RDNA4R.coreDev)) {
        gm_sync_eds3_from_pso([self rdna4EnsureEds3], rp, _colorCount);
    }
    const BOOL psoFetch = [rp fetch] ? YES : NO;
    if (psoFetch != _fetch) {
        /* Defer pipeline binding until rdna4PrepareDrawTopology switches pass mode so a
         * legacy-render-pass fetch pipeline is never bound inside an open dynamic pass. */
        gm_draw_cache_reset(&_dc);
        rdna4dc_enc_reset_bound(&_encCache.dc);
        gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, [rp vkLayout]);
        _dynDirty = GARNET_DYN_ALL;
        return;
    }
    const BOOL wantDyn = (_useDynamicRendering && !psoFetch) ? YES : NO;
    if (wantDyn && gm_pso_can_use_shader_object(rp, _provokingVertexActive) &&
        gm_so_is_enabled(&RDNA4R.coreDev)) {
        gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, [rp vkLayout]);
        _dynDirty = GARNET_DYN_ALL;
        return;
    }
    if (_boundShaderObj && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
        (void)gm_so_cmd_unbind_graphics(&RDNA4R.coreDev, _vkCmd);
        _boundShaderObj = NO;
        _boundVsSo = VK_NULL_HANDLE;
        _boundFsSo = VK_NULL_HANDLE;
        gm_draw_cache_reset(&_dc);
        rdna4dc_enc_reset_bound(&_encCache.dc);
        gm_draw_dirty_on_subcb_rollover(&_dd);
    }
    VkPipeline vkp = [rp rdna4VkPipelineForDynamicRendering:wantDyn sampleLocations:_hasSamplePos];
    VkPipelineLayout vkl = [rp vkLayout];
    RDNA4RenderEncCache *sc = &_encCache;
    if (!rdna4dc_enc_pipe_same(&sc->dc, (uint64_t)(uintptr_t)vkp)) {
        _dynDirty = GARNET_DYN_ALL;
        gm_draw_dirty_on_pipeline_switch(&_dd, vkp, vkl);
        if (gm_draw_cache_bind_pipeline(&_dc, vkp) && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok &&
            vkp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.cmd_bind_pipeline) {
            RDNA4R.coreDev.vk.cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkp);
        }
    }
}

- (void)setViewport:(MTLViewport)vp {
    _vp = vp;
    if (_extraVps) _extraVps[0] = vp;
    _nvp = 1u;
    VkViewport vkv = gm_mtl_to_vk_viewport(vp);
    gm_draw_dirty_set_viewports(&_dd, &vkv, 1u);
}

- (void)setViewports:(const MTLViewport *)vps count:(NSUInteger)count {
    if (!vps || !count) return;
    const uint32_t maxV = RDNA4R.maxViewports ?: 1u;
    if (count > maxV || count > 16u) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"setViewports: count %lu > maxViewports %u",
                        (unsigned long)count, maxV]];
        return;
    }
    NSUInteger n = count;
    _vp = vps[0];
    _nvp = (uint32_t)n;
    if (n > 1u && !_extraVps) _extraVps = (MTLViewport *)calloc(16u, sizeof(MTLViewport));
    VkViewport vkvs[16];
    for (NSUInteger i = 0; i < n; ++i) {
        if (_extraVps) _extraVps[i] = vps[i];
        vkvs[i] = gm_mtl_to_vk_viewport(vps[i]);
    }
    gm_draw_dirty_set_viewports(&_dd, vkvs, (uint32_t)n);
}

- (void)setScissorRect:(MTLScissorRect)rect {
    _sr = rect;
    if (_extraSrs) _extraSrs[0] = rect;
    _nsr = 1u;
    VkRect2D sc = gm_mtl_to_vk_scissor(rect);
    gm_draw_dirty_set_scissors(&_dd, &sc, 1u);
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (!rects || !count) return;
    const uint32_t maxV = RDNA4R.maxViewports ?: 1u;
    if (count > maxV || count > 16u) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"setScissorRects: count %lu > maxViewports %u",
                        (unsigned long)count, maxV]];
        return;
    }
    NSUInteger n = count;
    _sr = rects[0];
    _nsr = (uint32_t)n;
    if (n > 1u && !_extraSrs) _extraSrs = (MTLScissorRect *)calloc(16u, sizeof(MTLScissorRect));
    VkRect2D scs[16];
    for (NSUInteger i = 0; i < n; ++i) {
        if (_extraSrs) _extraSrs[i] = rects[i];
        scs[i] = gm_mtl_to_vk_scissor(rects[i]);
    }
    gm_draw_dirty_set_scissors(&_dd, scs, (uint32_t)n);
}

- (void)setCullMode:(MTLCullMode)mode {
    VkCullModeFlags cull = (mode == MTLCullModeFront) ? VK_CULL_MODE_FRONT_BIT :
                           (mode == MTLCullModeBack) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    _cull = cull;
    gm_draw_dirty_set_cull_mode(&_dd, cull);
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    _wind = winding;
    VkFrontFace front = (winding == MTLWindingClockwise) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    _front = front;
    gm_draw_dirty_set_front_face(&_dd, front);
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {
    _fillMode = mode;
    _fillLine = (mode == MTLTriangleFillModeLines);
    VkPolygonMode pm = _fillLine ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    gm_draw_dirty_set_polygon_mode(&_dd, pm);
    if (_eds3) gm_eds3_set_polygon_mode(_eds3, pm);
}

- (void)setDepthClipMode:(MTLDepthClipMode)mode {
    _depthClipMode = mode;
    _depthClamp = (mode == MTLDepthClipModeClamp);
    const BOOL clip = _depthClamp ? NO : YES;
    gm_draw_dirty_set_depth_clamp(&_dd, _depthClamp ? VK_TRUE : VK_FALSE);
    gm_draw_dirty_set_depth_clip(&_dd, clip ? VK_TRUE : VK_FALSE);
    if (_eds3) {
        gm_eds3_set_depth_clamp(_eds3, _depthClamp ? true : false);
        gm_eds3_set_depth_clip(_eds3, clip ? true : false);
    }
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    _bias[0] = depthBias;
    _bias[1] = clamp;
    _bias[2] = slopeScale;
    gm_draw_dirty_set_depth_bias(&_dd, depthBias, clamp, slopeScale);
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    _blend[0] = r; _blend[1] = g; _blend[2] = b; _blend[3] = a;
    gm_draw_dirty_set_blend_constants(&_dd, _blend);
}

- (void)setStencilReferenceValue:(uint32_t)ref {
    [self setStencilFrontReferenceValue:ref backReferenceValue:ref];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontRef backReferenceValue:(uint32_t)backRef {
    _sref[0] = frontRef;
    _sref[1] = backRef;
    gm_draw_dirty_set_stencil_ref(&_dd, frontRef, backRef);
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)ds {
    if (!ds) {
        _dsState = nil;
        gm_sync_ds_for_pso(&_dd, nil, _pso);
        return;
    }
    if (![ds isKindOfClass:RDNA4DepthStencilState.class]) return;
    _dsState = (RDNA4DepthStencilState *)ds;
    [_cb rdna4Retain:_dsState];
    gm_sync_ds_for_pso(&_dd, _dsState, _pso);
}

- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (!_visBuf) return;
    gm_vis_mode_t m = (mode == MTLVisibilityResultModeBoolean) ? GM_VIS_MODE_BOOLEAN :
                      (mode == MTLVisibilityResultModeCounting) ? GM_VIS_MODE_COUNTING : GM_VIS_MODE_DISABLED;
    if (m != GM_VIS_MODE_DISABLED && !_occ) {
        _occ = (gm_occ_t *)calloc(1u, sizeof(gm_occ_t));
        if (!_occ) return;
        gm_occ_init(_occ, (uint64_t)_visBuf->_len);
    }
    if (m != GM_VIS_MODE_DISABLED && _occPool == VK_NULL_HANDLE) {
        if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_query_pool) return;
        VkQueryPoolCreateInfo qci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_OCCLUSION,
            .queryCount = GM_OCC_MAX_QUERIES,
        };
        if (RDNA4R.coreDev.vk.create_query_pool(RDNA4R.dev, &qci, NULL, &_occPool) != VK_SUCCESS) {
            _occPool = VK_NULL_HANDLE;
            return;
        }
        [_cb rdna4DeferQueryPool:_occPool];
        if (_inPass) [self rdna4EndPass];
        if (RDNA4R.coreDev.vk.cmd_reset_query_pool && _vkCmd != VK_NULL_HANDLE) {
            RDNA4R.coreDev.vk.cmd_reset_query_pool(_vkCmd, _occPool, 0u, GM_OCC_MAX_QUERIES);
        }
    }
    if (_occPool == VK_NULL_HANDLE || !_occ) return;
    uint32_t endIdx = 0u;
    if (gm_occ_end(_occ, &endIdx) && RDNA4R.coreDev.vk.cmd_end_query) {
        RDNA4R.coreDev.vk.cmd_end_query(_vkCmd, _occPool, endIdx);
    }
    (void)gm_occ_set(_occ, m, (uint64_t)offset);
}

/* ---- Dynamic Store Actions & Vertex Amplification ---- */
- (void)rdna4RebuildInitialRenderPass GM_OBJC_DIRECT {
    if (_passStartedOnce || !_attCount || !_pb || !RDNA4R.ok || !RDNA4R.coreDev.vk.create_render_pass) return;
    VkSubpassDescription sub = {
        .flags = (_fetch && RDNA4R.orderedColorAccess)
            ? VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT : 0u,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = _fetch ? _colorCount : 0u,
        .pInputAttachments = (_fetch && _colorCount) ? _inputRefs : NULL,
        .colorAttachmentCount = _colorCount,
        .pColorAttachments = _colorCount ? _colorRefs : NULL,
        .pResolveAttachments = (_colorCount && _hasResolve) ? _resolveRefs : NULL,
        .pDepthStencilAttachment = (_dsRef.attachment != VK_ATTACHMENT_UNUSED) ? &_dsRef : NULL,
    };
    VkSubpassDependency deps[3];
    uint32_t nDeps = gm_fill_render_pass_deps(_dsRef.attachment != VK_ATTACHMENT_UNUSED, _fetch, deps);
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = _attCount,
        .pAttachments = _pb->att_descs,
        .subpassCount = 1u,
        .pSubpasses = &sub,
        .dependencyCount = nDeps,
        .pDependencies = deps,
    };
    VkRenderPass fresh = VK_NULL_HANDLE;
    bool freshCached = false;
    if (gm_rp_cache_get_or_create(&rpci, &fresh, &freshCached) == VK_SUCCESS && fresh != VK_NULL_HANDLE) {
        _rp = fresh;
        VkFramebuffer freshFb = VK_NULL_HANDLE;
        if (RDNA4R.coreDev.vk.create_framebuffer) {
            VkFramebufferCreateInfo fbci = {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = fresh,
                .attachmentCount = _attCount,
                .pAttachments = _attViews,
                .width = _rtW ?: 1u,
                .height = _rtH ?: 1u,
                .layers = _rtLayers ?: 1u,
            };
            if (RDNA4R.coreDev.vk.create_framebuffer(RDNA4R.dev, &fbci, NULL, &freshFb) == VK_SUCCESS &&
                freshFb != VK_NULL_HANDLE) {
                _fb = freshFb;
            }
        }
        [_cb rdna4DeferFramebuffer:freshFb renderPass:freshCached ? VK_NULL_HANDLE : fresh];
    }
}

- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    if (_ended || colorAttachmentIndex >= 8u) return;
    const gm_mtl_store_action_t drStore = gm_mtl_store_to_dr(storeAction);
    _lateColorStore[colorAttachmentIndex] = drStore;
    if (_passStartedOnce || !_pb) return;
    if (_useDynamicRendering) {
        const bool hasRes = (_pb->dr_desc.color[colorAttachmentIndex].resolve_view != VK_NULL_HANDLE);
        _pb->dr_desc.color[colorAttachmentIndex].store_action = gm_dr_split_safe_store_action(drStore, hasRes);
        (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
        return;
    }
    uint32_t ci = _colorRefs[colorAttachmentIndex].attachment;
    if (ci < _attCount) {
        /* Preserve STORE on color attachments so mid-pass splits never discard draws. */
        if (_pb->att_descs[ci].storeOp != VK_ATTACHMENT_STORE_OP_STORE) {
            BOOL hasRes = (_resolveRefs[colorAttachmentIndex].attachment != VK_ATTACHMENT_UNUSED);
            _pb->att_descs[ci].storeOp = hasRes ? VK_ATTACHMENT_STORE_OP_STORE : gm_mtl_store_op(storeAction, NO);
            [self rdna4RebuildInitialRenderPass];
        }
    }
}

- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex {
    (void)storeActionOptions; (void)colorAttachmentIndex;
}

- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_hasDepthAtt) return;
    const gm_mtl_store_action_t drStore = gm_mtl_store_to_dr(storeAction);
    _lateDepthStore = drStore;
    if (_passStartedOnce || !_pb) return;
    if (_useDynamicRendering) {
        const bool hasRes = (_pb->dr_desc.depth.resolve_view != VK_NULL_HANDLE);
        _pb->dr_desc.depth.store_action = gm_dr_split_safe_store_action(drStore, hasRes);
        (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
        return;
    }
    if (_dsRef.attachment >= _attCount) return;
    if (_pb->att_descs[_dsRef.attachment].storeOp != VK_ATTACHMENT_STORE_OP_STORE) {
        _pb->att_descs[_dsRef.attachment].storeOp = gm_mtl_store_op(storeAction, NO);
        [self rdna4RebuildInitialRenderPass];
    }
}

- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { (void)storeActionOptions; }

- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_hasStencilAtt) return;
    const gm_mtl_store_action_t drStore = gm_mtl_store_to_dr(storeAction);
    _lateStencilStore = drStore;
    if (_passStartedOnce || !_pb) return;
    if (_useDynamicRendering) {
        const bool hasRes = (_pb->dr_desc.stencil.resolve_view != VK_NULL_HANDLE);
        _pb->dr_desc.stencil.store_action = gm_dr_split_safe_store_action(drStore, hasRes);
        (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
        return;
    }
    if (_dsRef.attachment >= _attCount) return;
    if (_pb->att_descs[_dsRef.attachment].stencilStoreOp != VK_ATTACHMENT_STORE_OP_STORE) {
        _pb->att_descs[_dsRef.attachment].stencilStoreOp = gm_mtl_store_op(storeAction, NO);
        [self rdna4RebuildInitialRenderPass];
    }
}

- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { (void)storeActionOptions; }

/* ---- Apple Metal SPIs (resolve texture override & GL-compat state) ---- */
- (NSUInteger)getType { return 0; }
- (void)enableNullBufferBinds:(BOOL)enable { (void)enable; }
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode { (void)mode; }
- (void)setDepthCleared { _depthCleared = YES; }
- (void)setStencilCleared { _stencilCleared = YES; }
- (void)setPointSize:(float)size { _pointSize = (size > 0.0f) ? size : 1.0f; }
- (void)setAlphaTestReferenceValue:(float)value { _alphaTestRef = value; }
- (void)setClipMode:(NSUInteger)mode { [self setDepthClipMode:(MTLDepthClipMode)mode]; }
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:(MTLDepthClipMode)mode]; }
- (void)setTriangleFrontFillMode:(MTLTriangleFillMode)front backFillMode:(MTLTriangleFillMode)back {
    (void)back;
    [self setTriangleFillMode:front];
}
- (void)setPrimitiveRestartEnabled:(BOOL)enabled {
    [self setPrimitiveRestartEnabled:enabled index:0xFFFFFFFFu];
}
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index {
    _primRestartOverride = YES;
    _primRestartEnabled = enabled;
    _primRestartIndex = index;
    gm_draw_dirty_set_primitive_restart(&_dd, enabled ? true : false, true);
}
- (void)setProvokingVertexMode:(NSUInteger)mode {
    VkProvokingVertexModeEXT vkMode = (mode != 0u)
        ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
        : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
    _provokingVertexMode = vkMode;
    if (RDNA4R.cmdSetProvokingVertexMode && RDNA4R.eds3ProvokingVertexMode) {
        _provokingVertexActive = YES;
        gm_draw_dirty_set_provoking_vertex(&_dd, vkMode, true);
    }
}
- (void)setViewportTransformEnabled:(BOOL)enabled {
    _viewportTransformDisabled = !enabled;
}

static inline void gm_dr_upgrade_resolve_store(gm_mtl_store_action_t *sa) {
    if (!sa) return;
    if (*sa == GM_MTL_STORE_STORE || *sa == GM_MTL_STORE_UNKNOWN) {
        *sa = GM_MTL_STORE_STORE_AND_MS_RESOLVE;
    } else if (*sa == GM_MTL_STORE_DONT_CARE) {
        *sa = GM_MTL_STORE_MS_RESOLVE;
    }
}

- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                         level:(NSUInteger)level yInvert:(BOOL)yInvert atIndex:(NSUInteger)idx {
    (void)plane;
    if (_ended || idx >= 8u || idx >= _colorCount) return;
    if (slice > UINT32_MAX || level > UINT32_MAX) return;
    RDNA4Texture *rt = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    RDNA4Texture *srcTex = _colorAttTex[idx];
    if (rt && rt->_hostReadOnly) {
        _hostWriteDropped = YES;
        [_cb rdna4Fail:rdna4_err(60, @"read-only NoCopy resolve texture rejected")];
        return;
    }
    if (_passStartedOnce) {
        /* Pass already started (e.g. AppleMetalOpenGLRenderer merged MSAA resolve from
         * _gldBlitFramebufferData): defer the resolve/blit until right after endRendering. */
        _lateColorDst[idx] = rt;
        memset(&_lateColorMeta[idx], 0, sizeof(_lateColorMeta[idx]));
        if (rt && srcTex) {
            [_cb rdna4Retain:rt];
            const BOOL fullResolveOverwrite = gm_dr_is_full_resolve_overwrite(
                GM_MTL_STORE_MS_RESOLVE,
                (uint32_t)level, (uint32_t)slice,
                _rtW, _rtH, (uint32_t)rt->_w, (uint32_t)rt->_h) ? YES : NO;
            [_cb rdna4IOWritten:rt skipIoAccelPageon:fullResolveOverwrite];
            _lateColorMeta[idx] = (GMRenderYInvMeta){
                .active = YES,
                .yInvert = yInvert,
                .srcSlice = _colorAttSlice[idx],
                .srcLevel = _colorAttLevel[idx],
                .dstSlice = (uint32_t)slice,
                .dstLevel = (uint32_t)level,
                .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
            };
        }
        return;
    }
    _lateColorDst[idx] = nil;
    memset(&_lateColorMeta[idx], 0, sizeof(_lateColorMeta[idx]));
    _yInvColorDst[idx] = nil;
    _yInvColorTmp[idx] = nil;
    memset(&_yInvColorMeta[idx], 0, sizeof(_yInvColorMeta[idx]));
    if (rt) {
        [_cb rdna4Retain:rt];
        const BOOL fullResolveOverwrite = gm_dr_is_full_resolve_overwrite(
            GM_MTL_STORE_MS_RESOLVE,
            (uint32_t)level, (uint32_t)slice,
            _rtW, _rtH, (uint32_t)rt->_w, (uint32_t)rt->_h) ? YES : NO;
        [_cb rdna4IOWritten:rt skipIoAccelPageon:fullResolveOverwrite];
        [_passAtts addObject:rt];
    }
    const RDNA4Fmt *srcFmt = srcTex ? rdna4_fmt(srcTex->_pf) : NULL;
    const RDNA4Fmt *rtFmt = rt ? rdna4_fmt(rt->_pf) : NULL;
    const BOOL fmtDiffers = (srcFmt && rtFmt && srcFmt->vk != rtFmt->vk) ? YES : NO;
    VkImageView resView = VK_NULL_HANDLE;
    if (rt && (yInvert || fmtDiffers)) {
        if (srcTex && srcTex->_samples > 1u) {
            const uint32_t attW = (uint32_t)((srcTex->_w >> _colorAttLevel[idx]) ?: 1u);
            const uint32_t attH = (uint32_t)((srcTex->_h >> _colorAttLevel[idx]) ?: 1u);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:srcTex->_pf
                                                                                          width:attW
                                                                                         height:attH
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            RDNA4Texture *tmp = (RDNA4Texture *)[_dev newTextureWithDescriptor:td];
            if (tmp) {
                [_cb rdna4Retain:tmp];
                [_passAtts addObject:tmp];
                _yInvColorDst[idx] = rt;
                _yInvColorTmp[idx] = tmp;
                _yInvColorMeta[idx] = (GMRenderYInvMeta){
                    .active = YES,
                    .yInvert = yInvert,
                    .srcSlice = 0u,
                    .srcLevel = 0u,
                    .dstSlice = (uint32_t)slice,
                    .dstLevel = (uint32_t)level,
                    .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                };
                if (_vkCmd != VK_NULL_HANDLE) rdna4_tex_to(_vkCmd, tmp, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                resView = [tmp rdna4AttachmentViewLevel:0u slice:0u layerCount:_rtLayers];
                if (_useDynamicRendering && _pb) {
                    gm_dr_upgrade_resolve_store(&_pb->dr_desc.color[idx].store_action);
                }
            }
        } else if (srcTex) {
            _yInvColorDst[idx] = rt;
            _yInvColorMeta[idx] = (GMRenderYInvMeta){
                .active = YES,
                .yInvert = yInvert,
                .srcSlice = _colorAttSlice[idx],
                .srcLevel = _colorAttLevel[idx],
                .dstSlice = (uint32_t)slice,
                .dstLevel = (uint32_t)level,
                .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
            };
        }
    } else if (rt) {
        if (_vkCmd != VK_NULL_HANDLE) rdna4_tex_to(_vkCmd, rt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        resView = [rt rdna4AttachmentViewLevel:level slice:slice layerCount:_rtLayers];
        if (_useDynamicRendering && _pb && srcTex && srcTex->_samples > 1u) {
            gm_dr_upgrade_resolve_store(&_pb->dr_desc.color[idx].store_action);
        }
    }
    if (_useDynamicRendering && _pb) {
        _pb->dr_desc.color[idx].resolve_view = resView;
        (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
    } else if (!_useDynamicRendering && _colorResAttIdx[idx] < _attCount) {
        _attViews[_colorResAttIdx[idx]] = resView;
        if (resView == VK_NULL_HANDLE) _resolveRefs[idx].attachment = VK_ATTACHMENT_UNUSED;
        [self rdna4RebuildInitialRenderPass];
    }
}

- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                         level:(NSUInteger)level atIndex:(NSUInteger)idx {
    [self setColorResolveTexture:tex slice:slice depthPlane:plane level:level yInvert:NO atIndex:idx];
}

- (void)setDepthResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                         level:(NSUInteger)level yInvert:(BOOL)yInvert {
    (void)plane;
    if (_ended || !_hasDepthAtt) return;
    if (slice > UINT32_MAX || level > UINT32_MAX) return;
    RDNA4Texture *rt = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (rt && rt->_hostReadOnly) {
        _hostWriteDropped = YES;
        [_cb rdna4Fail:rdna4_err(60, @"read-only NoCopy depth resolve texture rejected")];
        return;
    }
    if (_passStartedOnce) {
        _lateDepthDst = rt;
        memset(&_lateDepthMeta, 0, sizeof(_lateDepthMeta));
        if (rt && _dsAttTex) {
            [_cb rdna4Retain:rt];
            [_cb rdna4IOWritten:rt];
            _lateDepthMeta = (GMRenderYInvMeta){
                .active = YES,
                .yInvert = yInvert,
                .srcSlice = _dsAttSlice,
                .srcLevel = _dsAttLevel,
                .dstSlice = (uint32_t)slice,
                .dstLevel = (uint32_t)level,
                .aspect = VK_IMAGE_ASPECT_DEPTH_BIT,
            };
        }
        return;
    }
    _lateDepthDst = nil;
    memset(&_lateDepthMeta, 0, sizeof(_lateDepthMeta));
    _yInvDepthDst = nil;
    _yInvDepthTmp = nil;
    memset(&_yInvDepthMeta, 0, sizeof(_yInvDepthMeta));
    if (rt) {
        [_cb rdna4Retain:rt];
        [_cb rdna4IOWritten:rt];
        [_passAtts addObject:rt];
    }
    const RDNA4Fmt *dsFmt = _dsAttTex ? rdna4_fmt(_dsAttTex->_pf) : NULL;
    const RDNA4Fmt *rtFmt = rt ? rdna4_fmt(rt->_pf) : NULL;
    const BOOL fmtDiffers = (dsFmt && rtFmt && dsFmt->vk != rtFmt->vk) ? YES : NO;
    VkImageView resView = VK_NULL_HANDLE;
    if (rt && (yInvert || fmtDiffers) && _dsAttTex) {
        if (_dsAttTex->_samples > 1u) {
            const uint32_t attW = (uint32_t)((_dsAttTex->_w >> _dsAttLevel) ?: 1u);
            const uint32_t attH = (uint32_t)((_dsAttTex->_h >> _dsAttLevel) ?: 1u);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:_dsAttTex->_pf
                                                                                          width:attW
                                                                                         height:attH
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            RDNA4Texture *tmp = (RDNA4Texture *)[_dev newTextureWithDescriptor:td];
            if (tmp) {
                [_cb rdna4Retain:tmp];
                [_passAtts addObject:tmp];
                _yInvDepthDst = rt;
                _yInvDepthTmp = tmp;
                _yInvDepthMeta = (GMRenderYInvMeta){
                    .active = YES,
                    .yInvert = yInvert,
                    .srcSlice = 0u,
                    .srcLevel = 0u,
                    .dstSlice = (uint32_t)slice,
                    .dstLevel = (uint32_t)level,
                    .aspect = VK_IMAGE_ASPECT_DEPTH_BIT,
                };
                if (_vkCmd != VK_NULL_HANDLE) rdna4_tex_to(_vkCmd, tmp, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                resView = [tmp rdna4AttachmentViewLevel:0u slice:0u layerCount:_rtLayers];
                if (_useDynamicRendering && _pb) {
                    gm_dr_upgrade_resolve_store(&_pb->dr_desc.depth.store_action);
                }
            }
        } else {
            _yInvDepthDst = rt;
            _yInvDepthMeta = (GMRenderYInvMeta){
                .active = YES,
                .yInvert = yInvert,
                .srcSlice = _dsAttSlice,
                .srcLevel = _dsAttLevel,
                .dstSlice = (uint32_t)slice,
                .dstLevel = (uint32_t)level,
                .aspect = VK_IMAGE_ASPECT_DEPTH_BIT,
            };
        }
    } else if (rt) {
        if (_vkCmd != VK_NULL_HANDLE) rdna4_tex_to(_vkCmd, rt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        resView = [rt rdna4AttachmentViewLevel:level slice:slice layerCount:_rtLayers];
        if (_useDynamicRendering && _pb && _dsAttTex && _dsAttTex->_samples > 1u) {
            gm_dr_upgrade_resolve_store(&_pb->dr_desc.depth.store_action);
        }
    }
    if (_useDynamicRendering && _pb) {
        _pb->dr_desc.depth.resolve_view = resView;
        (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
    }
}

- (void)setDepthResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                         level:(NSUInteger)level {
    [self setDepthResolveTexture:tex slice:slice depthPlane:plane level:level yInvert:NO];
}

- (void)setStencilResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                           level:(NSUInteger)level yInvert:(BOOL)yInvert {
    (void)plane;
    if (_ended || !_hasStencilAtt) return;
    if (slice > UINT32_MAX || level > UINT32_MAX) return;
    RDNA4Texture *rt = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (rt && rt->_hostReadOnly) {
        _hostWriteDropped = YES;
        [_cb rdna4Fail:rdna4_err(60, @"read-only NoCopy stencil resolve texture rejected")];
        return;
    }
    if (_passStartedOnce) {
        _lateStencilDst = rt;
        memset(&_lateStencilMeta, 0, sizeof(_lateStencilMeta));
        if (rt && _dsAttTex) {
            [_cb rdna4Retain:rt];
            [_cb rdna4IOWritten:rt];
            _lateStencilMeta = (GMRenderYInvMeta){
                .active = YES,
                .yInvert = yInvert,
                .srcSlice = _dsAttSlice,
                .srcLevel = _dsAttLevel,
                .dstSlice = (uint32_t)slice,
                .dstLevel = (uint32_t)level,
                .aspect = VK_IMAGE_ASPECT_STENCIL_BIT,
            };
        }
        return;
    }
    _lateStencilDst = nil;
    memset(&_lateStencilMeta, 0, sizeof(_lateStencilMeta));
    _yInvStencilDst = nil;
    _yInvStencilTmp = nil;
    memset(&_yInvStencilMeta, 0, sizeof(_yInvStencilMeta));
    if (rt) {
        [_cb rdna4Retain:rt];
        [_cb rdna4IOWritten:rt];
        [_passAtts addObject:rt];
    }
    const RDNA4Fmt *dsFmt = _dsAttTex ? rdna4_fmt(_dsAttTex->_pf) : NULL;
    const RDNA4Fmt *rtFmt = rt ? rdna4_fmt(rt->_pf) : NULL;
    const BOOL fmtDiffers = (dsFmt && rtFmt && dsFmt->vk != rtFmt->vk) ? YES : NO;
    VkImageView resView = VK_NULL_HANDLE;
    if (rt && (yInvert || fmtDiffers) && _dsAttTex) {
        if (_dsAttTex->_samples > 1u) {
            const uint32_t attW = (uint32_t)((_dsAttTex->_w >> _dsAttLevel) ?: 1u);
            const uint32_t attH = (uint32_t)((_dsAttTex->_h >> _dsAttLevel) ?: 1u);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:_dsAttTex->_pf
                                                                                          width:attW
                                                                                         height:attH
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            RDNA4Texture *tmp = (RDNA4Texture *)[_dev newTextureWithDescriptor:td];
            if (tmp) {
                [_cb rdna4Retain:tmp];
                [_passAtts addObject:tmp];
                _yInvStencilDst = rt;
                _yInvStencilTmp = tmp;
                _yInvStencilMeta = (GMRenderYInvMeta){
                    .active = YES,
                    .yInvert = yInvert,
                    .srcSlice = 0u,
                    .srcLevel = 0u,
                    .dstSlice = (uint32_t)slice,
                    .dstLevel = (uint32_t)level,
                    .aspect = VK_IMAGE_ASPECT_STENCIL_BIT,
                };
                if (_vkCmd != VK_NULL_HANDLE) rdna4_tex_to(_vkCmd, tmp, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                resView = [tmp rdna4AttachmentViewLevel:0u slice:0u layerCount:_rtLayers];
                if (_useDynamicRendering && _pb) {
                    gm_dr_upgrade_resolve_store(&_pb->dr_desc.stencil.store_action);
                }
            }
        } else {
            _yInvStencilDst = rt;
            _yInvStencilMeta = (GMRenderYInvMeta){
                .active = YES,
                .yInvert = yInvert,
                .srcSlice = _dsAttSlice,
                .srcLevel = _dsAttLevel,
                .dstSlice = (uint32_t)slice,
                .dstLevel = (uint32_t)level,
                .aspect = VK_IMAGE_ASPECT_STENCIL_BIT,
            };
        }
    } else if (rt) {
        if (_vkCmd != VK_NULL_HANDLE) rdna4_tex_to(_vkCmd, rt, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        resView = [rt rdna4AttachmentViewLevel:level slice:slice layerCount:_rtLayers];
        if (_useDynamicRendering && _pb && _dsAttTex && _dsAttTex->_samples > 1u) {
            gm_dr_upgrade_resolve_store(&_pb->dr_desc.stencil.store_action);
        }
    }
    if (_useDynamicRendering && _pb) {
        _pb->dr_desc.stencil.resolve_view = resView;
        (void)gm_dr_build_rendering_info(&RDNA4R.coreDev, &_pb->dr_desc, &_pb->dr_built);
    }
}

- (void)setStencilResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                           level:(NSUInteger)level {
    [self setStencilResolveTexture:tex slice:slice depthPlane:plane level:level yInvert:NO];
}

- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings {
    _ampCount = count ?: 1u;
    _ampHasMappings = (viewMappings != NULL && count > 0u);
    if (_ampHasMappings) {
        NSUInteger n = count > RDNA4AMP_MAX_SUPPORTED_COUNT ? RDNA4AMP_MAX_SUPPORTED_COUNT : count;
        for (NSUInteger i = 0; i < n; ++i) {
            _ampMappings[i].viewport_offset = viewMappings[i].viewportArrayIndexOffset;
            _ampMappings[i].layer_offset = viewMappings[i].renderTargetArrayIndexOffset;
        }
    }
}

/* ---- Vertex stage bindings ---- */
- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (!_pb) return;
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b && !b->_isRingChunk) {
        [_cb rdna4Retain:b];
        [b rdna4NotePreEncodeWrite:(b->_hasManaged ? YES : NO) optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    if (_vRt && idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
        _vRt->as[idx] = nil;
        _vRt->ift[idx] = nil;
        _vRt->iftMask &= ~(1u << idx);
    }
    rdna4_stage_set_buf(&_pb->vslots, (uint32_t)idx, b, (uint64_t)off);
    if (_sc) gm_render_stage_set_buf(&_sc->sv, (uint32_t)idx, b, (uint64_t)off);
    _resSnapDirty = YES;
}

- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) _vbufStrides[idx] = (uint32_t)stride;
    [self setVertexBuffer:buf offset:off atIndex:idx];
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs
        attributeStrides:(const NSUInteger *)strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        NSUInteger slot = range.location + i;
        if (strides && slot < 31u) _vbufStrides[slot] = (uint32_t)strides[i];
        [self setVertexBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:slot];
    }
}

- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_pb && idx < GM_STAGE_MAX_BUFS) _pb->vslots.bufs[idx].offset = (uint64_t)off;
    if (_sc && idx < 31u) _sc->sv.buf[idx].off = (uint64_t)off;
}

- (void)setVertexBufferOffset:(NSUInteger)off attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) _vbufStrides[idx] = (uint32_t)stride;
    [self setVertexBufferOffset:off atIndex:idx];
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setVertexBuffer:(id<MTLBuffer>)b offset:off atIndex:idx];
    } else if (len > 0u && bytes != NULL) {
        [_cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                 @"Out of memory allocating inline vertex bytes")];
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) _vbufStrides[idx] = (uint32_t)stride;
    [self setVertexBytes:bytes length:len atIndex:idx];
}

- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (!_pb || idx >= GM_STAGE_MAX_TEXS) return;
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    const uint64_t aliasBit = UINT64_C(1) << (idx % 64u);
    if (t && gm_tex_aliases_pass_att(self, t)) _vAttAliasMask[idx / 64u] |= aliasBit;
    else _vAttAliasMask[idx / 64u] &= ~aliasBit;
    _passAttAliased = ((_vAttAliasMask[0] | _vAttAliasMask[1] | _fAttAliasMask[0] | _fAttAliasMask[1]) != 0ull) ? YES : NO;
    if (t) {
        [_cb rdna4Retain:t];
        [_cb rdna4TouchLinearTexture:t];
        [self rdna4TransitionBoundTexture:t];
    }
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    _pb->vslots.tex_res_ids[idx] = rid;
    gm_stage_cache_tex_meta(&_pb->vslots, (uint32_t)idx, rid ? t : nil);
    if (idx < 64u) {
        if (rid) _pb->vslots.tex_mask_lo |= (1ull << idx);
        else _pb->vslots.tex_mask_lo &= ~(1ull << idx);
    } else {
        if (rid) _pb->vslots.tex_mask_hi |= (1ull << (idx - 64u));
        else _pb->vslots.tex_mask_hi &= ~(1ull << (idx - 64u));
    }
    if (_sc) gm_render_stage_set_tex(&_sc->sv, (uint32_t)idx, t);
    _resSnapDirty = YES;
}

- (void)setVertexTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (!_pb || idx >= GM_STAGE_MAX_SAMPS) return;
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? [s rdna4ResourceId] : 0ull;
    _pb->vslots.samp_res_ids[idx] = rid;
    if (rid) _pb->vslots.samp_mask |= (1u << idx);
    else _pb->vslots.samp_mask &= ~(1u << idx);
    if (_sc) gm_render_stage_set_smp(&_sc->sv, (uint32_t)idx, s);
    _resSnapDirty = YES;
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)samp lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)idx {
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) s = [s rdna4BindingWithLODMinClamp:lodMin lodMaxClamp:lodMax error:NULL] ?: s;
    [self setVertexSamplerState:(id<MTLSamplerState>)s atIndex:idx];
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)samp lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax lodBias:(float)lodBias atIndex:(NSUInteger)idx {
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) s = [s rdna4BindingWithLODMinClamp:lodMin lodMaxClamp:lodMax lodBias:lodBias error:NULL] ?: s;
    [self setVertexSamplerState:(id<MTLSamplerState>)s atIndex:idx];
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samps lodMinClamps:(const float *)lodMins
                  lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        float mn = lodMins ? lodMins[i] : 0.0f;
        float mx = lodMaxs ? lodMaxs[i] : 1000.0f;
        [self setVertexSamplerState:samps ? samps[i] : nil lodMinClamp:mn lodMaxClamp:mx atIndex:range.location + i];
    }
}

- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)vft atBufferIndex:(NSUInteger)idx {
    if (idx >= 31u) return;
    if (vft) {
        [_cb rdna4Retain:vft];
        [_cb rdna4MarkIndirectArgbufOrRT];
        if ([vft respondsToSelector:@selector(rdna4BackingBuffer)]) {
            id buf = ((id (*)(id, SEL))objc_msgSend)(vft, @selector(rdna4BackingBuffer));
            [self setVertexBuffer:buf offset:0 atIndex:idx];
            return;
        }
    }
    [self setVertexBuffer:nil offset:0 atIndex:idx];
}

- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)vfts withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexVisibleFunctionTable:vfts ? vfts[i] : nil atBufferIndex:range.location + i];
    }
}

- (void)setVertexIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)ift atBufferIndex:(NSUInteger)idx {
    if ([_cb rdna4Error]) return;
    RDNA4RTStageSlots *vrt = [self rdna4EnsureVRt];
    if (!vrt) return;
    RDNA4Buffer *backing = nil;
    if (!rdna4_rt_encoder_bind_ift(_cb, _dev, "vertex", vrt, ift, idx, &backing)) return;
    [self setVertexBuffer:(id<MTLBuffer>)backing offset:0 atIndex:idx];
    if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
        vrt->ift[idx] = ift;
        if (ift) {
            vrt->iftMask |= (1u << idx);
            [_cb rdna4MarkIndirectArgbufOrRT];
        } else {
            vrt->iftMask &= ~(1u << idx);
        }
        [self rdna4OwnResource:ift kind:RDNA4_RESOURCE_BUFFER fragment:NO index:idx];
    }
}

- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)ifts withBufferRange:(NSRange)range {
    if ([_cb rdna4Error]) return;
    RDNA4RTStageSlots *vrt = [self rdna4EnsureVRt];
    if (!vrt) return;
    (void)rdna4_rt_encoder_bind_ifts(_cb, _dev, "vertex", vrt, ifts, range,
                                     ^(RDNA4Buffer *buf, NSUInteger idx) {
                                         [self setVertexBuffer:(id<MTLBuffer>)buf offset:0 atIndex:idx];
                                         id tbl = ifts[idx - range.location];
                                         if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
                                             vrt->ift[idx] = tbl;
                                             if (tbl) {
                                                 vrt->iftMask |= (1u << idx);
                                                 [self->_cb rdna4MarkIndirectArgbufOrRT];
                                             } else {
                                                 vrt->iftMask &= ~(1u << idx);
                                             }
                                             [self rdna4OwnResource:tbl kind:RDNA4_RESOURCE_BUFFER fragment:NO index:idx];
                                         }
                                     });
}

- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)idx {
    if ([_cb rdna4Error]) return;
    RDNA4RTStageSlots *vrt = [self rdna4EnsureVRt];
    if (!vrt) return;
    if (!rdna4_rt_encoder_bind_accel(_cb, _dev, "vertex", vrt, as, idx)) return;
    if (_pb) rdna4_stage_set_buf(&_pb->vslots, (uint32_t)idx, nil, 0ull);
    if (_sc) gm_render_stage_set_buf(&_sc->sv, (uint32_t)idx, nil, 0ull);
    if (as) {
        [_cb rdna4MarkIndirectArgbufOrRT];
        [_cb rdna4UseResource:as usage:MTLResourceUsageRead];
    }
    [self rdna4OwnResource:nil kind:RDNA4_RESOURCE_BUFFER fragment:NO index:idx];
    [self rdna4OwnResource:as kind:RDNA4_RESOURCE_ACCEL fragment:NO index:idx];
}

/* ---- Fragment stage bindings ---- */
- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (!_pb) return;
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b && !b->_isRingChunk) {
        [_cb rdna4Retain:b];
        [b rdna4NotePreEncodeWrite:(b->_hasManaged ? YES : NO) optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    if (_fRt && idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
        _fRt->as[idx] = nil;
        _fRt->ift[idx] = nil;
        _fRt->iftMask &= ~(1u << idx);
    }
    rdna4_stage_set_buf(&_pb->fslots, (uint32_t)idx, b, (uint64_t)off);
    if (_sc) gm_render_stage_set_buf(&_sc->sf, (uint32_t)idx, b, (uint64_t)off);
    _resSnapDirty = YES;
}

- (void)setFragmentBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_pb && idx < GM_STAGE_MAX_BUFS) _pb->fslots.bufs[idx].offset = (uint64_t)off;
    if (_sc && idx < 31u) _sc->sf.buf[idx].off = (uint64_t)off;
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setFragmentBuffer:(id<MTLBuffer>)b offset:off atIndex:idx];
    } else if (len > 0u && bytes != NULL) {
        [_cb rdna4Fail:rdna4_err(MTLCommandBufferErrorInternal,
                                 @"Out of memory allocating inline fragment bytes")];
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (!_pb || idx >= GM_STAGE_MAX_TEXS) return;
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    const uint64_t aliasBit = UINT64_C(1) << (idx % 64u);
    if (t && gm_tex_aliases_pass_att(self, t)) _fAttAliasMask[idx / 64u] |= aliasBit;
    else _fAttAliasMask[idx / 64u] &= ~aliasBit;
    _passAttAliased = ((_vAttAliasMask[0] | _vAttAliasMask[1] | _fAttAliasMask[0] | _fAttAliasMask[1]) != 0ull) ? YES : NO;
    if (t) {
        [_cb rdna4Retain:t];
        [_cb rdna4TouchLinearTexture:t];
        [self rdna4TransitionBoundTexture:t];
    }
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    _pb->fslots.tex_res_ids[idx] = rid;
    gm_stage_cache_tex_meta(&_pb->fslots, (uint32_t)idx, rid ? t : nil);
    if (idx < 64u) {
        if (rid) _pb->fslots.tex_mask_lo |= (1ull << idx);
        else _pb->fslots.tex_mask_lo &= ~(1ull << idx);
    } else {
        if (rid) _pb->fslots.tex_mask_hi |= (1ull << (idx - 64u));
        else _pb->fslots.tex_mask_hi &= ~(1ull << (idx - 64u));
    }
    if (_sc) gm_render_stage_set_tex(&_sc->sf, (uint32_t)idx, t);
    _resSnapDirty = YES;
}

- (void)setFragmentTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (!_pb || idx >= GM_STAGE_MAX_SAMPS) return;
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? [s rdna4ResourceId] : 0ull;
    _pb->fslots.samp_res_ids[idx] = rid;
    if (rid) _pb->fslots.samp_mask |= (1u << idx);
    else _pb->fslots.samp_mask &= ~(1u << idx);
    if (_sc) gm_render_stage_set_smp(&_sc->sf, (uint32_t)idx, s);
    _resSnapDirty = YES;
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)samp lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)idx {
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) s = [s rdna4BindingWithLODMinClamp:lodMin lodMaxClamp:lodMax error:NULL] ?: s;
    [self setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:idx];
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)samp lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax lodBias:(float)lodBias atIndex:(NSUInteger)idx {
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) s = [s rdna4BindingWithLODMinClamp:lodMin lodMaxClamp:lodMax lodBias:lodBias error:NULL] ?: s;
    [self setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:idx];
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samps lodMinClamps:(const float *)lodMins
                    lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        float mn = lodMins ? lodMins[i] : 0.0f;
        float mx = lodMaxs ? lodMaxs[i] : 1000.0f;
        [self setFragmentSamplerState:samps ? samps[i] : nil lodMinClamp:mn lodMaxClamp:mx atIndex:range.location + i];
    }
}

- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)vft atBufferIndex:(NSUInteger)idx {
    if (idx >= 31u) return;
    if (vft) {
        [_cb rdna4Retain:vft];
        [_cb rdna4MarkIndirectArgbufOrRT];
        if ([vft respondsToSelector:@selector(rdna4BackingBuffer)]) {
            id buf = ((id (*)(id, SEL))objc_msgSend)(vft, @selector(rdna4BackingBuffer));
            [self setFragmentBuffer:buf offset:0 atIndex:idx];
            return;
        }
    }
    [self setFragmentBuffer:nil offset:0 atIndex:idx];
}

- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)vfts withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentVisibleFunctionTable:vfts ? vfts[i] : nil atBufferIndex:range.location + i];
    }
}

- (void)setFragmentIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)ift atBufferIndex:(NSUInteger)idx {
    if ([_cb rdna4Error]) return;
    RDNA4RTStageSlots *frt = [self rdna4EnsureFRt];
    if (!frt) return;
    RDNA4Buffer *backing = nil;
    if (!rdna4_rt_encoder_bind_ift(_cb, _dev, "fragment", frt, ift, idx, &backing)) return;
    [self setFragmentBuffer:(id<MTLBuffer>)backing offset:0 atIndex:idx];
    if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
        frt->ift[idx] = ift;
        if (ift) {
            frt->iftMask |= (1u << idx);
            [_cb rdna4MarkIndirectArgbufOrRT];
        } else {
            frt->iftMask &= ~(1u << idx);
        }
        [self rdna4OwnResource:ift kind:RDNA4_RESOURCE_BUFFER fragment:YES index:idx];
    }
}

- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)ifts withBufferRange:(NSRange)range {
    if ([_cb rdna4Error]) return;
    RDNA4RTStageSlots *frt = [self rdna4EnsureFRt];
    if (!frt) return;
    (void)rdna4_rt_encoder_bind_ifts(_cb, _dev, "fragment", frt, ifts, range,
                                     ^(RDNA4Buffer *buf, NSUInteger idx) {
                                         [self setFragmentBuffer:(id<MTLBuffer>)buf offset:0 atIndex:idx];
                                         id tbl = ifts[idx - range.location];
                                         if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
                                             frt->ift[idx] = tbl;
                                             if (tbl) {
                                                 frt->iftMask |= (1u << idx);
                                                 [self->_cb rdna4MarkIndirectArgbufOrRT];
                                             } else {
                                                 frt->iftMask &= ~(1u << idx);
                                             }
                                             [self rdna4OwnResource:tbl kind:RDNA4_RESOURCE_BUFFER fragment:YES index:idx];
                                         }
                                     });
}

- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)idx {
    if ([_cb rdna4Error]) return;
    RDNA4RTStageSlots *frt = [self rdna4EnsureFRt];
    if (!frt) return;
    if (!rdna4_rt_encoder_bind_accel(_cb, _dev, "fragment", frt, as, idx)) return;
    if (_pb) rdna4_stage_set_buf(&_pb->fslots, (uint32_t)idx, nil, 0ull);
    if (_sc) gm_render_stage_set_buf(&_sc->sf, (uint32_t)idx, nil, 0ull);
    if (as) {
        [_cb rdna4MarkIndirectArgbufOrRT];
        [_cb rdna4UseResource:as usage:MTLResourceUsageRead];
    }
    [self rdna4OwnResource:nil kind:RDNA4_RESOURCE_BUFFER fragment:YES index:idx];
    [self rdna4OwnResource:as kind:RDNA4_RESOURCE_ACCEL fragment:YES index:idx];
}

/* Derive writable storage-buffer slot mask from the stage's ABI v4 binding plan so
 * read-only NoCopy vertex/uniform inputs work while read-only storage writes fail closed. */
static uint32_t gm_render_stage_write_mask(const RDNA4ResourceBindings *bind, uint32_t stageKind) {
    uint32_t mask = 0u;
    if (!bind) return 0u;
    const rdna4x_v4_bind_plan_t *pl = &bind->_plan;
    for (uint32_t i = 0u; i < pl->nset0; ++i) {
        if (pl->set0[i].slot_stage == stageKind &&
            pl->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
            pl->set0[i].slot_index < GM_STAGE_MAX_BUFS) {
            mask |= (1u << pl->set0[i].slot_index);
        }
    }
    return mask;
}

- (BOOL)rdna4FlushWS2DPM4 GM_OBJC_DIRECT {
    if (!_ws2dCandidate || _ws2dLayerCount == 0u || _ws2dSubmitted || !_cb) return NO;
    _ws2dPass.layer_count = _ws2dLayerCount;
    /* Build the WS2D PM4 IB and enqueue it into the CB's ordered segment list so
     * execution happens strictly at [cb commit] in Metal encoder order (never during encoding). */
    uint32_t *ib = (uint32_t *)malloc(8192u * sizeof(uint32_t));
    if (!ib) {
        _ws2dLayerCount = 0u;
        _ws2dCandidate = NO;
        return NO;
    }
    gm_pm4_ws2d_build_result_t res;
    memset(&res, 0, sizeof(res));
    gm_pm4_status_t st = gm_pm4_ws2d_build_pass(&_ws2dPass, ib, 8192u,
                                                false, 0ull, 0ull, false,
                                                NULL, &res);
    _ws2dLayerCount = 0u;
    BOOL queued = NO;
    if (st == GM_PM4_OK && res.len_dw > 0u) {
        queued = [_cb rdna4QueuePM4IB:ib length:res.len_dw
                                 hwIp:res.hw_ip_type ctxId:RDNA4R.pm4CtxId
                                isKgq:res.needs_radv_full_state_reemit ? YES : NO];
    }
    free(ib);
    if (queued) {
        _ws2dSubmitted = YES;
        return YES;
    }
    _ws2dCandidate = NO;
    return NO;
}

- (BOOL)rdna4FlushGfx3dPM4 GM_OBJC_DIRECT {
    BOOL queued = NO;
    if (_gfx3dEnc && _gfx3dPassBegun && _gfx3dEnc->draws_emitted > 0u && !_gfx3dSubmitted && _cb) {
        gm_pm4_gfx3d_build_result_t res;
        memset(&res, 0, sizeof(res));
        if (gm_pm4_gfx3d_end_pass(_gfx3dEnc, false, 0ull, 0ull, false, &res) == GM_PM4_OK &&
            res.len_dw > 0u) {
            queued = [_cb rdna4QueuePM4IB:_gfx3dEnc->buf length:res.len_dw
                                     hwIp:res.hw_ip_type ctxId:RDNA4R.pm4CtxId
                                    isKgq:YES];
            if (queued) _gfx3dSubmitted = YES;
        }
    }
    if (_gfx3dEnc) {
        gm_pm4_gfx3d_encoder_destroy(_gfx3dEnc);
        free(_gfx3dEnc);
        _gfx3dEnc = NULL;
    }
    _gfx3dPassBegun = NO;
    _gfx3dCandidate = NO;
    _gfx3dPsoValid = NO;
    return queued;
}

- (void)rdna4HandoffGfx3dToRadv GM_OBJC_DIRECT {
    if (_gfx3dEnc && _gfx3dPassBegun && _gfx3dEnc->draws_emitted > 0u) {
        (void)[self rdna4FlushGfx3dPM4];
        if ([_cb rdna4EnsureRecording]) {
            _vkCmd = [_cb vk];
            _boundShaderObj = NO;
            _boundVsSo = VK_NULL_HANDLE;
            _boundFsSo = VK_NULL_HANDLE;
            gm_draw_cache_reset(&_dc);
            rdna4dc_enc_reset_bound(&_encCache.dc);
            gm_resync_eds3_after_reset(_eds3, _pso, _colorCount, _fillLine, _depthClamp);
            _dynDirty = GARNET_DYN_ALL;
            _dsStateEmitted = NO;
        }
    } else if (_gfx3dEnc) {
        gm_pm4_gfx3d_encoder_destroy(_gfx3dEnc);
        free(_gfx3dEnc);
        _gfx3dEnc = NULL;
        _gfx3dPassBegun = NO;
    }
    _gfx3dCandidate = NO;
    _gfx3dPsoValid = NO;
}

- (BOOL)rdna4PrepareGfx3dDrawWithTopology:(MTLPrimitiveType)type GM_OBJC_DIRECT {
    if (!_gfx3dCandidate || !_gfx3dPsoValid || _passStartedOnce || _passAttAliased ||
        _visBuf || _nvp > 1u || _nsr > 1u || _viewportTransformDisabled ||
        _primRestartOverride || _provokingVertexActive || _ampCount > 1u ||
        _dsState != nil || _bias[0] != 0.0f || _bias[2] != 0.0f || !_cb || !_pb) {
        return NO;
    }
    const gm_pm4_gfx3d_topology_t gtopo = gm_mtl_prim_to_gfx3d(type);
    if (gtopo == GM_PM4_GFX3D_TOPO_PATCH_LIST) return NO;

    /* Fail closed if the exported PSO requires descriptor/vertex/push SGPRs that
     * cannot be populated directly from Metal slot state without RADV descriptor sets. */
    const radv_darwin_gfx3d_stage_sgprs_v1 *vsL = &_gfx3dPso.vs_sgprs;
    const radv_darwin_gfx3d_stage_sgprs_v1 *psL = &_gfx3dPso.ps_sgprs;
    if (vsL->descriptor_sets_enabled != 0u || psL->descriptor_sets_enabled != 0u ||
        vsL->indirect_descriptors.sgpr_idx >= 0 || psL->indirect_descriptors.sgpr_idx >= 0 ||
        vsL->push_constants.sgpr_idx >= 0 || psL->push_constants.sgpr_idx >= 0 ||
        vsL->inline_push_constants.sgpr_idx >= 0 || psL->inline_push_constants.sgpr_idx >= 0 ||
        vsL->dynamic_descriptors.sgpr_idx >= 0 || psL->dynamic_descriptors.sgpr_idx >= 0 ||
        vsL->dynamic_descriptors_offset_addr.sgpr_idx >= 0 ||
        psL->dynamic_descriptors_offset_addr.sgpr_idx >= 0 ||
        vsL->vs_vertex_buffers.sgpr_idx >= 0 ||
        vsL->ngg_state.sgpr_idx >= 0 || psL->ps_state.sgpr_idx >= 0) {
        return NO;
    }

    if (!_gfx3dEnc) {
        _gfx3dEnc = (gm_pm4_gfx3d_encoder_t *)calloc(1u, sizeof(gm_pm4_gfx3d_encoder_t));
        if (!_gfx3dEnc) return NO;
        if (gm_pm4_gfx3d_encoder_init_growable(_gfx3dEnc, RDNA4R.hotpathRouter.gc_version,
                                               1024u, GM_GFX12_MAX_IB_DWORDS) != GM_PM4_OK) {
            free(_gfx3dEnc);
            _gfx3dEnc = NULL;
            return NO;
        }
    }
    if (!_gfx3dPassBegun) {
        if (gm_pm4_gfx3d_begin_pass(_gfx3dEnc, &_gfx3dPass, NULL) != GM_PM4_OK) {
            return NO;
        }
        _gfx3dPassBegun = YES;
    }

    if (gm_pm4_gfx3d_set_pso(_gfx3dEnc, &_gfx3dPso, NULL) != GM_PM4_OK) return NO;
    gm_pm4_gfx3d_viewport_t gvp = gm_pm4_gfx3d_viewport_from_metal(
        _vp.originX, _vp.originY, _vp.width, _vp.height, _vp.znear, _vp.zfar,
        _depthClamp ? true : false);
    if (gm_pm4_gfx3d_set_viewport(_gfx3dEnc, &gvp) != GM_PM4_OK) return NO;
    gm_pm4_gfx3d_scissor_t gsc = {
        (int32_t)_sr.x, (int32_t)_sr.y, (uint32_t)_sr.width, (uint32_t)_sr.height
    };
    if (gm_pm4_gfx3d_set_scissor(_gfx3dEnc, &gsc) != GM_PM4_OK) return NO;
    gm_pm4_gfx3d_cull_mode_t gcull = (_cull == VK_CULL_MODE_FRONT_BIT) ? GM_PM4_GFX3D_CULL_FRONT :
                                     (_cull == VK_CULL_MODE_BACK_BIT) ? GM_PM4_GFX3D_CULL_BACK :
                                     GM_PM4_GFX3D_CULL_NONE;
    gm_pm4_gfx3d_front_face_t gfront = (_front == VK_FRONT_FACE_CLOCKWISE)
                                           ? GM_PM4_GFX3D_FRONT_CW
                                           : GM_PM4_GFX3D_FRONT_CCW;
    if (gm_pm4_gfx3d_set_cull_and_front_face(_gfx3dEnc, gcull, gfront, _fillLine ? true : false) != GM_PM4_OK)
        return NO;
    if (gm_pm4_gfx3d_set_blend_constants(_gfx3dEnc, _blend) != GM_PM4_OK) return NO;
    if (_hasStencilAtt) {
        if (gm_pm4_gfx3d_set_stencil_ref_masks(_gfx3dEnc,
                                               (uint8_t)(_sref[0] & 0xFFu),
                                               (uint8_t)(_sref[1] & 0xFFu),
                                               0xFFu, 0xFFu, 0xFFu, 0xFFu) != GM_PM4_OK) {
            return NO;
        }
    }
    if (gm_pm4_gfx3d_set_primitive_topology(_gfx3dEnc, gtopo, NULL) != GM_PM4_OK) return NO;
    return YES;
}

/* ---- Draw preparation & execution ---- */
- (BOOL)rdna4PrepareDrawTopology:(VkPrimitiveTopology)topo baseVertex:(uint32_t)baseVtx baseInstance:(uint32_t)baseInst GM_OBJC_DIRECT {
    if (!_cb || !_pb || !gm_render_should_emit_commands(_ended ? true : false, _hostWriteDropped ? true : false, _vkCmd))
        return NO;
    if (_gfx3dCandidate || _gfx3dPassBegun) {
        [self rdna4HandoffGfx3dToRadv];
    }
    if (_ws2dLayerCount > 0u) {
        (void)[self rdna4FlushWS2DPM4];
        if ([_cb rdna4EnsureRecording]) {
            _vkCmd = [_cb vk];
            _boundShaderObj = NO;
            _boundVsSo = VK_NULL_HANDLE;
            _boundFsSo = VK_NULL_HANDLE;
            gm_draw_cache_reset(&_dc);
            rdna4dc_enc_reset_bound(&_encCache.dc);
            gm_resync_eds3_after_reset(_eds3, _pso, _colorCount, _fillLine, _depthClamp);
            _dynDirty = GARNET_DYN_ALL;
            _dsStateEmitted = NO;
        }
    }
    _ws2dCandidate = NO;
    if (_vkCmd == VK_NULL_HANDLE) return NO;
    if (_basePso) {
        const rdna4x_v5_runtime_facts_t *rf5 = [_basePso rdna4V5Facts];
        if (rf5 && rf5->mask != 0ull) {
            uint32_t passColorMask = 0u;
            MTLPixelFormat passColorFmts[8];
            for (uint32_t ci = 0u; ci < 8u; ++ci) {
                if (_colorAttTex[ci] && _colorAttTex[ci]->_pf != MTLPixelFormatInvalid) {
                    passColorMask |= (1u << ci);
                    passColorFmts[ci] = _colorAttTex[ci]->_pf;
                } else {
                    passColorFmts[ci] = MTLPixelFormatInvalid;
                }
            }
            const uint32_t provFlags = (_provokingVertexActive &&
                                        _provokingVertexMode == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT) ? 1u : 0u;
            uint32_t ampFlags = 0u;
            if (_ampCount > 1u && _ampHasMappings) {
                BOOL needAmpDraws = (_ampCount > (NSUInteger)RDNA4AMP_MAX_SUPPORTED_COUNT);
                if (!needAmpDraws) {
                    for (NSUInteger ai = 0u; ai < _ampCount && ai < RDNA4AMP_MAX_SUPPORTED_COUNT; ++ai) {
                        if (_ampMappings[ai].viewport_offset != 0u ||
                            _ampMappings[ai].layer_offset != ai) {
                            needAmpDraws = YES;
                            break;
                        }
                    }
                }
                if (needAmpDraws) {
                    ampFlags = 1u | ((_rtLayers > 1u) ? 2u : 0u) | 4u;
                }
            }
            NSData *vj = rdna4x_v5_build_render_variant_json(
                rf5, _basePso->_psoColorMask, _basePso->_psoColorFmts,
                passColorMask, passColorFmts,
                &_pb->vslots, &_pb->fslots,
                _sc ? &_sc->sv : NULL, _sc ? &_sc->sf : NULL,
                _dev, _depthClamp, provFlags, ampFlags, NO);
            RDNA4RenderPipelineState *wantPso = vj.length ? [_basePso rdna4V5VariantForJson:vj] : _basePso;
            if (wantPso && wantPso != _pso) {
                _pso = wantPso;
                [_cb rdna4Retain:_pso];
                gm_sync_ds_for_pso(&_dd, _dsState, _pso);
                if (gm_eds3_is_enabled(&RDNA4R.coreDev)) {
                    gm_sync_eds3_from_pso([self rdna4EnsureEds3], _pso, _colorCount);
                }
            }
        }
    }
    const BOOL psoFetch = (_pso && [_pso fetch]) ? YES : NO;
    const gm_dr_fetch_switch_t fetchPlan = gm_dr_plan_fetch_switch(
        _inPass ? true : false,
        _useDynamicRendering ? true : false,
        _fetch ? true : false,
        psoFetch ? true : false);
    if (fetchPlan.changed) {
        if (fetchPlan.end_active_pass) [self rdna4EndPass];
        _fetch = fetchPlan.next_fetch ? YES : NO;
        _useDynamicRendering = fetchPlan.next_use_dynamic_rendering ? YES : NO;
        gm_draw_cache_reset(&_dc);
        rdna4dc_enc_reset_bound(&_encCache.dc);
        if (_boundShaderObj && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
            (void)gm_so_cmd_unbind_graphics(&RDNA4R.coreDev, _vkCmd);
        }
        _boundShaderObj = NO;
        _boundVsSo = VK_NULL_HANDLE;
        _boundFsSo = VK_NULL_HANDLE;
        const VkImageLayout baseLay = gm_dr_fetch_color_layout_ex(
            _fetch ? true : false, RDNA4R.unifiedLayouts ? true : false, false,
            RDNA4R.coreDev.feats.attachment_feedback_loop_layout);
        for (uint32_t i = 0u; i < _colorCount && i < 8u; ++i) {
            uint32_t ci = _colorRefs[i].attachment;
            RDNA4Texture *ct = _colorAttTex[i];
            RDNA4Texture *ctRoot = rdna4_tex_root(ct);
            const VkImageLayout attLay = rdna4_use_layout(ct, baseLay);
            if (ci < _attCount) {
                _colorRefs[i].layout = attLay;
                _inputRefs[i].layout = attLay;
                _pb->att_descs[ci].initialLayout = attLay;
                _pb->att_descs[ci].finalLayout = attLay;
            }
            if (ct && ![ct rdna4IsDS] &&
                (!RDNA4R.unifiedLayouts ||
                 attLay == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT ||
                 (ctRoot && ctRoot->_layout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT))) {
                rdna4_tex_to(_vkCmd, ct, attLay);
            }
        }
        if (!_passStartedOnce) {
            [self rdna4RebuildInitialRenderPass];
        } else {
            _contRp = VK_NULL_HANDLE;
            _fb = VK_NULL_HANDLE;
        }
    }
    const BOOL hasVAlias = ((_vAttAliasMask[0] | _vAttAliasMask[1]) != 0ull) ? YES : NO;
    const BOOL hasFAlias = ((_fAttAliasMask[0] | _fAttAliasMask[1]) != 0ull) ? YES : NO;
    if (_inPass && (hasVAlias || (_useDynamicRendering && hasFAlias))) {
        /* Vertex-stage sampling cannot use a by-region fragment self-dependency, and
         * dynamic rendering cannot emit an intra-pass sampled feedback-loop barrier
         * without local-read dynamic state; split the pass to flush CB writes cleanly. */
        [self rdna4EndPass];
    }
    [self rdna4EnsurePass];
    if (!gm_dr_can_emit_draw(_inPass ? true : false)) {
        return NO;
    }
    VkCommandBuffer cmd = _vkCmd;

    /* Bind VK_EXT_shader_object + mandatory VUID-vkCmdDraw-None-086xx state + EDS3 ONLY inside
     * dynamic rendering (VUID-vkCmdDraw-None-08635 forbids VkShaderEXT in legacy VkRenderPass);
     * cleanly unbind VkShaderEXT and materialize a compatible fallback VkPipeline otherwise. */
    if (_pso) {
        if (_useDynamicRendering && gm_pso_can_use_shader_object(_pso, _provokingVertexActive) &&
            gm_so_is_enabled(&RDNA4R.coreDev)) {
            gm_eds3_state_t *eds3 = [self rdna4EnsureEds3];
            if (!_boundShaderObj || _boundVsSo != _pso->_vsShaderObj || _boundFsSo != _pso->_fsShaderObj) {
                if (!_boundShaderObj) {
                    /* Invalidate cached VkPipeline so switching back later re-binds cleanly. */
                    gm_draw_cache_reset(&_dc);
                    rdna4dc_enc_reset_bound(&_encCache.dc);
                    if (eds3) eds3->dirty_mask = GM_EDS3_DIRTY_ALL;
                }
                (void)gm_so_cmd_bind_graphics(&RDNA4R.coreDev, cmd,
                                              _pso->_vsShaderObj, _pso->_fsShaderObj,
                                              VK_NULL_HANDLE, VK_NULL_HANDLE);
                _boundShaderObj = YES;
                _boundVsSo = _pso->_vsShaderObj;
                _boundFsSo = _pso->_fsShaderObj;
                gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, [_pso vkLayout]);
                _dd.dirty |= GM_DD_ALL_DYN;
                _dynDirty = GARNET_DYN_ALL;
            }
            uint32_t nvp = _nvp ? (_nvp > 16u ? 16u : _nvp) : 1u;
            VkViewport vkvs[16];
            for (uint32_t i = 0u; i < nvp; ++i) {
                MTLViewport mv = (nvp <= 1u || !_extraVps) ? _vp : _extraVps[i];
                vkvs[i] = gm_mtl_to_vk_viewport(mv);
            }
            uint32_t nsc = _nsr ? (_nsr > 16u ? 16u : _nsr) : 1u;
            VkRect2D scs[16];
            for (uint32_t i = 0u; i < nsc; ++i) {
                MTLScissorRect ms = (nsc <= 1u || !_extraSrs) ? _sr : _extraSrs[i];
                scs[i] = gm_mtl_to_vk_scissor(ms);
            }
            const BOOL effLogicOp = (_pso->_logicOpEnabled && !_pso->_logicOpFloatSkip) ? YES : NO;
            const uint32_t effSampMask = _pso->_hasSampleMaskOverride ? _pso->_sampleMaskVal : 0xFFFFFFFFu;
            if (!gm_so_cmd_emit_mandatory_state_ex(
                    &RDNA4R.coreDev, cmd,
                    nvp, vkvs, nsc, scs,
                    _pso->_rasterizerDisabled ? true : false,
                    _pso->_pc.depthBias ? true : false,
                    (VkSampleCountFlagBits)(_pso->_pc.samples ? _pso->_pc.samples : 1u),
                    effSampMask,
                    _pso->_alphaToOne ? true : false,
                    effLogicOp ? true : false,
                    &_pso->_soVertexInput,
                    _vbufStrides,
                    31u)) {
                return NO;
            }
            if (effLogicOp && RDNA4R.cmdSetLogicOp) {
                RDNA4R.cmdSetLogicOp(cmd, gm_metal_logic_op_to_vk(_pso->_logicOp));
            }
            if (eds3) (void)gm_eds3_flush(&RDNA4R.coreDev, cmd, eds3);
            if (_lineWidth != 1.0f && RDNA4R.coreDev.cmd_set_line_width) {
                RDNA4R.coreDev.cmd_set_line_width(cmd, _lineWidth);
            }
        } else {
            if (_boundShaderObj) {
                (void)gm_so_cmd_unbind_graphics(&RDNA4R.coreDev, cmd);
                _boundShaderObj = NO;
                _boundVsSo = VK_NULL_HANDLE;
                _boundFsSo = VK_NULL_HANDLE;
                gm_draw_cache_reset(&_dc);
                rdna4dc_enc_reset_bound(&_encCache.dc);
                gm_draw_dirty_on_subcb_rollover(&_dd);
                _dynDirty = GARNET_DYN_ALL;
            }
            VkPipeline vkp = [_pso rdna4VkPipelineForDynamicRendering:_useDynamicRendering
                                                    sampleLocations:_hasSamplePos];
            if (RDNA4R.ok && ![_pso rdna4IsMeshPipeline] && vkp == VK_NULL_HANDLE) {
                return NO;
            }
            if (vkp != VK_NULL_HANDLE && gm_draw_cache_bind_pipeline(&_dc, vkp) &&
                RDNA4R.ok && RDNA4R.coreDev.vk.cmd_bind_pipeline) {
                RDNA4R.coreDev.vk.cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkp);
                gm_draw_dirty_on_pipeline_switch(&_dd, vkp, [_pso vkLayout]);
                _dynDirty = GARNET_DYN_ALL;
            }
        }
    }

    gm_draw_dirty_set_topology(&_dd, topo);
    if (_boundShaderObj) {
        /* Viewport & scissor already emitted via *WithCount in gm_so_cmd_emit_mandatory_state. */
        _dd.dirty &= ~(GM_DD_VIEWPORT | GM_DD_SCISSOR);
    } else if (_pso && [_pso rdna4UsesViewportWithCount]) {
        if ((_dd.dirty & GM_DD_VIEWPORT) && RDNA4R.coreDev.vk.cmd_set_viewport_with_count && _dd.viewport_count > 0u) {
            RDNA4R.coreDev.vk.cmd_set_viewport_with_count(cmd, _dd.viewport_count, _dd.viewports);
            _dd.dirty &= ~GM_DD_VIEWPORT;
            _dd.vk_dyn_emitted++;
        }
        if ((_dd.dirty & GM_DD_SCISSOR) && RDNA4R.coreDev.vk.cmd_set_scissor_with_count && _dd.scissor_count > 0u) {
            RDNA4R.coreDev.vk.cmd_set_scissor_with_count(cmd, _dd.scissor_count, _dd.scissors);
            _dd.dirty &= ~GM_DD_SCISSOR;
            _dd.vk_dyn_emitted++;
        }
    }
    if (_dd.dirty & GM_DD_ALL_DYN) {
        gm_draw_dyn_procs_t ext = gm_render_dyn_procs();
        (void)gm_draw_dirty_flush(&_dd, &RDNA4R.coreDev.vk, &ext, cmd);
        _dsStateEmitted = _dd.ds_emitted ? YES : NO;
        _dynDirty = 0u;
    }
    /* VUID-vkCmdDraw-None-08667: only enable sampleLocationsEnable when the exact same
     * sample-count and extension/proc checks allow vkCmdSetSampleLocationsEXT to emit. */
    const uint32_t slSamples = (_pso && _pso->_pc.samples) ? _pso->_pc.samples : (_encSamples ?: 1u);
    const BOOL canEmitSampleLoc = (_hasSamplePos && RDNA4R.sampleLocationsExt &&
                                   rdna4_vkCmdSetSampleLocationsEXT &&
                                   (RDNA4R.sampleLocationCounts & slSamples)) ? YES : NO;
    if (_boundShaderObj && canEmitSampleLoc && RDNA4R.coreDev.feats.sample_locations &&
        RDNA4R.coreDev.cmd_set_sample_locations_enable) {
        RDNA4R.coreDev.cmd_set_sample_locations_enable(cmd, VK_TRUE);
    }
    if (canEmitSampleLoc && !_sampleLocEmitted) {
        VkSampleLocationEXT vkSL[8];
        uint32_t cnt = (slSamples <= 8u) ? slSamples : 8u;
        for (uint32_t s = 0u; s < cnt; ++s) {
            vkSL[s] = (s < _samplePosCount)
                ? (VkSampleLocationEXT){ _samplePos[s].x, _samplePos[s].y }
                : (VkSampleLocationEXT){ 0.5f, 0.5f };
        }
        VkSampleLocationsInfoEXT slInfo = {
            .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
            .sampleLocationsPerPixel = (VkSampleCountFlagBits)slSamples,
            .sampleLocationGridSize = { 1u, 1u },
            .sampleLocationsCount = cnt,
            .pSampleLocations = vkSL,
        };
        rdna4_vkCmdSetSampleLocationsEXT(cmd, &slInfo);
        _sampleLocEmitted = YES;
    }

    uint32_t vWriteMask = _pso ? gm_render_stage_write_mask(_pso->_vbind, RDNA4X_V4_STAGE_VERTEX) : 0u;
    uint32_t fWriteMask = _pso ? gm_render_stage_write_mask(_pso->_fbind, RDNA4X_V4_STAGE_FRAGMENT) : 0u;
    BOOL roV = gm_stage_has_readonly_write(&_pb->vslots, vWriteMask) ? YES : NO;
    BOOL roF = gm_stage_has_readonly_write(&_pb->fslots, fWriteMask) ? YES : NO;
    if (roV || roF) {
        [_cb rdna4Fail:rdna4_err(61, @"read-only NoCopy render stage write rejected")];
        return NO;
    }
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    gm_stage_sync_backing_gen(&_pb->vslots, &_dc, GM_DIRTY_VSTAGE);
    gm_stage_sync_backing_gen(&_pb->fslots, &_dc, GM_DIRTY_FSTAGE);

    if (_pso && [_pso vkLayout] != VK_NULL_HANDLE) {
        const rdna4x_v4_bind_plan_t *plan = [_pso rdna4V4Plan];
        if (plan) {
            /* Mark only textures actually bound to storage-image/texel write descriptors as GPU-written,
             * avoiding false writebacks on sampled-only ShaderWrite-capable IOSurfaces (e.g. OpenGL NV12). */
            for (uint32_t i = 0u; i < plan->nset0; ++i) {
                const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
                const VkDescriptorType ty = (VkDescriptorType)b->vk_type;
                if (ty != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE &&
                    ty != VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) continue;
                const gm_stage_slots_t *slots =
                    (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? &_pb->vslots :
                    (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? &_pb->fslots : NULL;
                if (!slots || b->slot_index >= GM_STAGE_MAX_TEXS) continue;
                const uint64_t rid = slots->tex_res_ids[b->slot_index];
                if (!rid) continue;
                RDNA4Texture *wt = rdna4_v4_lookup_texture(rid, _dev);
                if (!wt || !rdna4_texture_shader_writable(wt)) continue;
                [_cb rdna4IOWritten:wt];
                RDNA4Texture *wroot = wt;
                while (wroot && wroot->_parentTex) wroot = wroot->_parentTex;
                [_passWrittenTexs addObject:(wroot ? wroot : wt)];
                _hasStorageWrite = YES;
            }
            /* Bind Vulkan vertex buffers when ABI v4 SPIR-V consumes vertex input attributes. */
            if (plan->nvtx_bindings > 0u &&
                (RDNA4R.coreDev.vk.cmd_bind_vertex_buffers || g_vkCmdBindVertexBuffers2)) {
                const BOOL useDynStride = (!_boundShaderObj && [_pso rdna4HasDynamicVertexStride] &&
                                           g_vkCmdBindVertexBuffers2 != NULL);
                RDNA4Buffer *dummyB = rdna4_dummy_buffer(_dev);
                VkBuffer dummyVk = dummyB ? [dummyB vkBuffer] : VK_NULL_HANDLE;
                for (uint32_t i = 0u; i < plan->nvtx_bindings && i < RDNA4X_V4_MAX_VTX_BINDINGS; ++i) {
                    const uint32_t mSlot = plan->vtx_bindings[i].buffer_index;
                    VkBuffer vkb = dummyVk;
                    VkDeviceSize off = 0u;
                    uintptr_t bid = 0u;
                    uint32_t bgen = 0u;
                    if (mSlot < GM_STAGE_MAX_BUFS && ((_pb->vslots.buf_mask >> mSlot) & 1u) &&
                        _pb->vslots.bufs[mSlot].vk_buf != VK_NULL_HANDLE) {
                        vkb = _pb->vslots.bufs[mSlot].vk_buf;
                        off = (VkDeviceSize)(_pb->vslots.bufs[mSlot].vk_offset + _pb->vslots.bufs[mSlot].offset);
                        bid = _pb->vslots.bufs[mSlot].buf_id;
                        bgen = _pb->vslots.bufs[mSlot].backing_gen;
                    }
                    if (vkb != VK_NULL_HANDLE) {
                        if (useDynStride) {
                            const BOOL dynBinding = (plan->vtx_bindings[i].dynamic_stride != 0u ||
                                                     plan->vtx_bindings[i].stride == RDNA4X_V4_STRIDE_DYNAMIC);
                            VkDeviceSize stride = (dynBinding && mSlot < 31u)
                                ? (VkDeviceSize)_vbufStrides[mSlot]
                                : (VkDeviceSize)(mSlot < 31u && _vbufStrides[mSlot]
                                                 ? _vbufStrides[mSlot]
                                                 : plan->vtx_bindings[i].stride);
                            g_vkCmdBindVertexBuffers2(cmd, plan->vtx_bindings[i].binding, 1u, &vkb, &off, NULL, &stride);
                        } else if (RDNA4R.coreDev.vk.cmd_bind_vertex_buffers &&
                                   gm_draw_cache_bind_vb(&_dc, plan->vtx_bindings[i].binding, bid, (uint64_t)off, bgen)) {
                            RDNA4R.coreDev.vk.cmd_bind_vertex_buffers(cmd, plan->vtx_bindings[i].binding, 1u, &vkb, &off);
                        }
                    }
                }
            }

            RDNA4Buffer *zb = rdna4_dummy_buffer(_dev);
            uint64_t zeroAddr = zb ? [zb rdna4InternalGpuAddress] : 0ull;
            uint64_t logAddr = gm_render_log_buffer_addr(_cb);
            rdna4x_v4_stage_inputs_t vin, fin;
            gm_pack_v4_stage_inputs(&_pb->vslots, zeroAddr, 0ull, 0ull, &vin);
            gm_pack_v4_stage_inputs(&_pb->fslots, zeroAddr, 0ull, 0ull, &fin);
            vin.log_buffer_addr = logAddr;
            fin.log_buffer_addr = logAddr;

            const uint32_t *cIdx = [_pso rdna4V4ConstexprIndices];
            if (cIdx) {
                memcpy(vin.constexpr_samp_idx, cIdx, sizeof(vin.constexpr_samp_idx));
                memcpy(fin.constexpr_samp_idx, cIdx, sizeof(fin.constexpr_samp_idx));
            }
            memcpy(vin.vbuf_stride, _vbufStrides, sizeof(vin.vbuf_stride));
            vin.viewport_count = _nvp ?: 1u;
            vin.rt_array_len = _rtLayers ?: 1u;
            vin.base_vertex = baseVtx;
            vin.base_instance = baseInst;
            vin.depth_clamp[0] = (float)_vp.znear;
            vin.depth_clamp[1] = (float)_vp.zfar;
            fin.viewport_count = _nvp ?: 1u;
            fin.rt_array_len = _rtLayers ?: 1u;
            fin.depth_clamp[0] = (float)_vp.znear;
            fin.depth_clamp[1] = (float)_vp.zfar;
            memcpy(fin.blend_color, _blend, sizeof(fin.blend_color));
            if (_fetch) {
                for (uint32_t ci = 0u; ci < _colorCount && ci < 8u; ++ci) {
                    RDNA4Texture *ct = _colorAttTex[ci];
                    if (ct) {
                        fin.fetched_color[ci] = rdna4_v4_texture_att_view_slot_ex(
                            ct, _colorAttViews[ci], _colorAttLevel[ci], _colorAttSlice[ci], _rtLayers);
                    }
                }
            }

            if (![_pso rdna4IsRenderFallback] &&
                !gm_v4_bind_render_set0_dirty_ex(_cb, _dev, cmd, [_pso vkLayout], [_pso dsl:0u], [_pso pushDesc],
                                                 plan, &_pb->vslots, &_pb->fslots, &vin, &fin,
                                                 _vRt ? _vRt->as : NULL, _fRt ? _fRt->as : NULL,
                                                 _colorAttViews, &_dd, &_dc)) {
                return NO;
            }
            if (!_useDynamicRendering &&
                (hasFAlias ||
                 (_fetch && (!RDNA4R.orderedColorAccess || [_pso fetchUsesFeedbackLoop])))) {
                [self textureBarrier];
            }
        }
    }
    if (_occPool != VK_NULL_HANDLE && _occ) {
        uint32_t beginIdx = UINT32_MAX;
        if (gm_occ_on_draw(_occ, &beginIdx) && beginIdx != UINT32_MAX && RDNA4R.coreDev.vk.cmd_begin_query) {
            VkQueryControlFlags qf = (_occ->mode == GM_VIS_MODE_COUNTING) ? VK_QUERY_CONTROL_PRECISE_BIT : 0u;
            RDNA4R.coreDev.vk.cmd_begin_query(cmd, _occPool, beginIdx, qf);
        }
    }
    return YES;
}

- (BOOL)rdna4PrepareDrawTopology:(VkPrimitiveTopology)topo GM_OBJC_DIRECT {
    return [self rdna4PrepareDrawTopology:topo baseVertex:0u baseInstance:0u];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst {
    if (_ended || _hostWriteDropped) return;
    /* Try WindowServer native 2D PM4 batching when explicitly opted in (GARNET_NATIVE_PM4_WS=1)
     * and shaders + destination GPU VA are resident; any unsupported feature falls back to RADV. */
    if (_ws2dCandidate && _ws2dLayers && _pb && !_passStartedOnce && instCount == 1u &&
        (count == 4u || count == 6u) && _ws2dLayerCount < GM_PM4_WS2D_MAX_LAYERS &&
        _ws2dPass.dst_gpu_va != 0ull &&
        ((_ws2dPass.mode == GM_PM4_WS2D_MODE_COMPUTE_2D && _ws2dPass.compute_shader != NULL) ||
         (_ws2dPass.mode == GM_PM4_WS2D_MODE_GFX_KGQ && _ws2dPass.vs_shader != NULL && _ws2dPass.ps_shader != NULL))) {
        gm_pm4_ws2d_layer_t layer;
        memset(&layer, 0, sizeof(layer));
        layer.op = (_pb->fslots.tex_mask_lo & 1ull) ? GM_PM4_WS2D_OP_LAYER_BLIT : GM_PM4_WS2D_OP_SOLID_FILL;
        layer.blend = (_pso && _pso->_na > 0u) ? gm_blend_to_ws2d(&_pso->_cba[0]) : GM_PM4_WS2D_BLEND_OPAQUE;
        layer.filter = GM_PM4_WS2D_FILTER_NONE;
        layer.clip_rect = (gm_pm4_ws2d_rect_t){
            (uint32_t)_sr.x, (uint32_t)_sr.y,
            (uint32_t)(_sr.x + _sr.width), (uint32_t)(_sr.y + _sr.height)
        };
        layer.transform = gm_pm4_ws2d_identity_matrix();
        layer.opacity = 1.0f;
        if (layer.op == GM_PM4_WS2D_OP_LAYER_BLIT) {
            RDNA4Texture *srcTex = rdna4_v4_lookup_texture(_pb->fslots.tex_res_ids[0], _dev);
            if (srcTex) {
                layer.src_mtl_format = (uint32_t)srcTex->_pf;
                layer.src_width = (uint32_t)srcTex->_w;
                layer.src_height = (uint32_t)srcTex->_h;
                layer.src_pitch_bytes = (uint32_t)(srcTex->_iosBpr ? srcTex->_iosBpr : (srcTex->_w * 4u));
            }
        }
        _ws2dLayers[_ws2dLayerCount] = layer;
        _ws2dPass.layer_count = _ws2dLayerCount + 1u;
        gm_hotpath_route_t route = gm_hotpath_select_render_route(
            &RDNA4R.hotpathRouter, true, &_ws2dPass, NULL);
        if (route == GM_ROUTE_PM4_WS2D_COMPUTE || route == GM_ROUTE_PM4_WS2D_KGQ) {
            _ws2dLayerCount++;
            return;
        }
        _ws2dPass.layer_count = _ws2dLayerCount;
    }

    if (_gfx3dCandidate && [self rdna4PrepareGfx3dDrawWithTopology:type]) {
        if (gm_pm4_gfx3d_draw(_gfx3dEnc, (uint32_t)count, (uint32_t)instCount,
                              (uint32_t)start, (uint32_t)baseInst, NULL) == GM_PM4_OK) {
            return;
        }
    }

    if (![self rdna4PrepareDrawTopology:rdna4_topo(type) baseVertex:(uint32_t)start baseInstance:(uint32_t)baseInst])
        return;
    if (RDNA4R.coreDev.vk.cmd_draw) {
        RDNA4R.coreDev.vk.cmd_draw(_vkCmd, (uint32_t)count, (uint32_t)instCount, (uint32_t)start, (uint32_t)baseInst);
    }
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW;
}

- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (ib && _gfx3dCandidate && [self rdna4PrepareGfx3dDrawWithTopology:type]) {
        const uint64_t baseVa = [ib rdna4InternalGpuAddress];
        if (baseVa != 0ull && indirectBufferOffset <= ib->_len && (ib->_len - indirectBufferOffset) >= 16u &&
            gm_pm4_gfx3d_draw_indirect(_gfx3dEnc, baseVa + (uint64_t)indirectBufferOffset,
                                       1u, 16u, 0ull, NULL) == GM_PM4_OK) {
            [_cb rdna4Retain:ib];
            [_cb rdna4TouchManaged:ib];
            return;
        }
    }
    if (!ib || ![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4TouchManaged:ib];
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDIRECT;
    if (RDNA4R.coreDev.vk.cmd_draw_indirect) {
        RDNA4R.coreDev.vk.cmd_draw_indirect(_vkCmd, [ib vkBuffer], [ib rdna4VkOffset] + (VkDeviceSize)indirectBufferOffset, 1u, 16u);
    }
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:type indexCount:indexCount indexType:indexType indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset instanceCount:1 baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:type indexCount:indexCount indexType:indexType indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset instanceCount:instanceCount baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    RDNA4Buffer *ib = [indexBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indexBuffer : nil;
    if (ib && _gfx3dCandidate && [self rdna4PrepareGfx3dDrawWithTopology:type]) {
        const uint64_t baseVa = [ib rdna4InternalGpuAddress];
        const size_t elemSz = (indexType == MTLIndexTypeUInt32) ? 4u : 2u;
        const gm_pm4_gfx3d_index_type_t git = (indexType == MTLIndexTypeUInt32)
            ? GM_PM4_GFX3D_INDEX_UINT32 : GM_PM4_GFX3D_INDEX_UINT16;
        if (baseVa != 0ull && indexBufferOffset <= ib->_len) {
            const uint32_t maxIdx = (uint32_t)((ib->_len - indexBufferOffset) / elemSz);
            if (gm_pm4_gfx3d_draw_indexed(_gfx3dEnc, baseVa + (uint64_t)indexBufferOffset,
                                          maxIdx, git, (uint32_t)indexCount, (uint32_t)instanceCount,
                                          (int32_t)baseVertex, (uint32_t)baseInstance, NULL) == GM_PM4_OK) {
                [_cb rdna4Retain:ib];
                [_cb rdna4TouchManaged:ib];
                return;
            }
        }
    }
    if (!ib || ![self rdna4PrepareDrawTopology:rdna4_topo(type) baseVertex:(uint32_t)baseVertex baseInstance:(uint32_t)baseInstance])
        return;
    [_cb rdna4Retain:ib];
    [_cb rdna4TouchManaged:ib];
    VkIndexType vkit = (indexType == MTLIndexTypeUInt32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    VkDeviceSize ibVkOff = [ib rdna4VkOffset] + (VkDeviceSize)indexBufferOffset;
    if (_primRestartOverride && _primRestartEnabled && indexCount > 0u) {
        const BOOL is32 = (indexType == MTLIndexTypeUInt32);
        const NSUInteger defIdx = is32 ? 0xFFFFFFFFu : 0xFFFFu;
        if (_primRestartIndex != defIdx && (!is32 ? _primRestartIndex <= 0xFFFFu : YES)) {
            const uint8_t *srcBase = (const uint8_t *)ib->_ptr;
            const size_t elemSz = is32 ? 4u : 2u;
            const size_t needBytes = (size_t)indexCount * elemSz;
            if (srcBase && indexBufferOffset <= ib->_len && needBytes <= (size_t)(ib->_len - indexBufferOffset)) {
                RDNA4Buffer *tmpIb = [[RDNA4Buffer alloc] initWithDevice:_dev length:needBytes
                                                                 options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                                   bytes:NULL noCopy:NO readOnly:NO heap:nil];
                if (tmpIb && tmpIb->_buf != VK_NULL_HANDLE && tmpIb->_ptr != NULL) {
                    if (is32) {
                        const uint32_t *s32 = (const uint32_t *)(srcBase + indexBufferOffset);
                        uint32_t *d32 = (uint32_t *)tmpIb->_ptr;
                        const uint32_t match = (uint32_t)_primRestartIndex;
                        for (NSUInteger k = 0u; k < indexCount; ++k) {
                            d32[k] = (s32[k] == match) ? 0xFFFFFFFFu : s32[k];
                        }
                    } else {
                        const uint16_t *s16 = (const uint16_t *)(srcBase + indexBufferOffset);
                        uint16_t *d16 = (uint16_t *)tmpIb->_ptr;
                        const uint16_t match = (uint16_t)_primRestartIndex;
                        for (NSUInteger k = 0u; k < indexCount; ++k) {
                            d16[k] = (s16[k] == match) ? 0xFFFFu : s16[k];
                        }
                    }
                    [_cb rdna4Retain:tmpIb];
                    ib = tmpIb;
                    ibVkOff = [tmpIb rdna4VkOffset];
                }
            } else if (!srcBase) {
                RDNA4_ONCE("custom primitiveRestartIndex 0x%lx on non-host-mapped index buffer",
                           (unsigned long)_primRestartIndex);
            }
        }
    }
    uint32_t gen = [ib rdna4BackingGen];
    if (gm_draw_cache_bind_ib(&_dc, [ib vkBuffer], (uint64_t)ibVkOff, gen, vkit) &&
        RDNA4R.coreDev.vk.cmd_bind_index_buffer) {
        RDNA4R.coreDev.vk.cmd_bind_index_buffer(_vkCmd, [ib vkBuffer], ibVkOff, vkit);
    }
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDEX;
    if (RDNA4R.coreDev.vk.cmd_draw_indexed) {
        RDNA4R.coreDev.vk.cmd_draw_indexed(_vkCmd, (uint32_t)indexCount, (uint32_t)instanceCount,
                                           0u, (int32_t)baseVertex, (uint32_t)baseInstance);
    }
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    RDNA4Buffer *ib = [indexBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indexBuffer : nil;
    RDNA4Buffer *ind = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (ib && ind && _gfx3dCandidate && [self rdna4PrepareGfx3dDrawWithTopology:type]) {
        const uint64_t ibVa = [ib rdna4InternalGpuAddress];
        const uint64_t indVa = [ind rdna4InternalGpuAddress];
        const size_t elemSz = (indexType == MTLIndexTypeUInt32) ? 4u : 2u;
        const gm_pm4_gfx3d_index_type_t git = (indexType == MTLIndexTypeUInt32)
            ? GM_PM4_GFX3D_INDEX_UINT32 : GM_PM4_GFX3D_INDEX_UINT16;
        if (ibVa != 0ull && indVa != 0ull && indexBufferOffset <= ib->_len &&
            indirectBufferOffset <= ind->_len && (ind->_len - indirectBufferOffset) >= 20u) {
            const uint32_t maxIdx = (uint32_t)((ib->_len - indexBufferOffset) / elemSz);
            if (gm_pm4_gfx3d_draw_indexed_indirect(_gfx3dEnc, ibVa + (uint64_t)indexBufferOffset,
                                                   maxIdx, git, indVa + (uint64_t)indirectBufferOffset,
                                                   1u, 20u, 0ull, NULL) == GM_PM4_OK) {
                [_cb rdna4Retain:ib];
                [_cb rdna4Retain:ind];
                [_cb rdna4TouchManaged:ib];
                [_cb rdna4TouchManaged:ind];
                return;
            }
        }
    }
    if (!ib || !ind || ![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4Retain:ind];
    [_cb rdna4TouchManaged:ib];
    [_cb rdna4TouchManaged:ind];
    VkIndexType vkit = (indexType == MTLIndexTypeUInt32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    const VkDeviceSize ibVkOff = [ib rdna4VkOffset] + (VkDeviceSize)indexBufferOffset;
    if (gm_draw_cache_bind_ib(&_dc, [ib vkBuffer], (uint64_t)ibVkOff, [ib rdna4BackingGen], vkit) &&
        RDNA4R.coreDev.vk.cmd_bind_index_buffer) {
        RDNA4R.coreDev.vk.cmd_bind_index_buffer(_vkCmd, [ib vkBuffer], ibVkOff, vkit);
    }
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDEX | GM_SEG_WORK_RENDER_INDIRECT;
    if (RDNA4R.coreDev.vk.cmd_draw_indexed_indirect) {
        RDNA4R.coreDev.vk.cmd_draw_indexed_indirect(_vkCmd, [ind vkBuffer], [ind rdna4VkOffset] + (VkDeviceSize)indirectBufferOffset, 1u, 20u);
    }
}

/* ---- Tessellation & Indirect Command Buffers ---- */
- (void)setTessellationFactorScale:(float)scale { _tessFactorScale = scale; }

- (void)setTessellationFactorBuffer:(id)b offset:(NSUInteger)off instanceStride:(NSUInteger)st {
    _tessFactorBuf = b;
    _tessFactorOff = off;
    _tessFactorStride = st;
    if (b) [_cb rdna4Retain:b];
}

- (BOOL)rdna4PreparePatchDraw:(NSUInteger)numCP
                      indexed:(BOOL)indexed
                   patchIndex:(id)patchBuf
             patchIndexOffset:(NSUInteger)patchOff
                 controlIndex:(id)cpBuf
           controlIndexOffset:(NSUInteger)cpOff
                     indirect:(BOOL)indirect GM_OBJC_DIRECT {
    if (_ended || _hostWriteDropped || !_pso || !RDNA4R.ok) return NO;
    if (![_pso rdna4IsTessellation]) {
        [_cb rdna4Fail:@"drawPatches requires a tessellation render pipeline"];
        return NO;
    }
    const rdna4_tess_cfg_t *cfg = [_pso tessCfg];
    if (!cfg || !numCP || numCP > RDNA4R.maxTessPatchSize) {
        [_cb rdna4Fail:@"drawPatches control point count invalid or unsupported"];
        return NO;
    }
    RDNA4Buffer *tfBuf = [_tessFactorBuf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)_tessFactorBuf : nil;
    uint64_t tfVa = tfBuf ? [tfBuf rdna4InternalGpuAddress] : 0ull;
    if (!tfBuf || [tfBuf device] != _dev || (_tessFactorOff & 3u) || (_tessFactorStride & 3u) ||
        _tessFactorOff > tfBuf->_len || !tfVa || _tessFactorOff > UINT64_MAX - tfVa) {
        [_cb rdna4Fail:@"tessellation factor buffer, offset, or instance stride is invalid"];
        return NO;
    }
    uint32_t fbytes = rdna4_tess_factor_stride(cfg);
    if ((!indirect || cfg->factor_step == RDNA4_TESS_FSTEP_CONST) &&
        fbytes > tfBuf->_len - _tessFactorOff) {
        [_cb rdna4Fail:@"tessellation factor buffer range exceeds buffer length"];
        return NO;
    }
    RDNA4Buffer *pIdxBuf = nil;
    uint64_t pIdxVa = 0ull;
    if (patchBuf) {
        pIdxBuf = [patchBuf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)patchBuf : nil;
        pIdxVa = pIdxBuf ? [pIdxBuf rdna4InternalGpuAddress] : 0ull;
        if (!pIdxBuf || [pIdxBuf device] != _dev || (patchOff & 3u) ||
            patchOff > pIdxBuf->_len || !pIdxVa || patchOff > UINT64_MAX - pIdxVa) {
            [_cb rdna4Fail:@"tessellation patch index buffer or offset is invalid"];
            return NO;
        }
    }
    RDNA4Buffer *cpIdxBuf = nil;
    uint64_t cpIdxVa = 0ull;
    if (indexed) {
        if (cfg->cp_idx_type == RDNA4_TESS_CPIDX_NONE) {
            [_cb rdna4Fail:@"drawIndexedPatches requires tessellationControlPointIndexType != None"];
            return NO;
        }
        NSUInteger align = (cfg->cp_idx_type == RDNA4_TESS_CPIDX_U32) ? 4u : 2u;
        cpIdxBuf = [cpBuf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)cpBuf : nil;
        cpIdxVa = cpIdxBuf ? [cpIdxBuf rdna4InternalGpuAddress] : 0ull;
        if (!cpIdxBuf || [cpIdxBuf device] != _dev || (cpOff & (align - 1u)) ||
            cpOff > cpIdxBuf->_len || !cpIdxVa || cpOff > UINT64_MAX - cpIdxVa) {
            [_cb rdna4Fail:@"control point index buffer, alignment, or offset is invalid"];
            return NO;
        }
    }

    rdna4_tess_draw_params_t params;
    memset(&params, 0, sizeof(params));
    params.factor_bda = tfVa + _tessFactorOff;
    params.factor_size = tfBuf->_len - _tessFactorOff;
    params.factor_instance_stride = _tessFactorStride;
    if (pIdxBuf) {
        params.patch_idx_bda = pIdxVa + patchOff;
        params.patch_idx_size = pIdxBuf->_len - patchOff;
    }
    if (cpIdxBuf) {
        params.cp_idx_bda = cpIdxVa + cpOff;
        params.cp_idx_size = cpIdxBuf->_len - cpOff;
    }
    params.factor_scale = _tessFactorScale;
    params.num_patch_cp = (uint32_t)numCP;

    for (uint32_t i = 0u; i < cfg->num_inputs; ++i) {
        const rdna4_tess_input_t *in = &cfg->inputs[i];
        if (!in->has_attr || !_pb || in->buf_idx >= GM_STAGE_MAX_BUFS) continue;
        const gm_buf_slot_t *slot = &_pb->vslots.bufs[in->buf_idx];
        RDNA4Buffer *vb = (((_pb->vslots.buf_mask >> in->buf_idx) & 1u) && slot->buf_id)
            ? (__bridge RDNA4Buffer *)(void *)(uintptr_t)slot->buf_id : nil;
        uint64_t vo = slot->offset;
        if (!vb || ![vb isKindOfClass:RDNA4Buffer.class] || [vb device] != _dev || vo > vb->_len) {
            [_cb rdna4Fail:[NSString stringWithFormat:@"tessellation vertex buffer %u missing or out of range", in->buf_idx]];
            return NO;
        }
        uint64_t va = [vb rdna4InternalGpuAddress];
        if (!va || vo > UINT64_MAX - va) {
            [_cb rdna4Fail:[NSString stringWithFormat:@"tessellation vertex buffer %u has invalid GPU address", in->buf_idx]];
            return NO;
        }
        if (!params.vb_bda[in->buf_idx]) {
            [_cb rdna4RetainEncoded:vb];
            params.vb_bda[in->buf_idx] = va + vo;
            params.vb_size[in->buf_idx] = vb->_len - vo;
        }
    }

    [_cb rdna4RetainEncoded:tfBuf];
    [_cb rdna4TouchManaged:tfBuf];
    if (pIdxBuf) { [_cb rdna4RetainEncoded:pIdxBuf]; [_cb rdna4TouchManaged:pIdxBuf]; }
    if (cpIdxBuf) { [_cb rdna4RetainEncoded:cpIdxBuf]; [_cb rdna4TouchManaged:cpIdxBuf]; }

    if (![self rdna4PrepareDrawTopology:VK_PRIMITIVE_TOPOLOGY_PATCH_LIST]) return NO;

    VkDescriptorSetLayout tdsl = [_pso tessDsl];
    if (tdsl == VK_NULL_HANDLE) tdsl = [_pso icbTessDsl];
    if (tdsl != VK_NULL_HANDLE) {
        RDNA4Buffer *pbuf = nil;
        NSUInteger poff = 0u;
        if (![_cb rdna4Bytes:&params length:sizeof(params) buffer:&pbuf offset:&poff]) return NO;
        VkDescriptorSet ds = [_cb rdna4AllocSet:tdsl];
        if (ds == VK_NULL_HANDLE) return NO;
        VkDescriptorBufferInfo dbi = { [pbuf vkBuffer], (VkDeviceSize)poff, sizeof(params) };
        VkWriteDescriptorSet wds = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = ds,
            .dstBinding = 0u,
            .descriptorCount = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbi,
        };
        if (RDNA4R.coreDev.vk.update_descriptor_sets) {
            RDNA4R.coreDev.vk.update_descriptor_sets(RDNA4R.dev, 1u, &wds, 0u, NULL);
        }
        if (RDNA4R.coreDev.vk.cmd_bind_descriptor_sets) {
            RDNA4R.coreDev.vk.cmd_bind_descriptor_sets(_vkCmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                       [_pso layout], [_pso tessSet], 1u, &ds, 0u, NULL);
        }
    }
    return YES;
}

- (void)drawPatches:(NSUInteger)cp patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc
   patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio
      instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
    if (_hostWriteDropped || !pc || !ic) return;
    if (pc > UINT32_MAX || ic > UINT32_MAX || ps > UINT32_MAX || bi > UINT32_MAX ||
        pc - 1u > UINT32_MAX - ps || ic - 1u > UINT32_MAX - bi) {
        [_cb rdna4Fail:@"drawPatches range exceeds Vulkan 32-bit limits"];
        return;
    }
    if ([self rdna4PreparePatchDraw:cp indexed:NO patchIndex:pib patchIndexOffset:pio
                       controlIndex:nil controlIndexOffset:0 indirect:NO]) {
        _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW;
        if (RDNA4R.coreDev.vk.cmd_draw) {
            RDNA4R.coreDev.vk.cmd_draw(_vkCmd, (uint32_t)pc, (uint32_t)ic, (uint32_t)ps, (uint32_t)bi);
        }
    }
}

- (void)drawPatches:(NSUInteger)cp patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio
     indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib || (indirectBufferOffset & 3u) || indirectBufferOffset > ib->_len ||
        sizeof(VkDrawIndirectCommand) > ib->_len - indirectBufferOffset) {
        [_cb rdna4Fail:@"drawPatches indirectBuffer or offset is invalid"];
        return;
    }
    if ([self rdna4PreparePatchDraw:cp indexed:NO patchIndex:pib patchIndexOffset:pio
                       controlIndex:nil controlIndexOffset:0 indirect:YES]) {
        [_cb rdna4RetainEncoded:ib];
        [_cb rdna4TouchManaged:ib];
        _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDIRECT;
        if (RDNA4R.coreDev.vk.cmd_draw_indirect) {
            RDNA4R.coreDev.vk.cmd_draw_indirect(_vkCmd, [ib vkBuffer], [ib rdna4VkOffset] + (VkDeviceSize)indirectBufferOffset,
                                                1u, (uint32_t)sizeof(VkDrawIndirectCommand));
        }
    }
}

- (void)drawIndexedPatches:(NSUInteger)cp patchStart:(NSUInteger)ps patchCount:(NSUInteger)pc
          patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio
   controlPointIndexBuffer:(id)cpib controlPointIndexBufferOffset:(NSUInteger)cpio
             instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
    if (_hostWriteDropped || !pc || !ic) return;
    if (pc > UINT32_MAX || ic > UINT32_MAX || ps > UINT32_MAX || bi > UINT32_MAX ||
        pc - 1u > UINT32_MAX - ps || ic - 1u > UINT32_MAX - bi) {
        [_cb rdna4Fail:@"drawIndexedPatches range exceeds Vulkan 32-bit limits"];
        return;
    }
    if ([self rdna4PreparePatchDraw:cp indexed:YES patchIndex:pib patchIndexOffset:pio
                       controlIndex:cpib controlIndexOffset:cpio indirect:NO]) {
        _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW;
        if (RDNA4R.coreDev.vk.cmd_draw) {
            RDNA4R.coreDev.vk.cmd_draw(_vkCmd, (uint32_t)pc, (uint32_t)ic, (uint32_t)ps, (uint32_t)bi);
        }
    }
}

- (void)drawIndexedPatches:(NSUInteger)cp patchIndexBuffer:(id)pib patchIndexBufferOffset:(NSUInteger)pio
   controlPointIndexBuffer:(id)cpib controlPointIndexBufferOffset:(NSUInteger)cpio
            indirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib || (indirectBufferOffset & 3u) || indirectBufferOffset > ib->_len ||
        sizeof(VkDrawIndirectCommand) > ib->_len - indirectBufferOffset) {
        [_cb rdna4Fail:@"drawIndexedPatches indirectBuffer or offset is invalid"];
        return;
    }
    if ([self rdna4PreparePatchDraw:cp indexed:YES patchIndex:pib patchIndexOffset:pio
                       controlIndex:cpib controlIndexOffset:cpio indirect:YES]) {
        [_cb rdna4RetainEncoded:ib];
        [_cb rdna4TouchManaged:ib];
        _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDIRECT;
        if (RDNA4R.coreDev.vk.cmd_draw_indirect) {
            RDNA4R.coreDev.vk.cmd_draw_indirect(_vkCmd, [ib vkBuffer], [ib rdna4VkOffset] + (VkDeviceSize)indirectBufferOffset,
                                                1u, (uint32_t)sizeof(VkDrawIndirectCommand));
        }
    }
}

/* executeCommandsInBuffer: selectors live in RDNA4RenderEncoder (RDNA4IndirectCommands) in garnet_icb_execute.m. */

/* ---- Synchronization, residency, counters, and debug ---- */
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [_cb rdna4UseResource:resource usage:usage];
    if ([resource isKindOfClass:RDNA4Texture.class]) {
        RDNA4Texture *t = (RDNA4Texture *)resource;
        if (usage & MTLResourceUsageWrite) {
            [_cb rdna4IOWritten:t];
            RDNA4Texture *root = t;
            while (root && root->_parentTex) root = root->_parentTex;
            [_passWrittenTexs addObject:(root ? root : t)];
            _hasStorageWrite = YES;
        }
        [self rdna4TransitionBoundTexture:t];
    }
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResource:resource usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [self useResource:resources[i] usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count
               usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResources:resources count:count usage:usage];
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (!heap) return;
    [_cb rdna4UseHeap:heap];
    if ([heap isKindOfClass:RDNA4Heap.class]) {
        for (id child in [(RDNA4Heap *)heap rdna4LiveResources]) {
            if ([child isKindOfClass:RDNA4Texture.class]) {
                RDNA4Texture *t = (RDNA4Texture *)child;
                if (!__atomic_load_n(&t->_hpAl, __ATOMIC_ACQUIRE)) {
                    [_cb rdna4TouchLinearTexture:t];
                    [self rdna4TransitionBoundTexture:t];
                }
            }
        }
    }
}

- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    (void)stages;
    [self useHeap:heap];
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages {
    (void)stages;
    [self useHeaps:heaps count:count];
}

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    if (_gfx3dCandidate || _gfx3dPassBegun) [self rdna4HandoffGfx3dToRadv];
    if (_vkCmd != VK_NULL_HANDLE && _inPass) {
        _pendingFenceBarrier = YES;
        [_cb rdna4UpdateFence:fence emitBarrier:NO];
    } else {
        [_cb rdna4UpdateFence:fence emitBarrier:(_vkCmd != VK_NULL_HANDLE)];
    }
}

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    if (_gfx3dCandidate || _gfx3dPassBegun) [self rdna4HandoffGfx3dToRadv];
    if (_vkCmd != VK_NULL_HANDLE && _inPass) [self rdna4EndPass];
    [_cb rdna4WaitForFence:fence emitBarrier:(_vkCmd != VK_NULL_HANDLE)];
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_gfx3dCandidate || _gfx3dPassBegun) [self rdna4HandoffGfx3dToRadv];
    if (![sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class] || !_cb || _vkCmd == VK_NULL_HANDLE) return;
    if (_inPass) [self rdna4EndPass];
    [(RDNA4CounterSampleBuffer *)sampleBuffer rdna4SampleOnCommandBuffer:_cb
                                                         vkCommandBuffer:_vkCmd
                                                             sampleIndex:sampleIndex
                                                                 barrier:barrier
                                                              stageFlags:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                                                     who:"render"];
}

- (void)textureBarrier {
    if (_gfx3dCandidate || _gfx3dPassBegun) [self rdna4HandoffGfx3dToRadv];
    if (_ended || _hostWriteDropped || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok ||
        !RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        return;
    }
    if (_inPass && _useDynamicRendering) {
        /* Dynamic rendering does not permit a sampled-image feedback-loop barrier
         * inside vkCmdBeginRendering without local-read feedback state; ending the
         * pass emits the full CB/DB->shader barrier and resumes with LOAD_OP_LOAD. */
        [self rdna4EndPass];
        _dynDirty = GARNET_DYN_ALL;
        return;
    }
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                         VK_ACCESS_SHADER_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };
    VkDependencyFlags depFlags = 0u;
    if (_inPass) {
        depFlags = VK_DEPENDENCY_BY_REGION_BIT;
        if ((_fetch || _passAttAliased) && RDNA4R.coreDev.feats.attachment_feedback_loop_layout) {
            depFlags |= VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT;
        }
    }
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(
        _vkCmd,
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        depFlags, 1u, &mb, 0u, NULL, 0u, NULL);
}

static VkPipelineStageFlags gm_mtl_render_stages_to_vk(MTLRenderStages stages, BOOL isBefore, MTLBarrierScope scope) {
    VkPipelineStageFlags vk = 0u;
    if (stages & MTLRenderStageVertex) {
        vk |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        if (isBefore && (scope & MTLBarrierScopeBuffers)) {
            vk |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        }
    }
    if (stages & MTLRenderStageFragment) {
        vk |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        if (scope & (MTLBarrierScopeRenderTargets | MTLBarrierScopeTextures)) {
            vk |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                  VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        }
    }
    if (stages & (MTLRenderStages)4u) { /* MTLRenderStageTile */
        vk |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    if (stages & (MTLRenderStages)8u) { /* MTLRenderStageObject */
        vk |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT;
        if (isBefore && (scope & MTLBarrierScopeBuffers)) vk |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    if (stages & (MTLRenderStages)16u) { /* MTLRenderStageMesh */
        vk |= VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
        if (isBefore && (scope & MTLBarrierScopeBuffers)) vk |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    if (vk == 0u) {
        vk = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | (isBefore ? VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT : 0u);
    }
    return vk;
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    if (_gfx3dCandidate || _gfx3dPassBegun) [self rdna4HandoffGfx3dToRadv];
    if (_ended || _hostWriteDropped || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok || !RDNA4R.coreDev.vk.cmd_pipeline_barrier)
        return;
    if (scope == 0u) scope = MTLBarrierScopeBuffers | MTLBarrierScopeTextures | MTLBarrierScopeRenderTargets;
    /* Split active render pass so cross-stage buffer/storage-image/vertex/indirect barriers
     * are valid outside a subpass self-dependency and order all requested scopes cleanly. */
    if (_inPass) [self rdna4EndPass];

    VkPipelineStageFlags srcStage = gm_mtl_render_stages_to_vk(after, NO, scope);
    VkPipelineStageFlags dstStage = gm_mtl_render_stages_to_vk(before, YES, scope);
    VkAccessFlags srcAccess = 0u;
    VkAccessFlags dstAccess = 0u;
    if (scope & MTLBarrierScopeBuffers) {
        srcAccess |= VK_ACCESS_SHADER_WRITE_BIT;
        dstAccess |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                     VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                     VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    }
    if (scope & MTLBarrierScopeTextures) {
        srcAccess |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dstAccess |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                     VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
    }
    if (scope & MTLBarrierScopeRenderTargets) {
        srcStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        dstStage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        srcAccess |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dstAccess |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                     VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    }
    if (!srcAccess) srcAccess = VK_ACCESS_MEMORY_WRITE_BIT;
    if (!dstAccess) dstAccess = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;

    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = srcAccess,
        .dstAccessMask = dstAccess,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, srcStage, dstStage, 0u,
                                           1u, &mb, 0u, NULL, 0u, NULL);
    _dynDirty = GARNET_DYN_ALL;
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    MTLBarrierScope scope = 0u;
    if (resources && count > 0u) {
        for (NSUInteger i = 0u; i < count; ++i) {
            id res = resources[i];
            if ([res isKindOfClass:RDNA4Buffer.class]) {
                scope |= MTLBarrierScopeBuffers;
            } else if ([res isKindOfClass:RDNA4Texture.class]) {
                scope |= MTLBarrierScopeTextures;
                if (gm_tex_aliases_pass_att(self, (RDNA4Texture *)res)) scope |= MTLBarrierScopeRenderTargets;
            } else {
                scope |= MTLBarrierScopeBuffers | MTLBarrierScopeTextures;
            }
        }
    }
    if (!scope) scope = MTLBarrierScopeBuffers | MTLBarrierScopeTextures;
    [self memoryBarrierWithScope:scope afterStages:after beforeStages:before];
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index {
    NSNumber *key = gm_render_own_key(kind, fragment, index);
    if (object) {
        if (!_ownedRes) _ownedRes = [NSMutableDictionary dictionary];
        _ownedRes[key] = object;
        [_cb rdna4RetainEncoded:object];
    } else if (_ownedRes) {
        [_ownedRes removeObjectForKey:key];
    }
    _resSnapDirty = YES;
}

- (void)rdna4NeedTex:(RDNA4Texture *)t layout:(VkImageLayout)l writable:(BOOL)writable {
    if (!t) return;
    [self rdna4Need:t layout:l];
    if (writable) [_cb rdna4IOWritten:t];
}

- (void)rdna4Need:(RDNA4Texture *)t layout:(VkImageLayout)l {
    if (!t) return;
    [_cb rdna4Retain:t];
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (root && root->_shadowWaitSem != VK_NULL_HANDLE && root->_shadowWaitVal != 0ull) {
        [_cb rdna4AddExternalTimelineWait:root->_shadowWaitSem
                                    value:root->_shadowWaitVal
                                    stage:VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                          VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                          VK_PIPELINE_STAGE_TRANSFER_BIT];
        _ws2dCandidate = NO;
    }
    if (_vkCmd != VK_NULL_HANDLE && t->_img != VK_NULL_HANDLE) {
        const VkImageLayout effLay = rdna4_use_layout(t, l);
        if (_inPass && t->_layout != effLay) [self rdna4EndPass];
        rdna4_tex_to(_vkCmd, t, l);
    }
}

- (void)rdna4EndPass {
    if (_occPool != VK_NULL_HANDLE && _occ && _vkCmd != VK_NULL_HANDLE) {
        uint32_t endIdx = UINT32_MAX;
        if (gm_occ_end(_occ, &endIdx) && endIdx != UINT32_MAX && RDNA4R.coreDev.vk.cmd_end_query) {
            RDNA4R.coreDev.vk.cmd_end_query(_vkCmd, _occPool, endIdx);
        }
    }
    if (_inPass && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
        if (_useDynamicRendering) {
            (void)gm_dr_end(&RDNA4R.coreDev, _vkCmd);
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier && _passAtts.count) {
                /* Flush CB/DB/DCC attachment writes so a mid-pass split resuming with
                 * LOAD_OP_LOAD or subsequent compute/transfer reads see coherent output. */
                VkMemoryBarrier attMb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_READ_BIT |
                                     VK_ACCESS_SHADER_WRITE_BIT |
                                     VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_TRANSFER_READ_BIT |
                                     VK_ACCESS_TRANSFER_WRITE_BIT,
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                    _vkCmd,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0u, 1u, &attMb, 0u, NULL, 0u, NULL);
            }
        } else if (RDNA4R.coreDev.vk.cmd_end_render_pass) {
            RDNA4R.coreDev.vk.cmd_end_render_pass(_vkCmd);
        }
    }
    _inPass = NO;
    for (RDNA4Texture *t in _passAtts) {
        rdna4_cb_mark_texture_written(_cb, t);
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (root) {
            [root rdna4SetLastWriterWasGfxAttachment:YES];
            if (root->_layoutTracker.image == root->_img) {
                gm_dr_tracker_note_use(&root->_layoutTracker, root->_layout,
                                       [root rdna4IsDS] ? GM_LAYOUT_USE_DEPTH_STENCIL : GM_LAYOUT_USE_COLOR_ATT);
            }
        }
    }
    for (RDNA4Texture *t in _passWrittenTexs) {
        rdna4_cb_mark_texture_written(_cb, t);
    }
    [_passBoundTexs removeAllObjects];
    [_passWrittenTexs removeAllObjects];
    if ((_hasStorageWrite || _pendingFenceBarrier) && _vkCmd != VK_NULL_HANDLE) {
        _pendingFenceBarrier = NO;
        rdna4_full_barrier(_vkCmd);
    }
}

- (void)rdna4BeginPass {
    if (_gfx3dCandidate || _gfx3dPassBegun) [self rdna4HandoffGfx3dToRadv];
    [self rdna4EnsurePass];
}

- (void)rdna4SyncResourceSegment {
    gm_draw_cache_reset(&_dc);
    gm_draw_dirty_on_subcb_rollover(&_dd);
    _resSnapDirty = YES;
}

- (void)rdna4SnapshotResources {
    if (!_cb || !_resSnapDirty) return;
    if (_pso) [_cb rdna4RetainEncoded:_pso];
    if (_dsState) [_cb rdna4RetainEncoded:_dsState];
    if (_visBuf) [_cb rdna4RetainEncoded:_visBuf];
    if (_tessFactorBuf) [_cb rdna4RetainEncoded:_tessFactorBuf];
    for (RDNA4Texture *t in _passAtts) [_cb rdna4RetainEncoded:t];
    for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS && i < 31u; ++i) {
        if (_pb && ((_pb->vslots.buf_mask >> i) & 1u) && _pb->vslots.bufs[i].buf_id) {
            id vb = (__bridge id)(void *)(uintptr_t)_pb->vslots.bufs[i].buf_id;
            if (vb) [_cb rdna4RetainEncoded:vb];
        }
        if (_pb && ((_pb->fslots.buf_mask >> i) & 1u) && _pb->fslots.bufs[i].buf_id) {
            id fb = (__bridge id)(void *)(uintptr_t)_pb->fslots.bufs[i].buf_id;
            if (fb) [_cb rdna4RetainEncoded:fb];
        }
        if (_vRt && _vRt->as[i]) [_cb rdna4RetainEncoded:_vRt->as[i]];
        if (_fRt && _fRt->as[i]) [_cb rdna4RetainEncoded:_fRt->as[i]];
        if (_vRt && _vRt->ift[i]) [_cb rdna4RetainEncoded:_vRt->ift[i]];
        if (_fRt && _fRt->ift[i]) [_cb rdna4RetainEncoded:_fRt->ift[i]];
    }
    if (_ownedRes) {
        for (id obj in [_ownedRes allValues]) {
            [_cb rdna4RetainEncoded:obj];
        }
    }
    _resSnapDirty = NO;
}

- (void)rdna4OccDraw {}

- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args fragment:(BOOL)fragment {
    if (!args || !_pb) return;
    gm_stage_slots_t *sl = fragment ? &_pb->fslots : &_pb->vslots;
    for (uint32_t i = 0; i < args->buffers && i < GM_STAGE_MAX_BUFS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &bnd)) continue;
        if (bnd.value != 0ull &&
            (bnd.kind == RDNA4MTL4_ADDRESS || bnd.kind == RDNA4MTL4_ADDRESS_STRIDED || bnd.kind == RDNA4MTL4_BUFFER_RESOURCE)) {
            VkDeviceSize off = 0u;
            RDNA4Buffer *resolved = rdna4_mtl4_lookup_buffer(_dev, bnd.value, 1ull, &off);
            if (resolved) {
                if (fragment) {
                    [self setFragmentBuffer:(id<MTLBuffer>)resolved offset:(NSUInteger)off atIndex:i];
                } else if (bnd.kind == RDNA4MTL4_ADDRESS_STRIDED) {
                    [self setVertexBuffer:(id<MTLBuffer>)resolved offset:(NSUInteger)off
                          attributeStride:(NSUInteger)bnd.stride atIndex:i];
                } else {
                    if (i < 31u) _vbufStrides[i] = 0u;
                    [self setVertexBuffer:(id<MTLBuffer>)resolved offset:(NSUInteger)off atIndex:i];
                }
            } else {
                if (fragment) [self setFragmentBuffer:nil offset:0 atIndex:i];
                else {
                    if (i < 31u) _vbufStrides[i] = (bnd.kind == RDNA4MTL4_ADDRESS_STRIDED) ? (uint32_t)bnd.stride : 0u;
                    [self setVertexBuffer:nil offset:0 atIndex:i];
                }
                sl->bufs[i].gpu_va = bnd.value;
                sl->bufs[i].offset = 0ull;
                sl->buf_mask |= (1u << i);
            }
        } else {
            if (fragment) {
                [self setFragmentBuffer:nil offset:0 atIndex:i];
            } else {
                if (i < 31u) _vbufStrides[i] = 0u;
                [self setVertexBuffer:nil offset:0 atIndex:i];
            }
        }
    }
    for (uint32_t i = 0; i < args->textures && i < GM_STAGE_MAX_TEXS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &bnd)) continue;
        RDNA4Texture *t = (bnd.kind == RDNA4MTL4_TEXTURE && bnd.value != 0ull)
            ? rdna4_v4_lookup_texture(bnd.value, _dev) : nil;
        if (fragment) [self setFragmentTexture:(id<MTLTexture>)t atIndex:i];
        else [self setVertexTexture:(id<MTLTexture>)t atIndex:i];
    }
    for (uint32_t i = 0; i < args->samplers && i < GM_STAGE_MAX_SAMPS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &bnd)) continue;
        RDNA4SamplerState *s = (bnd.kind == RDNA4MTL4_SAMPLER && bnd.value != 0ull)
            ? rdna4_v4_lookup_sampler(bnd.value, _dev) : nil;
        if (fragment) [self setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:i];
        else [self setVertexSamplerState:(id<MTLSamplerState>)s atIndex:i];
    }
}

static BOOL gm_exec_yinv_resolve(VkCommandBuffer vkCmd, RDNA4Texture *srcTex,
                                 RDNA4Texture *dstTex, RDNA4Texture *tmp1x,
                                 const GMRenderYInvMeta *m, RDNA4CommandBuffer *cb) {
    if (!m || !m->active || !dstTex || vkCmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_blit_image)
        return NO;
    RDNA4Texture *blitSrc = tmp1x ?: srcTex;
    if (!blitSrc || blitSrc->_img == VK_NULL_HANDLE || dstTex->_img == VK_NULL_HANDLE) return NO;
    if (blitSrc->_samples > 1u) return NO;
    const uint32_t srcMip = tmp1x ? 0u : m->srcLevel;
    const uint32_t srcSlice = tmp1x ? 0u : m->srcSlice;
    const uint32_t sw = (uint32_t)((blitSrc->_w >> srcMip) ?: 1u);
    const uint32_t sh = (uint32_t)((blitSrc->_h >> srcMip) ?: 1u);
    const uint32_t dw = (uint32_t)((dstTex->_w >> m->dstLevel) ?: 1u);
    const uint32_t dh = (uint32_t)((dstTex->_h >> m->dstLevel) ?: 1u);
    rdna4_tex_to(vkCmd, blitSrc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rdna4_tex_to(vkCmd, dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit region = {
        .srcSubresource = {
            .aspectMask = m->aspect,
            .mipLevel = srcMip,
            .baseArrayLayer = srcSlice,
            .layerCount = 1u,
        },
        .srcOffsets = {
            { 0, m->yInvert ? (int32_t)sh : 0, 0 },
            { (int32_t)sw, m->yInvert ? 0 : (int32_t)sh, 1 },
        },
        .dstSubresource = {
            .aspectMask = m->aspect,
            .mipLevel = m->dstLevel,
            .baseArrayLayer = m->dstSlice,
            .layerCount = 1u,
        },
        .dstOffsets = {
            { 0, 0, 0 },
            { (int32_t)dw, (int32_t)dh, 1 },
        },
    };
    RDNA4R.coreDev.vk.cmd_blit_image(
        vkCmd,
        blitSrc->_img, rdna4_use_layout(blitSrc, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
        dstTex->_img, rdna4_use_layout(dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        1u, &region, VK_FILTER_NEAREST);
    if (cb) rdna4_cb_mark_texture_written(cb, dstTex);
    return YES;
}

static void gm_emit_resolve_to_blit_barrier(VkCommandBuffer vkCmd) {
    if (vkCmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(
        vkCmd,
        VK_PIPELINE_STAGE_TRANSFER_BIT |
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

static BOOL gm_exec_late_msaa_color_resolve(VkCommandBuffer vkCmd, RDNA4Texture *srcTex,
                                            uint32_t srcLevel, uint32_t srcSlice,
                                            RDNA4Texture *dstTex, uint32_t dstLevel, uint32_t dstSlice,
                                            uint32_t w, uint32_t h, uint32_t layers) {
    if (vkCmd == VK_NULL_HANDLE || !srcTex || !dstTex ||
        srcTex->_img == VK_NULL_HANDLE || dstTex->_img == VK_NULL_HANDLE) {
        return NO;
    }
    if (RDNA4R.coreDev.cmd_resolve_image) {
        rdna4_tex_to(vkCmd, srcTex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        rdna4_tex_to(vkCmd, dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageResolve rgn = {
            .srcSubresource = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = srcLevel,
                .baseArrayLayer = srcSlice,
                .layerCount = 1u,
            },
            .srcOffset = { 0, 0, 0 },
            .dstSubresource = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = dstLevel,
                .baseArrayLayer = dstSlice,
                .layerCount = 1u,
            },
            .dstOffset = { 0, 0, 0 },
            .extent = { w ?: 1u, h ?: 1u, 1u },
        };
        RDNA4R.coreDev.cmd_resolve_image(
            vkCmd,
            srcTex->_img, rdna4_use_layout(srcTex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
            dstTex->_img, rdna4_use_layout(dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
            1u, &rgn);
        return YES;
    }
    if (gm_dr_is_enabled(&RDNA4R.coreDev)) {
        VkImageView srcView = [srcTex rdna4AttachmentViewLevel:srcLevel slice:srcSlice layerCount:layers ?: 1u];
        VkImageView dstView = [dstTex rdna4AttachmentViewLevel:dstLevel slice:dstSlice layerCount:layers ?: 1u];
        if (srcView == VK_NULL_HANDLE || dstView == VK_NULL_HANDLE) return NO;
        const bool unified = gm_dr_unified_layouts_enabled(&RDNA4R.coreDev);
        const VkImageLayout attLay = unified ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        rdna4_tex_to(vkCmd, srcTex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        rdna4_tex_to(vkCmd, dstTex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const double zrgba[4] = { 0.0, 0.0, 0.0, 0.0 };
        VkClearColorValue dummyClear;
        const bool isInt = gm_intfmt_clear_value((uint32_t)srcTex->_pf, zrgba, &dummyClear);
        VkRenderingAttachmentInfo ca = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = srcView,
            .imageLayout = rdna4_use_layout(srcTex, attLay),
            .resolveMode = gm_dr_late_color_resolve_mode(isInt),
            .resolveImageView = dstView,
            .resolveImageLayout = rdna4_use_layout(dstTex, attLay),
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        };
        VkRenderingInfo ri = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = { { 0, 0 }, { w ?: 1u, h ?: 1u } },
            .layerCount = layers ?: 1u,
            .colorAttachmentCount = 1u,
            .pColorAttachments = &ca,
        };
        if (RDNA4R.coreDev.vk.cmd_begin_rendering && RDNA4R.coreDev.vk.cmd_end_rendering) {
            RDNA4R.coreDev.vk.cmd_begin_rendering(vkCmd, &ri);
            RDNA4R.coreDev.vk.cmd_end_rendering(vkCmd);
            return YES;
        }
    }
    return NO;
}

static BOOL gm_exec_late_msaa_ds_resolve(VkCommandBuffer vkCmd, RDNA4Texture *srcTex,
                                         uint32_t srcLevel, uint32_t srcSlice,
                                         RDNA4Texture *dstTex, uint32_t dstLevel, uint32_t dstSlice,
                                         VkImageAspectFlags aspect, VkResolveModeFlagBits resolveMode,
                                         uint32_t w, uint32_t h, uint32_t layers) {
    if (vkCmd == VK_NULL_HANDLE || !srcTex || !dstTex ||
        srcTex->_img == VK_NULL_HANDLE || dstTex->_img == VK_NULL_HANDLE ||
        !gm_dr_is_enabled(&RDNA4R.coreDev) ||
        !RDNA4R.coreDev.vk.cmd_begin_rendering || !RDNA4R.coreDev.vk.cmd_end_rendering) {
        return NO;
    }
    VkImageView srcView = [srcTex rdna4AttachmentViewLevel:srcLevel slice:srcSlice layerCount:layers ?: 1u];
    VkImageView dstView = [dstTex rdna4AttachmentViewLevel:dstLevel slice:dstSlice layerCount:layers ?: 1u];
    if (srcView == VK_NULL_HANDLE || dstView == VK_NULL_HANDLE) return NO;
    const bool unified = gm_dr_unified_layouts_enabled(&RDNA4R.coreDev);
    const VkImageLayout attLay = unified ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    rdna4_tex_to(vkCmd, srcTex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    rdna4_tex_to(vkCmd, dstTex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo dsa = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
        .imageView = srcView,
        .imageLayout = rdna4_use_layout(srcTex, attLay),
        .resolveMode = resolveMode ? resolveMode : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
        .resolveImageView = dstView,
        .resolveImageLayout = rdna4_use_layout(dstTex, attLay),
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
    };
    VkRenderingInfo ri = {
        .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
        .renderArea = { { 0, 0 }, { w ?: 1u, h ?: 1u } },
        .layerCount = layers ?: 1u,
        .pDepthAttachment = (aspect == VK_IMAGE_ASPECT_DEPTH_BIT) ? &dsa : NULL,
        .pStencilAttachment = (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) ? &dsa : NULL,
    };
    RDNA4R.coreDev.vk.cmd_begin_rendering(vkCmd, &ri);
    RDNA4R.coreDev.vk.cmd_end_rendering(vkCmd);
    return YES;
}

static BOOL gm_exec_late_resolve(VkCommandBuffer vkCmd, id dev, RDNA4CommandBuffer *cb,
                                 RDNA4Texture *srcTex, RDNA4Texture *dstTex,
                                 const GMRenderYInvMeta *m, gm_mtl_store_action_t storeAction,
                                 VkResolveModeFlagBits dsResolveMode, uint32_t rtLayers) {
    if (!m || !m->active || !srcTex || !dstTex || vkCmd == VK_NULL_HANDLE) return NO;
    const BOOL isDs = (m->aspect != VK_IMAGE_ASPECT_COLOR_BIT) ? YES : NO;
    const RDNA4Fmt *sf = rdna4_fmt(srcTex->_pf);
    const RDNA4Fmt *df = rdna4_fmt(dstTex->_pf);
    const bool fmtsMatch = (sf && df && sf->vk == df->vk);
    const gm_late_resolve_kind_t kind = gm_dr_plan_late_resolve(
        srcTex->_img != VK_NULL_HANDLE,
        dstTex->_img != VK_NULL_HANDLE,
        srcTex->_sm == MTLStorageModeMemoryless,
        isDs ? true : false,
        (uint32_t)(srcTex->_samples ?: 1u),
        m->yInvert ? true : false,
        fmtsMatch,
        storeAction);
    if (kind == GM_LATE_RESOLVE_NONE) return NO;

    const uint32_t sw = (uint32_t)((srcTex->_w >> m->srcLevel) ?: 1u);
    const uint32_t sh = (uint32_t)((srcTex->_h >> m->srcLevel) ?: 1u);
    const uint32_t dw = (uint32_t)((dstTex->_w >> m->dstLevel) ?: 1u);
    const uint32_t dh = (uint32_t)((dstTex->_h >> m->dstLevel) ?: 1u);
    const uint32_t rw = (sw < dw) ? sw : dw;
    const uint32_t rh = (sh < dh) ? sh : dh;

    switch (kind) {
    case GM_LATE_RESOLVE_BLIT_DIRECT:
    case GM_LATE_RESOLVE_BLIT_YINV:
        return gm_exec_yinv_resolve(vkCmd, srcTex, dstTex, nil, m, cb);
    case GM_LATE_RESOLVE_COLOR_DIRECT:
        if (!gm_exec_late_msaa_color_resolve(vkCmd, srcTex, m->srcLevel, m->srcSlice,
                                             dstTex, m->dstLevel, m->dstSlice, rw, rh, rtLayers)) {
            return NO;
        }
        if (cb) rdna4_cb_mark_texture_written(cb, dstTex);
        return YES;
    case GM_LATE_RESOLVE_COLOR_YINV: {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:srcTex->_pf
                                                                                      width:sw
                                                                                     height:sh
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        RDNA4Texture *tmp = (RDNA4Texture *)[dev newTextureWithDescriptor:td];
        if (!tmp) return NO;
        if (cb) [cb rdna4Retain:tmp];
        if (!gm_exec_late_msaa_color_resolve(vkCmd, srcTex, m->srcLevel, m->srcSlice,
                                             tmp, 0u, 0u, sw, sh, rtLayers)) {
            return NO;
        }
        gm_emit_resolve_to_blit_barrier(vkCmd);
        GMRenderYInvMeta bm = *m;
        bm.srcLevel = 0u;
        bm.srcSlice = 0u;
        return gm_exec_yinv_resolve(vkCmd, tmp, dstTex, tmp, &bm, cb);
    }
    case GM_LATE_RESOLVE_DS_DIRECT:
        if (!gm_exec_late_msaa_ds_resolve(vkCmd, srcTex, m->srcLevel, m->srcSlice,
                                          dstTex, m->dstLevel, m->dstSlice,
                                          m->aspect, dsResolveMode, rw, rh, rtLayers)) {
            return NO;
        }
        if (cb) rdna4_cb_mark_texture_written(cb, dstTex);
        return YES;
    case GM_LATE_RESOLVE_DS_YINV: {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:srcTex->_pf
                                                                                      width:sw
                                                                                     height:sh
                                                                                  mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        RDNA4Texture *tmp = (RDNA4Texture *)[dev newTextureWithDescriptor:td];
        if (!tmp) return NO;
        if (cb) [cb rdna4Retain:tmp];
        if (!gm_exec_late_msaa_ds_resolve(vkCmd, srcTex, m->srcLevel, m->srcSlice,
                                          tmp, 0u, 0u, m->aspect, dsResolveMode, sw, sh, rtLayers)) {
            return NO;
        }
        gm_emit_resolve_to_blit_barrier(vkCmd);
        GMRenderYInvMeta bm = *m;
        bm.srcLevel = 0u;
        bm.srcSlice = 0u;
        return gm_exec_yinv_resolve(vkCmd, tmp, dstTex, tmp, &bm, cb);
    }
    default:
        return NO;
    }
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_hostWriteDropped) {
        if (_inPass && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
            if (_useDynamicRendering) {
                (void)gm_dr_end(&RDNA4R.coreDev, _vkCmd);
            } else if (RDNA4R.coreDev.vk.cmd_end_render_pass) {
                RDNA4R.coreDev.vk.cmd_end_render_pass(_vkCmd);
            }
        }
        _inPass = NO;
        [_passAtts removeAllObjects];
        [_passBoundTexs removeAllObjects];
        [_passWrittenTexs removeAllObjects];
        for (uint32_t k = 0u; k < _nCsbEnd; ++k) _csbEnd[k] = nil;
        _nCsbEnd = 0u;
        [self rdna4ReleaseScratch];
        [self rdna4ReleasePassBuf];
        _ownedRes = nil;
        [super endEncoding];
        return;
    }
    if (_ws2dLayerCount > 0u && [self rdna4FlushWS2DPM4]) {
        [self rdna4ReleaseScratch];
        [self rdna4ReleasePassBuf];
        _ownedRes = nil;
        [super endEncoding];
        return;
    }
    if (_gfx3dEnc && _gfx3dPassBegun && _gfx3dEnc->draws_emitted > 0u && [self rdna4FlushGfx3dPM4]) {
        [self rdna4ReleaseScratch];
        [self rdna4ReleasePassBuf];
        _ownedRes = nil;
        [super endEncoding];
        return;
    }
    if (_gfx3dEnc) {
        gm_pm4_gfx3d_encoder_destroy(_gfx3dEnc);
        free(_gfx3dEnc);
        _gfx3dEnc = NULL;
        _gfx3dPassBegun = NO;
    }
    _gfx3dCandidate = NO;
    _gfx3dPsoValid = NO;
    /* Ensure clear-only render passes (0 draws) still execute their MTLLoadActionClear. */
    BOOL hasTarget = _useDynamicRendering
        ? (_pb && (_pb->dr_built.color_count > 0u || _pb->dr_built.has_depth || _pb->dr_built.has_stencil))
        : (_rp != VK_NULL_HANDLE && _fb != VK_NULL_HANDLE);
    if (gm_render_should_emit_clear_only_pass(_passStartedOnce ? true : false,
                                              _inPass ? true : false,
                                              hasTarget ? true : false,
                                              _hostWriteDropped ? true : false,
                                              _vkCmd)) {
        [self rdna4EnsurePassForEnding:YES];
    }
    if (_occPool != VK_NULL_HANDLE && _occ) {
        uint32_t endIdx = UINT32_MAX;
        if (gm_occ_end(_occ, &endIdx) && endIdx != UINT32_MAX && RDNA4R.coreDev.vk.cmd_end_query) {
            RDNA4R.coreDev.vk.cmd_end_query(_vkCmd, _occPool, endIdx);
        }
    }
    if (_inPass && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
        if (_useDynamicRendering) {
            (void)gm_dr_end(&RDNA4R.coreDev, _vkCmd);
            if (RDNA4R.coreDev.vk.cmd_pipeline_barrier && _passAtts.count) {
                /* Flush CB/DB/DCC attachment writes so a mid-pass split resuming with
                 * LOAD_OP_LOAD or subsequent compute/transfer reads see coherent output. */
                VkMemoryBarrier attMb = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_READ_BIT |
                                     VK_ACCESS_SHADER_WRITE_BIT |
                                     VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_TRANSFER_READ_BIT |
                                     VK_ACCESS_TRANSFER_WRITE_BIT,
                };
                RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                    _vkCmd,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0u, 1u, &attMb, 0u, NULL, 0u, NULL);
            }
        } else if (RDNA4R.coreDev.vk.cmd_end_render_pass) {
            RDNA4R.coreDev.vk.cmd_end_render_pass(_vkCmd);
        }
    }
    _inPass = NO;
    for (RDNA4Texture *t in _passAtts) {
        rdna4_cb_mark_texture_written(_cb, t);
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (root) {
            [root rdna4SetLastWriterWasGfxAttachment:YES];
            if (root->_layoutTracker.image == root->_img) {
                gm_dr_tracker_note_use(&root->_layoutTracker, root->_layout,
                                       [root rdna4IsDS] ? GM_LAYOUT_USE_DEPTH_STENCIL : GM_LAYOUT_USE_COLOR_ATT);
            }
        }
    }
    for (RDNA4Texture *t in _passWrittenTexs) {
        rdna4_cb_mark_texture_written(_cb, t);
    }
    BOOL didTransferResolve = NO;
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (_yInvColorMeta[i].active) {
            if (gm_exec_yinv_resolve(_vkCmd, _colorAttTex[i], _yInvColorDst[i], _yInvColorTmp[i],
                                     &_yInvColorMeta[i], _cb)) {
                didTransferResolve = YES;
            }
            _yInvColorDst[i] = nil;
            _yInvColorTmp[i] = nil;
            _yInvColorMeta[i].active = NO;
        }
        if (_lateColorMeta[i].active) {
            if (gm_exec_late_resolve(_vkCmd, _dev, _cb, _colorAttTex[i], _lateColorDst[i],
                                     &_lateColorMeta[i], _lateColorStore[i],
                                     VK_RESOLVE_MODE_NONE, _rtLayers)) {
                didTransferResolve = YES;
            }
            _lateColorDst[i] = nil;
            _lateColorMeta[i].active = NO;
        }
    }
    if (_yInvDepthMeta.active) {
        if (gm_exec_yinv_resolve(_vkCmd, _dsAttTex, _yInvDepthDst, _yInvDepthTmp, &_yInvDepthMeta, _cb)) {
            didTransferResolve = YES;
        }
        _yInvDepthDst = nil;
        _yInvDepthTmp = nil;
        _yInvDepthMeta.active = NO;
    }
    if (_lateDepthMeta.active) {
        if (gm_exec_late_resolve(_vkCmd, _dev, _cb, _dsAttTex, _lateDepthDst,
                                 &_lateDepthMeta, _lateDepthStore,
                                 _depthResolveMode, _rtLayers)) {
            didTransferResolve = YES;
        }
        _lateDepthDst = nil;
        _lateDepthMeta.active = NO;
    }
    if (_yInvStencilMeta.active) {
        if (gm_exec_yinv_resolve(_vkCmd, _dsAttTex, _yInvStencilDst, _yInvStencilTmp, &_yInvStencilMeta, _cb)) {
            didTransferResolve = YES;
        }
        _yInvStencilDst = nil;
        _yInvStencilTmp = nil;
        _yInvStencilMeta.active = NO;
    }
    if (_lateStencilMeta.active) {
        if (gm_exec_late_resolve(_vkCmd, _dev, _cb, _dsAttTex, _lateStencilDst,
                                 &_lateStencilMeta, _lateStencilStore,
                                 _stencilResolveMode, _rtLayers)) {
            didTransferResolve = YES;
        }
        _lateStencilDst = nil;
        _lateStencilMeta.active = NO;
    }
    [_passBoundTexs removeAllObjects];
    [_passWrittenTexs removeAllObjects];
    if ((_hasStorageWrite || _pendingFenceBarrier) && _vkCmd != VK_NULL_HANDLE) {
        _pendingFenceBarrier = NO;
        rdna4_full_barrier(_vkCmd);
    }
    [_cb rdna4NotePendingBarrier:(GARNET_SEG_DIRTY_GRAPHICS |
                                  (didTransferResolve ? GARNET_SEG_DIRTY_TRANSFER : 0u))];

    /* Resolve occlusion query results to _visBuf outside render pass with Metal Boolean
     * 0/1 clamping and multi-interval accumulation semantics via gm_occ_resolve(). */
    if (_occPool != VK_NULL_HANDLE && _visBuf && _occ && _occ->used_queries > 0u &&
        RDNA4R.coreDev.vk.cmd_copy_query_pool_results) {
        if (_visBuf->_ptr != NULL) {
            NSUInteger stgBytes = (NSUInteger)_occ->used_queries * sizeof(uint64_t);
            RDNA4Buffer *occStg = [[RDNA4Buffer alloc] initWithDevice:_dev length:stgBytes
                                                              options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                                bytes:NULL noCopy:NO readOnly:NO heap:nil];
            if (occStg && occStg->_buf != VK_NULL_HANDLE && occStg->_ptr != NULL) {
                [_cb rdna4Retain:occStg];
                RDNA4R.coreDev.vk.cmd_copy_query_pool_results(
                    _vkCmd, _occPool, 0u, _occ->used_queries,
                    [occStg vkBuffer], 0u, sizeof(uint64_t),
                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                rdna4_host_visibility_barrier(_vkCmd);
                gm_occ_t occSnap = *_occ;
                RDNA4Buffer *visTarget = _visBuf;
                BOOL visAcc = _visAccumulate;
                [_cb rdna4AddInternalCompletedHandler:^{
                    uint64_t *dstU64 = (uint64_t *)visTarget->_ptr;
                    size_t dstCount = (size_t)(visTarget->_len >> 3u);
                    if (!dstU64 || dstCount == 0u) return;
                    if (!visAcc) {
                        for (uint32_t i = 0u; i < occSnap.used_queries; ++i) {
                            size_t w = (size_t)(occSnap.slots[i].dst_offset >> 3u);
                            if (w < dstCount) dstU64[w] = 0ull;
                        }
                    }
                    gm_occ_resolve(&occSnap, (const uint64_t *)occStg->_ptr, dstU64, dstCount);
                }];
            }
        } else {
            for (uint32_t i = 0u; i < _occ->used_queries; ++i) {
                RDNA4R.coreDev.vk.cmd_copy_query_pool_results(
                    _vkCmd, _occPool, _occ->slots[i].query_idx, 1u,
                    [_visBuf vkBuffer], (VkDeviceSize)_occ->slots[i].dst_offset, 8u,
                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            }
        }
    }

    if (_nCsbEnd) {
        BOOL cbOk = (_cb && ![_cb rdna4Error] && _vkCmd != VK_NULL_HANDLE);
        for (uint32_t k = 0u; k < _nCsbEnd; ++k) {
            RDNA4CounterSampleBuffer *csb = _csbEnd[k];
            if (cbOk && csb && _csbEndV[k] != MTLCounterDontSample) {
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                    sampleIndex:_csbEndV[k] barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT
                                            who:"render-pass-end-vertex"];
            }
            if (cbOk && csb && _csbEndF[k] != MTLCounterDontSample) {
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                    sampleIndex:_csbEndF[k] barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                            who:"render-pass-end-fragment"];
            }
            _csbEnd[k] = nil;
        }
        _nCsbEnd = 0u;
    }
    [_cb rdna4ArgumentCheckpoint];
    [self rdna4ReleaseScratch];
    [self rdna4ReleasePassBuf];
    _ownedRes = nil;
    [super endEncoding];
}

@end
