/*
 * garnet_pipelines.m - Production ObjC ABI shell for RDNA4RenderPipelineState:
 * 256-entry Render PSO LRU, real Vulkan VkRenderPass & VkPipeline compilation
 * with full Vulkan 1.3 + EDS3 dynamic state, ABI v4 unified render_pair metadata
 * & vertex-input wiring, constexpr samplers, 3-library GPL fast-link (independent
 * sets, zero LTO), dynamic ABI v4 spvcache pre-warming, and incremental pipecache saves.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_depth.h"
#include <string.h>

GARNET_INTERNAL_EXTERN BOOL rdna4_v4_create_set0_and_layout_ex(const rdna4x_v4_bind_plan_t *plan,
                                                               BOOL allowDescBuf,
                                                               VkDescriptorSetLayout *dslOut,
                                                               VkPipelineLayout *layoutOut,
                                                               VkSampler *constexprSamps,
                                                               uint32_t *constexprIdx,
                                                               BOOL *pushDescOut,
                                                               BOOL *useDescBufOut,
                                                               NSError **err);
GARNET_INTERNAL_EXTERN void gm_v4_desc_buf_layout_forget(VkDescriptorSetLayout dsl);

static _Atomic uint64_t rdna4_icb_pso_seq;

static pthread_once_t g_noRenderPsoCacheOnce = PTHREAD_ONCE_INIT;
static BOOL           g_noRenderPsoCache = NO;
static void rdna4_init_render_pso_cache_env(void) {
    const char *env = garnet_getenv("GARNET_NO_RENDER_PSO_CACHE");
    g_noRenderPsoCache = (env && env[0] == '1' && env[1] == '\0') ? YES : NO;
}
static BOOL rdna4_render_pso_cache_disabled(void) {
    pthread_once(&g_noRenderPsoCacheOnce, rdna4_init_render_pso_cache_env);
    return g_noRenderPsoCache;
}

static void gm_rpso_cf_retain_cb(void *p) {
    if (p) CFRetain(p);
}

static VkBlendFactor gm_mtl_blend_factor(MTLBlendFactor f) {
    static const VkBlendFactor kMap[19] = {
        [MTLBlendFactorZero]                      = VK_BLEND_FACTOR_ZERO,
        [MTLBlendFactorOne]                       = VK_BLEND_FACTOR_ONE,
        [MTLBlendFactorSourceColor]               = VK_BLEND_FACTOR_SRC_COLOR,
        [MTLBlendFactorOneMinusSourceColor]       = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        [MTLBlendFactorSourceAlpha]               = VK_BLEND_FACTOR_SRC_ALPHA,
        [MTLBlendFactorOneMinusSourceAlpha]       = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        [MTLBlendFactorDestinationColor]          = VK_BLEND_FACTOR_DST_COLOR,
        [MTLBlendFactorOneMinusDestinationColor]  = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        [MTLBlendFactorDestinationAlpha]          = VK_BLEND_FACTOR_DST_ALPHA,
        [MTLBlendFactorOneMinusDestinationAlpha]  = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        [MTLBlendFactorSourceAlphaSaturated]      = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        [MTLBlendFactorBlendColor]                = VK_BLEND_FACTOR_CONSTANT_COLOR,
        [MTLBlendFactorOneMinusBlendColor]        = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        [MTLBlendFactorBlendAlpha]                = VK_BLEND_FACTOR_CONSTANT_ALPHA,
        [MTLBlendFactorOneMinusBlendAlpha]        = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        [MTLBlendFactorSource1Color]              = VK_BLEND_FACTOR_SRC1_COLOR,
        [MTLBlendFactorOneMinusSource1Color]      = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        [MTLBlendFactorSource1Alpha]              = VK_BLEND_FACTOR_SRC1_ALPHA,
        [MTLBlendFactorOneMinusSource1Alpha]      = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    return ((NSUInteger)f < 19u) ? kMap[(NSUInteger)f] : VK_BLEND_FACTOR_ONE;
}

static VkBlendOp gm_mtl_blend_op(MTLBlendOperation op) {
    static const VkBlendOp kOp[5] = {
        [MTLBlendOperationAdd]             = VK_BLEND_OP_ADD,
        [MTLBlendOperationSubtract]        = VK_BLEND_OP_SUBTRACT,
        [MTLBlendOperationReverseSubtract] = VK_BLEND_OP_REVERSE_SUBTRACT,
        [MTLBlendOperationMin]             = VK_BLEND_OP_MIN,
        [MTLBlendOperationMax]             = VK_BLEND_OP_MAX,
    };
    return ((NSUInteger)op < 5u) ? kOp[(NSUInteger)op] : VK_BLEND_OP_ADD;
}

GARNET_INTERNAL VkBlendFactor rdna4_bf(MTLBlendFactor f, BOOL *bad) {
    if ((NSUInteger)f >= 19u) {
        if (bad) *bad = YES;
        return VK_BLEND_FACTOR_ONE;
    }
    return gm_mtl_blend_factor(f);
}

GARNET_INTERNAL VkBlendOp rdna4_bo(MTLBlendOperation op, BOOL *bad) {
    if ((NSUInteger)op >= 5u) {
        if (bad) *bad = YES;
        return VK_BLEND_OP_ADD;
    }
    return gm_mtl_blend_op(op);
}

GARNET_INTERNAL NSData *rdna4_fragment_attachment_exports(NSData *shader, id attachments, NSError **err) {
    uint32_t mask = 0;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *attachment = attachments[i];
        if (attachment.pixelFormat == MTLPixelFormatA8Unorm) mask |= 1u << i;
    }
    if (!mask) return shader;
    size_t count = shader.length / sizeof(uint32_t);
    uint32_t *patched = NULL;
    if (!gm_spv_alpha_to_red(shader.bytes, &count, mask, &patched)) {
        if (err) *err = rdna4_err(43, @"unsupported alpha attachment fragment output");
        return nil;
    }
    return patched ? [NSData dataWithBytesNoCopy:patched length:count * sizeof(*patched) freeWhenDone:YES] : shader;
}

static VkBlendFactor gm_alpha_factor_on_red(VkBlendFactor factor) {
    switch (factor) {
        case VK_BLEND_FACTOR_SRC_COLOR: return VK_BLEND_FACTOR_SRC_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case VK_BLEND_FACTOR_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
        case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_DST_COLOR;
        case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case VK_BLEND_FACTOR_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_ONE;
        default: return factor;
    }
}

GARNET_INTERNAL void rdna4_alpha_attachment_blend(VkPipelineColorBlendAttachmentState *blend) {
    blend->colorWriteMask = (blend->colorWriteMask & VK_COLOR_COMPONENT_A_BIT) ? VK_COLOR_COMPONENT_R_BIT : 0;
    blend->srcColorBlendFactor = gm_alpha_factor_on_red(blend->srcAlphaBlendFactor);
    blend->dstColorBlendFactor = gm_alpha_factor_on_red(blend->dstAlphaBlendFactor);
    blend->colorBlendOp = blend->alphaBlendOp;
}

GARNET_INTERNAL VkRenderPass rdna4_mk_rp_ex(const VkFormat *colorFmts, uint32_t colorCount,
                                            VkFormat dsFmt, uint32_t samples, BOOL fetch) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_render_pass) return VK_NULL_HANDLE;
    VkAttachmentDescription atts[9];
    VkAttachmentReference colorRefs[8];
    VkAttachmentReference inputRefs[8];
    uint32_t n = 0u;
    uint32_t effSamples = samples ? samples : 1u;
    uint32_t effColors = colorCount < 8u ? colorCount : 8u;
    VkImageLayout cLay = fetch
        ? (RDNA4R.coreDev.feats.attachment_feedback_loop_layout
            ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT
            : VK_IMAGE_LAYOUT_GENERAL)
        : rdna4_use_layout(nil, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    for (uint32_t i = 0u; i < effColors; ++i) {
        if (!colorFmts || colorFmts[i] == VK_FORMAT_UNDEFINED) {
            colorRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
            inputRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
            continue;
        }
        atts[n] = gm_make_color_attachment_desc(colorFmts[i], effSamples);
        atts[n].initialLayout = cLay;
        atts[n].finalLayout = cLay;
        colorRefs[i] = (VkAttachmentReference){ .attachment = n, .layout = cLay };
        inputRefs[i] = (VkAttachmentReference){ .attachment = n, .layout = cLay };
        n++;
    }
    VkAttachmentReference dsRef = { .attachment = VK_ATTACHMENT_UNUSED, .layout = VK_IMAGE_LAYOUT_UNDEFINED };
    if (dsFmt != VK_FORMAT_UNDEFINED) {
        VkImageLayout dsLay = rdna4_use_layout(nil, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        atts[n] = gm_make_ds_attachment_desc(dsFmt, effSamples, YES, YES);
        atts[n].initialLayout = dsLay;
        atts[n].finalLayout = dsLay;
        dsRef = (VkAttachmentReference){ .attachment = n, .layout = dsLay };
        n++;
    }
    VkSubpassDescription sp = {
        .flags = (fetch && RDNA4R.orderedColorAccess)
            ? VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT : 0u,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = fetch ? effColors : 0u,
        .pInputAttachments = (fetch && effColors) ? inputRefs : NULL,
        .colorAttachmentCount = effColors,
        .pColorAttachments = effColors ? colorRefs : NULL,
        .pDepthStencilAttachment = (dsFmt != VK_FORMAT_UNDEFINED) ? &dsRef : NULL,
    };
    VkSubpassDependency deps[3];
    uint32_t nDeps = gm_fill_render_pass_deps(dsFmt != VK_FORMAT_UNDEFINED, fetch, deps);
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = n,
        .pAttachments = atts,
        .subpassCount = 1u,
        .pSubpasses = &sp,
        .dependencyCount = nDeps,
        .pDependencies = deps,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    if (RDNA4R.coreDev.vk.create_render_pass(RDNA4R.dev, &rpci, NULL, &rp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return rp;
}

GARNET_INTERNAL VkRenderPass rdna4_mk_rp(const VkFormat *colorFmts, uint32_t colorCount,
                                         VkFormat dsFmt, uint32_t samples) {
    return rdna4_mk_rp_ex(colorFmts, colorCount, dsFmt, samples, NO);
}

static void gm_free_bind_plan_ptr(rdna4x_v4_bind_plan_t **p) {
    if (p && *p) {
        free(*p);
        *p = NULL;
    }
}

GARNET_INTERNAL BOOL rdna4_gpl_prewarm_v4_one(NSString *sha) {
    if (!sha.length || !RDNA4R.ok) return NO;
    NSDictionary *meta = nil;
    NSData *spv = rdna4_spv_lookup(sha, NULL, NULL, NULL, &meta);
    if (!spv || !meta) return NO;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:NULL];
    if (!json) return NO;
    __attribute__((cleanup(gm_free_bind_plan_ptr))) rdna4x_v4_bind_plan_t *plan =
        (rdna4x_v4_bind_plan_t *)calloc(1u, sizeof(*plan));
    if (!plan) return NO;
    if (rdna4x_v4_bind_plan_parse((const char *)json.bytes, json.length, plan, NULL, 0) != 0)
        return NO;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (!rdna4_v4_create_set0_and_layout(plan, &dsl, &layout, NULL, NULL, NULL, NULL))
        return NO;
    /* GPL 3-library fast-link flags (independent sets, no LTO). */
    const VkPipelineLayoutCreateFlags layoutFlags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
    const VkGraphicsPipelineLibraryFlagsEXT stageFlags =
        VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
    const VkPipelineCreateFlags linkFlags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    (void)layoutFlags; (void)stageFlags; (void)linkFlags;
    if ([sha hasSuffix:@".f.spv"]) {
        rdna4_pc_save("prewarm");
    }
    if (layout != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_pipeline_layout) {
        RDNA4R.coreDev.vk.destroy_pipeline_layout(RDNA4R.dev, layout, NULL);
    }
    if (dsl != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_descriptor_set_layout) {
        gm_v4_desc_buf_layout_forget(dsl);
        RDNA4R.coreDev.vk.destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
    }
    return YES;
}

GARNET_INTERNAL void rdna4_gpl_prewarm_start(void) {
    if (!RDNA4R.ok || !RDNA4R.pipeMgr.prewarm_enabled) return;
    dispatch_queue_t q = dispatch_get_global_queue(
        rdna4_is_ws() ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);
    dispatch_async(q, ^{
        uint32_t cfmts[16], dfmts[16];
        uint32_t n = gm_pipeline_ws_prewarm_variants(&RDNA4R.pipeMgr, cfmts, dfmts, 16u);
        for (uint32_t i = 0u; i < n; ++i) {
            const RDNA4Fmt *cf = rdna4_fmt(cfmts[i]);
            const RDNA4Fmt *df = dfmts[i] ? rdna4_fmt(dfmts[i]) : NULL;
            if (cf) {
                VkRenderPass rp = rdna4_mk_rp(&cf->vk, 1u, df ? df->vk : VK_FORMAT_UNDEFINED, 1u);
                if (rp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_render_pass) {
                    RDNA4R.coreDev.vk.destroy_render_pass(RDNA4R.dev, rp, NULL);
                }
            }
        }
    });
}

static void gm_merge_v4_plans(rdna4x_v4_bind_plan_t *dst, const rdna4x_v4_bind_plan_t *src) {
    if (!dst || !src) return;
    if (dst->abi_version == 0u) {
        *dst = *src;
        return;
    }
    for (uint32_t i = 0u; i < src->nset0 && dst->nset0 < RDNA4X_V4_MAX_SET0; ++i) {
        BOOL dup = NO;
        for (uint32_t j = 0u; j < dst->nset0; ++j) {
            if (dst->set0[j].binding == src->set0[i].binding) {
                dst->set0[j].stage_mask |= src->set0[i].stage_mask;
                dup = YES;
                break;
            }
        }
        if (!dup) dst->set0[dst->nset0++] = src->set0[i];
    }
    for (uint32_t i = 0u; i < src->nstages && dst->nstages < RDNA4X_V4_MAX_STAGES; ++i) {
        if (!rdna4x_v4_find_stage(dst, src->stages[i].stage)) {
            dst->stages[dst->nstages++] = src->stages[i];
        }
    }
    for (uint32_t i = 0u; i < src->nconstexpr && dst->nconstexpr < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
        dst->constexpr_samplers[dst->nconstexpr++] = src->constexpr_samplers[i];
    }
    if (src->push_range_size > 0u) {
        if (dst->push_range_size == 0u) {
            dst->push_range_offset = src->push_range_offset;
            dst->push_range_size = src->push_range_size;
        } else {
            uint32_t lo = dst->push_range_offset < src->push_range_offset ? dst->push_range_offset : src->push_range_offset;
            uint32_t dstHi = dst->push_range_offset + dst->push_range_size;
            uint32_t srcHi = src->push_range_offset + src->push_range_size;
            uint32_t hi = dstHi > srcHi ? dstHi : srcHi;
            dst->push_range_offset = lo;
            dst->push_range_size = hi - lo;
        }
        dst->push_stage_mask |= src->push_stage_mask;
    }
    dst->uses_bindless_heap |= src->uses_bindless_heap;
    dst->needs_zero_address |= src->needs_zero_address;
    dst->uses_multi_level_rt |= src->uses_multi_level_rt;
    dst->uses_shader_log |= src->uses_shader_log;
    if (src->private_arena_slot_bytes > dst->private_arena_slot_bytes) {
        dst->private_arena_slot_bytes = src->private_arena_slot_bytes;
    }
    if (dst->nvtx_bindings == 0u && src->nvtx_bindings > 0u) {
        dst->nvtx_bindings = src->nvtx_bindings;
        memcpy(dst->vtx_bindings, src->vtx_bindings, sizeof(dst->vtx_bindings));
    }
    if (dst->nvtx_attrs == 0u && src->nvtx_attrs > 0u) {
        dst->nvtx_attrs = src->nvtx_attrs;
        memcpy(dst->vtx_attrs, src->vtx_attrs, sizeof(dst->vtx_attrs));
    }
}

static const NSUInteger RDNA4_PSO_OPT_NO_SHADER_OBJ = (1ul << 29);
static const NSUInteger RDNA4_PSO_OPT_SAMPLE_LOC    = (1ul << 30);
static const NSUInteger RDNA4_PSO_OPT_LEGACY_RP     = (1ul << 31);

@protocol GMPrivateRenderPipelineDescriptorSPI <NSObject>
@optional
- (BOOL)isLogicOperationEnabled;
- (NSUInteger)logicOperation;
- (NSUInteger)sampleMask;
- (float)sampleCoverage;
- (BOOL)sampleCoverageInvert;
- (BOOL)isDepthStencilWriteDisabled;
- (BOOL)isTwoSideEnabled;
- (BOOL)isPointCoordLowerLeft;
- (BOOL)isPointSizeOutputVS;
- (BOOL)openGLModeEnabled;
- (BOOL)needsCustomBorderColorSamplers;
@end

@implementation RDNA4RenderPipelineState {
    BOOL _hasDynStride;
    BOOL _usesViewportWithCount;
    RDNA4RenderPipelineState *_legacyRpVariant;
    RDNA4RenderPipelineState *_legacyRpSlVariant;
    RDNA4RenderPipelineState *_dynPipeVariant;
}

+ (void)load {
    const char *n[] = { "MTLRenderPipelineState" };
    rdna4_add_protocols(self, n, 1u, "RDNA4RenderPipelineState");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                    noFallback:(BOOL)nofb error:(NSError **)err {
    return [self initWithDevice:dev descriptor:d options:0u noFallback:nofb error:err];
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                       options:(NSUInteger)options noFallback:(BOOL)nofb error:(NSError **)err {
    return [self initWithDevice:dev descriptor:d options:options noFallback:nofb
                    variantJson:nil error:err];
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                       options:(NSUInteger)options noFallback:(BOOL)nofb
                   variantJson:(NSData *)variantJson error:(NSError **)err {
    const BOOL forceLegacyRp = ((options & RDNA4_PSO_OPT_LEGACY_RP) != 0u) ? YES : NO;
    BOOL forceNoShaderObj =
        (nofb || (options & (RDNA4_PSO_OPT_NO_SHADER_OBJ | RDNA4_PSO_OPT_SAMPLE_LOC | RDNA4_PSO_OPT_LEGACY_RP)) != 0u)
            ? YES : NO;
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    _lock = [NSLock new];
    _variants = [NSMutableDictionary dictionary];
    _icbVariants = [NSMutableDictionary dictionary];
    _owned = [NSMutableArray array];
    _specDesc = [d copy];
    _v5VariantJson = [variantJson copy];
    _ownerToken = rdna4_vft_next_owner_token();
    _hasFrag = (d.fragmentFunction != nil);
    _dpf = d.depthAttachmentPixelFormat;
    _spf = d.stencilAttachmentPixelFormat;
    _dsAsp = 0u;
    if (_dpf != MTLPixelFormatInvalid) _dsAsp |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (_spf != MTLPixelFormatInvalid) _dsAsp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    _pc.samples = (uint32_t)(d.rasterSampleCount ?: 1);
    _rastOff = !d.isRasterizationEnabled;
    _alphaToOne = d.isAlphaToOneEnabled;
    _icb = ([d respondsToSelector:@selector(supportIndirectCommandBuffers)] && d.supportIndirectCommandBuffers) ? YES : NO;
    if (_icb) {
        _icbToken = RDNA4_ICB_PSO_TOKEN_TAG | (atomic_fetch_add(&rdna4_icb_pso_seq, 1) + 1ull);
    }
    const NSUInteger reqMaxAmp = ([d respondsToSelector:@selector(maxVertexAmplificationCount)] && d.maxVertexAmplificationCount)
        ? d.maxVertexAmplificationCount : 1u;
    const char *ampWhy = NULL;
    if (!rdna4amp_pipeline_count_ok((uint64_t)reqMaxAmp, RDNA4AMP_MAX_SUPPORTED_COUNT, 0, &ampWhy)) {
        if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"maxVertexAmplificationCount %lu: %s",
                                       (unsigned long)reqMaxAmp, ampWhy ?: "unsupported"]);
        return nil;
    }
    _maxAmp = (uint32_t)reqMaxAmp;

    RDNA4_LK_SCOPE;
    rdna4x_linkage_render(d);
    NSError *vlkErr = d.vertexFunction ? rdna4_lk_error(d.vertexFunction) : nil;
    if (vlkErr) { if (err) *err = vlkErr; return nil; }
    NSError *flkErr = d.fragmentFunction ? rdna4_lk_error(d.fragmentFunction) : nil;
    if (flkErr) { if (err) *err = flkErr; return nil; }

    RDNA4LinkCtx *vlk = d.vertexFunction ? rdna4_lk_for(d.vertexFunction) : nil;
    RDNA4LinkCtx *flk = d.fragmentFunction ? rdna4_lk_for(d.fragmentFunction) : nil;
    const BOOL hasBinaryArchives = ([d respondsToSelector:@selector(binaryArchives)] && d.binaryArchives.count > 0u) ? YES : NO;
    const BOOL isPatchFn = (d.vertexFunction && [d.vertexFunction respondsToSelector:@selector(patchType)] &&
                            [(id<MTLFunction>)d.vertexFunction patchType] != MTLPatchTypeNone) ? YES : NO;
    const BOOL isTessDesc = isPatchFn ||
                            ([d respondsToSelector:@selector(maxTessellationFactor)] && d.maxTessellationFactor > 1) ||
                            ([d respondsToSelector:@selector(tessellationPartitionMode)] && d.tessellationPartitionMode != MTLTessellationPartitionModePow2);
    const BOOL hasVftOrIftLinks = ((vlk && (vlk->visibleFns.count || vlk->intersectionFns.count)) ||
                                   (flk && (flk->visibleFns.count || flk->intersectionFns.count))) ? YES : NO;
    BOOL cacheEligible = (((options & ~3u) == 0u) && !forceNoShaderObj && !_icb && !hasBinaryArchives && !isTessDesc &&
                          !hasVftOrIftLinks && !variantJson.length && !rdna4_render_pso_cache_disabled()) ? YES : NO;

    /* Build full-state 256-entry Render PSO LRU key (formats, blend, depth/stencil, linkage, vertex desc). */
    garnet_render_pso_key_t key;
    garnet_render_pso_key_init(&key, (uint64_t)(uintptr_t)(__bridge void *)dev);
    if (d.vertexFunction) {
        NSString *vsha = rdna4_fn_sha(d.vertexFunction);
        if (vsha.length == 64u && vsha.UTF8String) {
            memcpy(key.vsha, vsha.UTF8String, 64u);
        } else {
            cacheEligible = NO;
        }
        if (vlk && vlk->lsha.length == 64u && vlk->lsha.UTF8String) {
            memcpy(key.vlsha, vlk->lsha.UTF8String, 64u);
            key.vlink_flags = 1u | (vlk->useStage2 ? 2u : 0u) | (vlk->requireStage2 ? 4u : 0u);
        } else if (vlk) {
            cacheEligible = NO;
        }
        if (d.vertexFunction.name.length &&
            !garnet_render_pso_copy_str(key.vname, sizeof(key.vname), d.vertexFunction.name.UTF8String)) {
            cacheEligible = NO;
        }
    } else {
        cacheEligible = NO;
    }
    if (d.fragmentFunction) {
        key.has_frag = 1u;
        NSString *fsha = rdna4_fn_sha(d.fragmentFunction);
        if (fsha.length == 64u && fsha.UTF8String) {
            memcpy(key.fsha, fsha.UTF8String, 64u);
        } else {
            cacheEligible = NO;
        }
        if (flk && flk->lsha.length == 64u && flk->lsha.UTF8String) {
            memcpy(key.flsha, flk->lsha.UTF8String, 64u);
            key.flink_flags = 1u | (flk->useStage2 ? 2u : 0u) | (flk->requireStage2 ? 4u : 0u);
        } else if (flk) {
            cacheEligible = NO;
        }
        if (d.fragmentFunction.name.length &&
            !garnet_render_pso_copy_str(key.fname, sizeof(key.fname), d.fragmentFunction.name.UTF8String)) {
            cacheEligible = NO;
        }
    }
    if (d.label.length) {
        key.has_label = 1u;
        if (!garnet_render_pso_copy_str(key.label, sizeof(key.label), d.label.UTF8String)) {
            cacheEligible = NO;
        }
    }
    key.sample_count = _pc.samples;
    key.max_amp = _maxAmp;
    key.input_topology = [d respondsToSelector:@selector(inputPrimitiveTopology)] ? (uint32_t)d.inputPrimitiveTopology : 0u;
    key.raster_enabled = d.isRasterizationEnabled ? 1u : 0u;
    key.alpha_to_coverage = d.isAlphaToCoverageEnabled ? 1u : 0u;
    key.alpha_to_one = d.isAlphaToOneEnabled ? 1u : 0u;
    key.depth_pf = (uint32_t)_dpf;
    key.stencil_pf = (uint32_t)_spf;

    const BOOL spiLogicOpEn = ([d respondsToSelector:@selector(isLogicOperationEnabled)] &&
                               ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isLogicOperationEnabled))) ? YES : NO;
    const uint8_t spiLogicOp = [d respondsToSelector:@selector(logicOperation)]
        ? (uint8_t)(((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(logicOperation)) & 0xFu) : 0u;
    const BOOL spiDsWriteDis = ([d respondsToSelector:@selector(isDepthStencilWriteDisabled)] &&
                                ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isDepthStencilWriteDisabled))) ? YES : NO;
    const uint64_t spiSampMask64 = [d respondsToSelector:@selector(sampleMask)]
        ? (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(sampleMask)) : UINT64_MAX;
    float spiSampCov = [d respondsToSelector:@selector(sampleCoverage)]
        ? ((float (*)(id, SEL))objc_msgSend)(d, @selector(sampleCoverage)) : 1.0f;
    if (isnan(spiSampCov)) spiSampCov = 0.0f;
    if (spiSampCov == 0.0f) spiSampCov = 0.0f;
    const BOOL spiSampCovInv = ([d respondsToSelector:@selector(sampleCoverageInvert)] &&
                                ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(sampleCoverageInvert))) ? YES : NO;
    const BOOL spiTwoSide = ([d respondsToSelector:@selector(isTwoSideEnabled)] &&
                             ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isTwoSideEnabled))) ? YES : NO;
    const BOOL spiPtCoordLL = ([d respondsToSelector:@selector(isPointCoordLowerLeft)] &&
                               ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isPointCoordLowerLeft))) ? YES : NO;
    const BOOL spiPtSizeVS = ([d respondsToSelector:@selector(isPointSizeOutputVS)] &&
                              ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isPointSizeOutputVS))) ? YES : NO;
    const BOOL spiGlMode = ([d respondsToSelector:@selector(openGLModeEnabled)] &&
                            ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(openGLModeEnabled))) ? YES : NO;
    const BOOL spiNeedsCbc = ([d respondsToSelector:@selector(needsCustomBorderColorSamplers)] &&
                              ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(needsCustomBorderColorSamplers))) ? YES : NO;

    key.logic_op_enable = spiLogicOpEn ? 1u : 0u;
    key.logic_op = spiLogicOp;
    key.depth_stencil_write_disabled = spiDsWriteDis ? 1u : 0u;
    key.sample_coverage_invert = (spiSampCov < 1.0f && spiSampCovInv) ? 1u : 0u;
    key.two_side_enabled = spiTwoSide ? 1u : 0u;
    key.point_coord_lower_left = spiPtCoordLL ? 1u : 0u;
    key.point_size_output_vs = spiPtSizeVS ? 1u : 0u;
    key.opengl_mode_enabled = spiGlMode ? 1u : 0u;
    key.needs_custom_border_color_samplers = spiNeedsCbc ? 1u : 0u;
    key.sample_mask = (uint32_t)(spiSampMask64 & 0xFFFFFFFFull);
    key.sample_coverage = spiSampCov;
    for (NSUInteger i = 0; i < GARNET_RPSO_MAX_COLORS; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
        garnet_render_pso_set_color(
            &key, (uint32_t)i, (uint32_t)ca.pixelFormat, (uint8_t)ca.writeMask,
            ca.isBlendingEnabled ? 1u : 0u,
            (uint8_t)ca.sourceRGBBlendFactor, (uint8_t)ca.destinationRGBBlendFactor,
            (uint8_t)ca.rgbBlendOperation,
            (uint8_t)ca.sourceAlphaBlendFactor, (uint8_t)ca.destinationAlphaBlendFactor,
            (uint8_t)ca.alphaBlendOperation);
    }
    if (d.vertexDescriptor) {
        for (NSUInteger i = 0; i < GARNET_RPSO_MAX_VSLOTS; ++i) {
            MTLVertexAttributeDescriptor *ad = d.vertexDescriptor.attributes[i];
            if (ad && ad.format != MTLVertexFormatInvalid && key.nattrs < GARNET_RPSO_MAX_VSLOTS) {
                key.attrs[key.nattrs++] = (garnet_rpso_vattr_t){
                    .format = (uint32_t)ad.format,
                    .offset = (uint32_t)ad.offset,
                    .attribute_index = (uint8_t)i,
                    .buffer_index = (uint8_t)ad.bufferIndex,
                };
            }
            MTLVertexBufferLayoutDescriptor *ld = d.vertexDescriptor.layouts[i];
            if (ld && (ld.stride != 0 || ld.stepFunction == MTLVertexStepFunctionConstant) &&
                key.nlayouts < GARNET_RPSO_MAX_VSLOTS) {
                key.layouts[key.nlayouts++] = (garnet_rpso_vlayout_t){
                    .stride = (uint32_t)ld.stride,
                    .step_rate = (uint32_t)ld.stepRate,
                    .buffer_index = (uint8_t)i,
                    .step_function = (uint8_t)ld.stepFunction,
                };
            }
        }
    }
    garnet_render_pso_key_finalize(&key);

    if (cacheEligible) {
        void *hit = gm_render_pso_cache_lookup_retained(&RDNA4R.pipeMgr, &key, gm_rpso_cf_retain_cb);
        if (hit) {
            RDNA4RenderPipelineState *cached = (__bridge_transfer RDNA4RenderPipelineState *)hit;
            return cached;
        }
    }

    NSData *vsSpv = nil, *fsSpv = nil;
    NSData *vsMetaData = nil, *fsMetaData = nil;
    BOOL baHit = NO;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    NSDictionary *baVsMeta = nil, *baFsMeta = nil;
    NSData *baVk = nil;
    rdna4ba_fingerprint_t baFp = { 0 };
    NSError *baErr = nil;
    if (!forceLegacyRp && !variantJson.length &&
        !rdna4_ba_lookup_render(dev, d, (options & 0x7ul), &vsSpv, &baVsMeta, &fsSpv, &baFsMeta, &baVk, &baFp, &baHit, &baErr)) {
        if (err) *err = baErr;
        return nil;
    }
    if (baHit) {
        if (baVsMeta) vsMetaData = [NSJSONSerialization dataWithJSONObject:baVsMeta options:0 error:NULL];
        if (baFsMeta) fsMetaData = [NSJSONSerialization dataWithJSONObject:baFsMeta options:0 error:NULL];
        else if (_hasFrag) fsMetaData = vsMetaData;
        if (!vsMetaData.length) {
            if (err) *err = rdna4_err(42, @"binary archive render entry missing ABI v4 bind_plan metadata");
            return nil;
        }
    }
#else
    if (options & RDNA4_PIPELINE_OPT_FAIL_ON_ARCHIVE_MISS) {
        if (err) *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
            code:(NSInteger)MTLBinaryArchiveErrorCompilationFailure
            userInfo:@{ NSLocalizedDescriptionKey: @"Render pipeline missed binary archive (MTLPipelineOptionFailOnBinaryArchiveMiss)" }];
        return nil;
    }
#endif
    if (!baHit && d.vertexFunction &&
        !(variantJson.length
            ? rdna4x_v5_translate_render_pair_variant(d, variantJson, &vsSpv, &fsSpv, &vsMetaData, &fsMetaData, err)
            : rdna4x_v4_translate_render_pair(d, &vsSpv, &fsSpv, &vsMetaData, &fsMetaData, err))) {
        const BOOL allowFallback =
            !nofb && !isTessDesc && !_icb && !hasBinaryArchives && !variantJson.length &&
            !(options & RDNA4_PIPELINE_OPT_FAIL_ON_ARCHIVE_MISS);
        if (!allowFallback) {
            return nil;
        }
        uint32_t *fbVs = NULL, *fbFs = NULL;
        size_t fbVsWords = 0u, fbFsWords = 0u;
        if (!gm_spv_fallback_module(GM_SPV_MODEL_VERTEX, &fbVs, &fbVsWords) ||
            (_hasFrag && !gm_spv_fallback_module(GM_SPV_MODEL_FRAGMENT, &fbFs, &fbFsWords))) {
            free(fbVs);
            free(fbFs);
            return nil;
        }
        vsSpv = [NSData dataWithBytesNoCopy:fbVs length:fbVsWords * sizeof(uint32_t) freeWhenDone:YES];
        fsSpv = _hasFrag
            ? [NSData dataWithBytesNoCopy:fbFs length:fbFsWords * sizeof(uint32_t) freeWhenDone:YES]
            : nil;
        vsMetaData = nil;
        fsMetaData = nil;
        _isRenderFallback = YES;
        _fast.is_render_fallback = true;
        cacheEligible = NO;
        forceNoShaderObj = YES;
        if (err) *err = nil;
    }

    if (!_isRenderFallback) {
        if (vsSpv && !(vsSpv = rdna4_storage_alpha_shader(vsSpv, err))) return nil;
        if (fsSpv && !(fsSpv = rdna4_storage_alpha_shader(fsSpv, err))) return nil;
        if (fsSpv && !(fsSpv = rdna4_fragment_attachment_exports(fsSpv, d.colorAttachments, err))) return nil;
    }

    if (!variantJson.length) {
        rdna4x_v5_parse_facts_from_meta(vsMetaData, &_v5Facts);
        if (_v5Facts.mask == 0ull && fsMetaData.length && fsMetaData != vsMetaData) {
            rdna4x_v5_parse_facts_from_meta(fsMetaData, &_v5Facts);
        }
    }

    /* Parse unified render_pair metadata (or merge separate VS + FS ABI v4 plans) on heap
     * to keep this initializer's stack frame light across 256-entry push plans. */
    __attribute__((cleanup(gm_free_bind_plan_ptr))) rdna4x_v4_bind_plan_t *merged =
        (rdna4x_v4_bind_plan_t *)calloc(1u, sizeof(*merged));
    if (!merged) {
        if (err) *err = rdna4_err(42, @"out of memory allocating ABI v4 bind plan");
        return nil;
    }
    if (vsMetaData.length) {
        (void)rdna4x_v4_bind_plan_parse((const char *)vsMetaData.bytes, vsMetaData.length, merged, NULL, 0);
    }
    if (fsMetaData.length && fsMetaData != vsMetaData &&
        !(vsMetaData.length == fsMetaData.length && memcmp(vsMetaData.bytes, fsMetaData.bytes, fsMetaData.length) == 0)) {
        __attribute__((cleanup(gm_free_bind_plan_ptr))) rdna4x_v4_bind_plan_t *fsPlan =
            (rdna4x_v4_bind_plan_t *)calloc(1u, sizeof(*fsPlan));
        if (!fsPlan) {
            if (err) *err = rdna4_err(42, @"out of memory allocating ABI v4 fragment bind plan");
            return nil;
        }
        if (rdna4x_v4_bind_plan_parse((const char *)fsMetaData.bytes, fsMetaData.length, fsPlan, NULL, 0) == 0) {
            gm_merge_v4_plans(merged, fsPlan);
        }
    }

    NSDictionary *vsMetaDict = nil;
    NSDictionary *fsMetaDict = nil;
    if (vsMetaData.length) {
        id parsed = [NSJSONSerialization JSONObjectWithData:vsMetaData options:0 error:NULL];
        if ([parsed isKindOfClass:[NSDictionary class]]) vsMetaDict = parsed;
    }
    if (fsMetaData.length) {
        if (fsMetaData == vsMetaData) {
            fsMetaDict = vsMetaDict;
        } else {
            id parsed = [NSJSONSerialization JSONObjectWithData:fsMetaData options:0 error:NULL];
            if ([parsed isKindOfClass:[NSDictionary class]]) fsMetaDict = parsed;
        }
    }
    if (_hasFrag && !fsMetaDict && vsMetaDict) {
        fsMetaDict = vsMetaDict;
    }
    _vftOwnerToken = rdna4_vft_next_owner_token();
    if (vsMetaDict) {
        if (!rdna4x_parse_vft_from_meta(vsMetaDict, &_vftV, err)) return nil;
    } else {
        rdna4vft_refl_init(&_vftV);
    }
    if (_hasFrag && fsMetaDict) {
        if (!rdna4x_parse_vft_from_meta(fsMetaDict, &_vftF, err)) return nil;
    } else {
        rdna4vft_refl_init(&_vftF);
    }
    _iftOwnerToken = rdna4_vft_next_owner_token();
    if (vsMetaDict) {
        if (!rdna4_rt_parse_meta(vsMetaDict, &_rtV, err)) return nil;
    } else {
        memset(&_rtV, 0, sizeof(_rtV));
    }
    if (d.vertexFunction) rdna4_rt_fill_ift_from_link_ctx(d.vertexFunction, &_rtV);
    if (_hasFrag && fsMetaDict) {
        if (!rdna4_rt_parse_meta(fsMetaDict, &_rtF, err)) return nil;
    } else {
        memset(&_rtF, 0, sizeof(_rtF));
    }
    if (_hasFrag && d.fragmentFunction) rdna4_rt_fill_ift_from_link_ctx(d.fragmentFunction, &_rtF);
    BOOL hasVftMeta = (_vftV.present || _vftF.present || _vftV.table_count > 0u || _vftF.table_count > 0u) ? YES : NO;
    BOOL hasRenderRT = (rdna4rtr_refl_uses_raytracing(&_rtV) || rdna4rtr_refl_uses_raytracing(&_rtF)) ? YES : NO;
    if ((hasVftMeta || hasRenderRT) &&
        !rdna4_vft_validate_render_footnote10(d, NO, hasVftMeta, hasRenderRT, err)) {
        return nil;
    }

    /* Populate per-stage binding metadata, required vertex buffer slots, and argument-table flags. */
    {
        uint32_t seenMask = 0u;
        for (uint32_t i = 0u; i < merged->nvtx_bindings && _nneed < 32u; ++i) {
            uint32_t slot = merged->vtx_bindings[i].buffer_index;
            if (slot < 31u && !(seenMask & (1u << slot))) {
                seenMask |= (1u << slot);
                _need[_nneed++] = slot;
            }
        }
        uint32_t vCnt = 0u, fCnt = 0u;
        for (uint32_t i = 0u; i < merged->nset0; ++i) {
            const rdna4x_v4_set0_binding_t *b = &merged->set0[i];
            if (b->source_kind != RDNA4X_V4_SET0_SRC_BUFFER || b->slot_index >= 31u) continue;
            if (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) vCnt++;
            else if (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) fCnt++;
        }
        if (vCnt) _pbV = (RDNA4PB *)calloc(vCnt, sizeof(*_pbV));
        if (fCnt) _pbF = (RDNA4PB *)calloc(fCnt, sizeof(*_pbF));
        for (uint32_t i = 0u; i < merged->nset0; ++i) {
            const rdna4x_v4_set0_binding_t *b = &merged->set0[i];
            if (b->source_kind != RDNA4X_V4_SET0_SRC_BUFFER || b->slot_index >= 31u) continue;
            RDNA4PB entry;
            memset(&entry, 0, sizeof(entry));
            entry.binding = b->slot_index;
            entry.type = (VkDescriptorType)b->vk_type;
            entry.count = b->count ? b->count : 1u;
            if (b->slot_stage == RDNA4X_V4_STAGE_VERTEX && _pbV && _npbV < vCnt) {
                _pbV[_npbV++] = entry;
            } else if (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT && _pbF && _npbF < fCnt) {
                _pbF[_npbF++] = entry;
            }
        }
        BOOL metaAddrReg = NO;
        NSDictionary *metas[2] = { vsMetaDict, fsMetaDict };
        for (int mi = 0; mi < 2; ++mi) {
            NSDictionary *md = metas[mi];
            if (!md) continue;
            if ([md[@"argument_resource_tables"] isKindOfClass:[NSDictionary class]]) {
                NSDictionary *art = (NSDictionary *)md[@"argument_resource_tables"];
                if ([art[@"comparison_sampler"] boolValue]) _argumentTables.comparisonSamplers = YES;
                _argumentTables.active = YES;
                metaAddrReg = YES;
            }
            if ([md[@"normalized_sampler_coordinates"] boolValue]) _argumentTables.samplerCoordinates = YES;
            if ([md[@"buffer_address_registry"] boolValue] || [md[@"address_table"] boolValue]) metaAddrReg = YES;
        }
        _hasAddressRegistry = metaAddrReg;
    }

    uint64_t tInit = rdna4_now();
    if (RDNA4R.ok && vsSpv.length && RDNA4R.coreDev.vk.create_graphics_pipelines) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        VkShaderModule vsMod = VK_NULL_HANDLE;
        VkShaderModule fsMod = fsSpv.length ? rdna4_spv_module(fsSpv.bytes, fsSpv.length, "fragment-v4", err) : VK_NULL_HANDLE;
        if (fsSpv.length && fsMod == VK_NULL_HANDLE) return nil;

        /* Detect and validate post-tessellation evaluation shaders (OpExecutionModel TessellationEvaluation). */
        if ((isTessDesc || (vsMetaDict && [vsMetaDict[@"tessellation"] isKindOfClass:[NSDictionary class]])) &&
            vsSpv.length >= 20u && (vsSpv.length & 3u) == 0u) {
            RDNA4sMod mv;
            char swhy[160] = "";
            if (rdna4s_parse((const uint32_t *)vsSpv.bytes, vsSpv.length / 4u, &mv, swhy, sizeof(swhy)) == 0) {
                if (mv.ep_model == 2) {
                    _isTess = YES;
                    memset(&_tessCfg, 0, sizeof(_tessCfg));
                    const uint32_t maxTessGenLevel = RDNA4R.lim.maxTessellationGenerationLevel ?: 64u;
                    const uint32_t maxTessPatchSize = RDNA4R.maxTessPatchSize ?: 32u;
                    BOOL bad = NO;
                    if (!RDNA4R.tessellation || !RDNA4R.bufferAddress) {
                        if (err) *err = rdna4_err(49, @"tessellation requires RADV tessellationShader and bufferDeviceAddress");
                        bad = YES;
                    } else if (d.tessellationFactorFormat != MTLTessellationFactorFormatHalf) {
                        if (err) *err = rdna4_err(57, @"unsupported tessellationFactorFormat (only Half is supported)");
                        bad = YES;
                    } else {
                        NSDictionary *tessMeta = (vsMetaDict && [vsMetaDict[@"tessellation"] isKindOfClass:[NSDictionary class]])
                            ? (NSDictionary *)vsMetaDict[@"tessellation"] : nil;
                        if ((tessMeta && ([tessMeta[@"amplification_id"] isKindOfClass:[NSDictionary class]] ||
                                          [tessMeta[@"amplification_count"] isKindOfClass:[NSDictionary class]])) ||
                            !rdna4amp_pipeline_count_ok((uint64_t)_maxAmp, RDNA4AMP_MAX_SUPPORTED_COUNT, 1, &ampWhy)) {
                            if (err) *err = rdna4_err(57, @"vertex amplification in tessellation pipelines is not supported");
                            bad = YES;
                        }
                        if (!bad) {
                            if (tessMeta && tessMeta[@"control_point_count"]) {
                                _tessCfg.control_point_count = [tessMeta[@"control_point_count"] unsignedIntValue];
                            } else {
                                for (uint32_t tid = 1u; tid <= mv.bound; ++tid) {
                                    const RDNA4sId *v = &mv.id[tid];
                                    if (v->op == 59 && v->sc == 1 && !v->patch && v->builtin < 0 && v->loc >= 0 && v->elem <= mv.bound) {
                                        uint32_t pt = mv.id[v->elem].elem;
                                        if (pt <= mv.bound && mv.id[pt].op == 28 && mv.id[pt].n <= mv.bound) {
                                            _tessCfg.control_point_count = mv.id[mv.id[pt].n].cval;
                                            break;
                                        }
                                    }
                                }
                            }
                            NSDictionary *instMeta = (tessMeta && [tessMeta[@"instance_id"] isKindOfClass:[NSDictionary class]])
                                ? (NSDictionary *)tessMeta[@"instance_id"] : nil;
                            if (instMeta && instMeta[@"location"]) {
                                _tessCfg.has_instance_id = 1;
                                _tessCfg.instance_id_loc = [instMeta[@"location"] unsignedIntValue];
                            }
                            if (d.tessellationPartitionMode > MTLTessellationPartitionModeFractionalEven ||
                                d.tessellationOutputWindingOrder > MTLWindingCounterClockwise ||
                                d.tessellationFactorStepFunction > MTLTessellationFactorStepFunctionPerPatchAndPerInstance ||
                                d.tessellationControlPointIndexType > MTLTessellationControlPointIndexTypeUInt32 ||
                                d.maxTessellationFactor == 0 || d.maxTessellationFactor > maxTessGenLevel) {
                                if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"tessellation pipeline descriptor parameter out of range (part=%lu wind=%lu step=%lu cpidx=%lu max=%lu)",
                                    (unsigned long)d.tessellationPartitionMode, (unsigned long)d.tessellationOutputWindingOrder,
                                    (unsigned long)d.tessellationFactorStepFunction, (unsigned long)d.tessellationControlPointIndexType, (unsigned long)d.maxTessellationFactor]);
                                bad = YES;
                            } else {
                                _tessCfg.partition = (uint8_t)d.tessellationPartitionMode;
                                _tessCfg.winding = (uint8_t)d.tessellationOutputWindingOrder;
                                _tessCfg.factor_step = (uint8_t)d.tessellationFactorStepFunction;
                                _tessCfg.cp_idx_type = (uint8_t)d.tessellationControlPointIndexType;
                                _tessCfg.factor_scale_enabled = d.isTessellationFactorScaleEnabled ? 1 : 0;
                                _tessCfg.max_tess_factor = (float)d.maxTessellationFactor;
                                _tessCfg.tess_set = 2u;
                            }
                            if (!bad && !rdna4_tess_inspect_tes(&mv, &_tessCfg, swhy, sizeof(swhy))) {
                                if (err) *err = rdna4_err(51, [NSString stringWithFormat:@"tessellation SPIR-V: %s", swhy]);
                                bad = YES;
                            } else if (!bad) {
                                MTLVertexDescriptor *vd = d.vertexDescriptor;
                                for (uint32_t i = 0u; i < _tessCfg.num_inputs; ++i) {
                                    rdna4_tess_input_t *in = &_tessCfg.inputs[i];
                                    if (in->location >= 31u) {
                                        if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"tessellation vertex attribute %u exceeds max attributes (31)", in->location]);
                                        bad = YES; break;
                                    }
                                    MTLVertexAttributeDescriptor *a = vd ? vd.attributes[in->location] : nil;
                                    if (!a || a.format == MTLVertexFormatInvalid) continue;
                                    VkFormat vf = rdna4_vkvfmt(a.format);
                                    rdna4_tess_vfmt_t tf = rdna4_tess_vfmt_from_vk((uint32_t)vf);
                                    NSUInteger bi = a.bufferIndex;
                                    if (tf == RDNA4_TFMT_INVALID || bi >= RDNA4_TESS_MAX_VBUFS || a.offset > 2047) {
                                        if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"tessellation vertex attribute %u: format %lu / bufferIndex %lu / offset %lu not supported", in->location, (unsigned long)a.format, (unsigned long)bi, (unsigned long)a.offset]);
                                        bad = YES; break;
                                    }
                                    MTLVertexBufferLayoutDescriptor *l = vd.layouts[bi];
                                    if (!l || l.stride == (NSUInteger)-1 || l.stride > 2048 ||
                                        (l.stepFunction != MTLVertexStepFunctionConstant && l.stepFunction != MTLVertexStepFunctionPerPatch && l.stepFunction != MTLVertexStepFunctionPerPatchControlPoint) ||
                                        (l.stepFunction != MTLVertexStepFunctionConstant && !l.stepRate)) {
                                        if (err) *err = rdna4_err(58, [NSString stringWithFormat:@"tessellation vertex layout %lu: stride %lu stepFunction %lu rate %lu not supported", (unsigned long)bi, (unsigned long)l.stride, (unsigned long)l.stepFunction, (unsigned long)l.stepRate]);
                                        bad = YES; break;
                                    }
                                    in->has_attr = 1;
                                    in->vfmt = (uint8_t)tf;
                                    in->buf_idx = (uint8_t)bi;
                                    in->step_func = (uint8_t)l.stepFunction;
                                    in->step_rate = (uint32_t)l.stepRate;
                                    in->attr_offset = (uint32_t)a.offset;
                                    in->buf_stride = (l.stepFunction == MTLVertexStepFunctionConstant) ? 0u : (uint32_t)l.stride;
                                }
                                if (!bad && !rdna4_tess_validate_cfg(&_tessCfg, maxTessGenLevel, maxTessPatchSize, swhy, sizeof(swhy))) {
                                    if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"tessellation config: %s", swhy]);
                                    bad = YES;
                                }
                            }
                        }
                    }
                    if (!bad && mv.ep_name[0]) strlcpy(_vep, mv.ep_name, sizeof(_vep));
                    rdna4s_free(&mv);
                    if (bad) {
                        if (fsMod != VK_NULL_HANDLE && vk->destroy_shader_module) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                        return nil;
                    }
                } else {
                    rdna4s_free(&mv);
                }
            }
        }

        if (!_isTess) {
            vsMod = rdna4_spv_module(vsSpv.bytes, vsSpv.length, "vertex-v4", err);
            if (vsMod == VK_NULL_HANDLE) {
                if (fsMod != VK_NULL_HANDLE && vk->destroy_shader_module) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                return nil;
            }
        }

        int pushedFetch = 0;
        if (rdna4x_v4_plan_detect_fetch(merged, &_fetchMax, &pushedFetch)) {
            _fetch = YES;
        }
        if (pushedFetch && !RDNA4R.coreDev.feats.attachment_feedback_loop_layout) {
            if (vk->destroy_shader_module) {
                if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
            }
            if (err) *err = rdna4_err(59, @"framebuffer fetch requires VK_EXT_attachment_feedback_loop_layout");
            return nil;
        }
        _fetchUsesFeedbackLoop = (pushedFetch != 0) ? YES : NO;

        VkFormat colorFmts[8];
        VkPipelineColorBlendAttachmentState blends[8];
        memset(colorFmts, 0, sizeof(colorFmts));
        memset(blends, 0, sizeof(blends));
        uint32_t nColors = 0u;
        uint32_t dualSrcUsed = 0u;
        for (NSUInteger i = 0; i < 8; ++i) {
            MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
            if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
            const RDNA4Fmt *f = rdna4_fmt(ca.pixelFormat);
            if (!f || (f->flags & RDNA4F_BC)) {
                if (vk->destroy_shader_module) {
                    if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                    if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                }
                if (err) *err = rdna4_err(43, [NSString stringWithFormat:@"unsupported colour attachment format %lu",
                                               (unsigned long)ca.pixelFormat]);
                return nil;
            }
            const VkFormatFeatureFlags ff = rdna4_fmt_feats(f);
            const VkFormatFeatureFlags nd = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                (ca.isBlendingEnabled ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT : 0u);
            if ((ff & nd) != nd) {
                if (vk->destroy_shader_module) {
                    if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                    if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                }
                if (err) *err = rdna4_err(43, [NSString stringWithFormat:@"unsupported colour attachment format %lu (RADV lacks attachment%s support)",
                                               (unsigned long)ca.pixelFormat, ca.isBlendingEnabled ? "/blend" : ""]);
                return nil;
            }
            colorFmts[i] = f->vk;
            blends[i] = (VkPipelineColorBlendAttachmentState){
                .blendEnable = VK_FALSE,
                .colorWriteMask = _hasFrag ? gm_mtl_write_mask_to_vk(ca.writeMask) : 0u,
            };
            if (ca.isBlendingEnabled) {
                BOOL blendBad = NO;
                BOOL (^isDualFactor)(MTLBlendFactor) = ^(MTLBlendFactor bf) {
                    return (BOOL)(bf == MTLBlendFactorSource1Color || bf == MTLBlendFactorOneMinusSource1Color ||
                                  bf == MTLBlendFactorSource1Alpha || bf == MTLBlendFactorOneMinusSource1Alpha);
                };
                if (isDualFactor(ca.sourceRGBBlendFactor) || isDualFactor(ca.destinationRGBBlendFactor) ||
                    isDualFactor(ca.sourceAlphaBlendFactor) || isDualFactor(ca.destinationAlphaBlendFactor)) {
                    dualSrcUsed++;
                    if (!RDNA4R.dualSrcBlend || (uint32_t)i >= RDNA4R.lim.maxFragmentDualSrcAttachments ||
                        dualSrcUsed > RDNA4R.lim.maxFragmentDualSrcAttachments) {
                        blendBad = YES;
                    }
                }
                blends[i].blendEnable = VK_TRUE;
                blends[i].srcColorBlendFactor = rdna4_bf(ca.sourceRGBBlendFactor, &blendBad);
                blends[i].dstColorBlendFactor = rdna4_bf(ca.destinationRGBBlendFactor, &blendBad);
                blends[i].colorBlendOp = rdna4_bo(ca.rgbBlendOperation, &blendBad);
                blends[i].srcAlphaBlendFactor = rdna4_bf(ca.sourceAlphaBlendFactor, &blendBad);
                blends[i].dstAlphaBlendFactor = rdna4_bf(ca.destinationAlphaBlendFactor, &blendBad);
                blends[i].alphaBlendOp = rdna4_bo(ca.alphaBlendOperation, &blendBad);
                if (blendBad) {
                    if (vk->destroy_shader_module) {
                        if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                        if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                    }
                    if (err) *err = rdna4_err(56, @"blend factor/operation or dual-source attachment limit not supported");
                    return nil;
                }
            }
            if (f->flags & RDNA4F_A8) rdna4_alpha_attachment_blend(&blends[i]);
            _cba[i] = blends[i];
            _pc.caFmt[i] = f->vk;
            _pc.blends[i] = blends[i];
            _psoColorMask |= (1u << i);
            _psoColorFmts[i] = ca.pixelFormat;
            nColors = (uint32_t)(i + 1u);
        }
        if (_fetch && _fetchMax > nColors && _fetchMax <= 8u) {
            nColors = _fetchMax;
        }
        _na = nColors;
        _pc.nca = nColors;
        _argumentTables.fragmentColorAttachments = nColors;

        BOOL hasFloatColor = NO;
        for (NSUInteger i = 0; i < nColors && i < GARNET_RPSO_MAX_COLORS; ++i) {
            MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
            if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
            MTLPixelFormat pf = ca.pixelFormat;
            if (pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatRGBA32Float ||
                pf == MTLPixelFormatRG32Float || pf == MTLPixelFormatRG16Float ||
                pf == MTLPixelFormatR32Float || pf == MTLPixelFormatR16Float ||
                pf == MTLPixelFormatRG11B10Float) {
                hasFloatColor = YES;
                break;
            }
        }
        _logicOpEnabled = spiLogicOpEn;
        _logicOpFloatSkip = hasFloatColor;
        _logicOp = spiLogicOp;
        _depthStencilWriteDisabled = spiDsWriteDis;
        _twoSideEnabled = spiTwoSide;
        _pointCoordLowerLeft = spiPtCoordLL;
        _pointSizeOutputVS = spiPtSizeVS;
        _openGLModeEnabled = spiGlMode;
        _needsCustomBorderColorSamplers = spiNeedsCbc;
        _hasSampleMaskOverride = (((uint32_t)(spiSampMask64 & 0xFFFFFFFFull) != 0xFFFFFFFFu) ||
                                  spiSampCov < 1.0f) ? YES : NO;
        _sampleMaskVal = gm_metal_compute_sample_mask(_pc.samples ?: 1u, spiSampMask64, spiSampCov,
                                                      spiSampCovInv ? true : false);

        VkFormat dsFmt = VK_FORMAT_UNDEFINED;
        _dsAsp = 0u;
        if (_dpf != MTLPixelFormatInvalid || _spf != MTLPixelFormatInvalid) {
            MTLPixelFormat dsp = (_dpf != MTLPixelFormatInvalid) ? _dpf : _spf;
            rdna4dp_fmt_t df;
            const char *dwhy = NULL;
            if (_dpf != MTLPixelFormatInvalid && _spf != MTLPixelFormatInvalid && _dpf != _spf) {
                dwhy = "separate depth and stencil attachment formats are not supported (use one combined format such as Depth32Float_Stencil8)";
            } else if (!rdna4dp_fmt((unsigned long)dsp, &df)) {
                dwhy = df.why;
            } else if (_dpf != MTLPixelFormatInvalid && !(df.aspects & RDNA4DP_ASP_DEPTH)) {
                dwhy = "depthAttachmentPixelFormat is a stencil-only format";
            } else if (_spf != MTLPixelFormatInvalid && !(df.aspects & RDNA4DP_ASP_STENCIL)) {
                dwhy = "stencilAttachmentPixelFormat has no stencil aspect";
            }
            const RDNA4Fmt *dsf = dwhy ? NULL : rdna4_fmt_ds(dsp);
            if (!dwhy && !dsf) dwhy = "no Vulkan mapping";
            if (!dwhy && !(rdna4_fmt_feats(dsf) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
                dwhy = "the device lacks depth/stencil attachment support for this format";
            }
            if (dwhy) {
                if (vk->destroy_shader_module) {
                    if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                    if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                }
                if (err) *err = rdna4_err(44, [NSString stringWithFormat:@"unsupported depth/stencil attachment (depth pf %lu, stencil pf %lu): %s",
                                               (unsigned long)_dpf, (unsigned long)_spf, dwhy]);
                return nil;
            }
            dsFmt = dsf->vk;
            _dsAsp = df.aspects;
        }
        _dsVk = dsFmt;
        _pc.hasDS = (dsFmt != VK_FORMAT_UNDEFINED);
        _pc.depthBias = (_dpf != MTLPixelFormatInvalid);
        _pc.alphaToCoverage = d.isAlphaToCoverageEnabled ? YES : NO;
        _alphaToOne = d.isAlphaToOneEnabled ? YES : NO;
        _rasterizerDisabled = d.isRasterizationEnabled ? NO : YES;

        const BOOL useDynRender = (!forceLegacyRp && gm_dr_is_enabled(&RDNA4R.coreDev) && !_fetch) ? YES : NO;
        _useDynamicRendering = useDynRender;
        _rp = useDynRender ? VK_NULL_HANDLE : rdna4_mk_rp_ex(colorFmts, nColors, dsFmt, _pc.samples, _fetch);

        if (_isTess) {
            for (uint32_t i = 0u; i < merged->nset0; ++i) {
                if (merged->set0[i].slot_stage == RDNA4X_V4_STAGE_VERTEX ||
                    (merged->set0[i].stage_mask & VK_SHADER_STAGE_VERTEX_BIT)) {
                    merged->set0[i].stage_mask |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
                }
            }
            if (merged->push_stage_mask & VK_SHADER_STAGE_VERTEX_BIT) {
                merged->push_stage_mask |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
            }
        }

        VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        BOOL usePush = NO;
        BOOL useDescBuf = NO;
        if (!rdna4_v4_create_set0_and_layout_ex(merged, !_isTess, &dsl, &layout,
                                                _v4ConstexprSamps, _v4ConstexprIdx,
                                                &usePush, &useDescBuf, err)) {
            if (vk->destroy_shader_module) {
                if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
            }
            return nil;
        }
        _useDescBuf = useDescBuf;
        _dsl[0] = dsl;
        _dsl[1] = useDescBuf ? VK_NULL_HANDLE : rdna4_v4_bindless_layout();
        _pushDesc = usePush;

        if (_isTess) {
            _tessSet = (_dsl[1] != VK_NULL_HANDLE) ? 2u : 1u;
            _tessCfg.tess_set = _tessSet;
            _tessKey = rdna4_tess_pipeline_cache_key(&_tessCfg, vsSpv.bytes, vsSpv.length);
            uint32_t *vsW = NULL, *tcsW = NULL, *tesW = NULL;
            size_t vsNW = 0u, tcsNW = 0u, tesNW = 0u;
            BOOL tessOk = rdna4_tess_emit_vs_spv(&vsW, &vsNW) &&
                          rdna4_tess_emit_tcs_spv(&_tessCfg, &tcsW, &tcsNW) &&
                          rdna4_tess_patch_tes_spv((const uint32_t *)vsSpv.bytes, vsSpv.length / 4u, &_tessCfg, &tesW, &tesNW);
            if (!tessOk) {
                free(vsW); free(tcsW); free(tesW);
                if (vk->destroy_pipeline_layout && layout != VK_NULL_HANDLE) vk->destroy_pipeline_layout(RDNA4R.dev, layout, NULL);
                if (vk->destroy_shader_module && fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                if (err) *err = rdna4_err(42, @"failed to emit tessellation adapter SPIR-V");
                return nil;
            }
            _vs = rdna4_spv_module(vsW, vsNW * 4u, "tess-vertex", err);
            _tcs = rdna4_spv_module(tcsW, tcsNW * 4u, "tess-control", err);
            _tes = rdna4_spv_module(tesW, tesNW * 4u, "tess-eval", err);
            free(vsW); free(tcsW); free(tesW);
            if (_vs == VK_NULL_HANDLE || _tcs == VK_NULL_HANDLE || _tes == VK_NULL_HANDLE) {
                if (vk->destroy_pipeline_layout && layout != VK_NULL_HANDLE) vk->destroy_pipeline_layout(RDNA4R.dev, layout, NULL);
                if (vk->destroy_shader_module && fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                return nil;
            }
            VkDescriptorSetLayoutBinding tb = {
                .binding = 0u,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 1u,
                .stageFlags = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
            };
            VkDescriptorSetLayoutCreateInfo td = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .bindingCount = 1u,
                .pBindings = &tb,
            };
            VkResult tr = vk->create_descriptor_set_layout(RDNA4R.dev, &td, NULL, &_tessDsl);
            if (tr != VK_SUCCESS || _tessDsl == VK_NULL_HANDLE) {
                if (vk->destroy_pipeline_layout && layout != VK_NULL_HANDLE) vk->destroy_pipeline_layout(RDNA4R.dev, layout, NULL);
                if (vk->destroy_shader_module && fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                if (err) *err = rdna4_err(50, [NSString stringWithFormat:@"vkCreateDescriptorSetLayout (tess) = %d", tr]);
                return nil;
            }
            VkDescriptorSetLayout tessSets[3] = { _dsl[0], (_dsl[1] != VK_NULL_HANDLE) ? _dsl[1] : _tessDsl, _tessDsl };
            uint32_t nTessSets = _tessSet + 1u;
            VkPushConstantRange tessPcr = {
                .stageFlags = merged->push_stage_mask ? ((VkShaderStageFlags)merged->push_stage_mask | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
                                                      : VK_SHADER_STAGE_ALL_GRAPHICS,
                .offset = merged->push_range_offset,
                .size = merged->push_range_size,
            };
            VkPipelineLayoutCreateInfo tplc = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = nTessSets,
                .pSetLayouts = tessSets,
                .pushConstantRangeCount = merged->push_range_size > 0u ? 1u : 0u,
                .pPushConstantRanges = merged->push_range_size > 0u ? &tessPcr : NULL,
            };
            VkPipelineLayout tessLayout = VK_NULL_HANDLE;
            VkResult lr = vk->create_pipeline_layout(RDNA4R.dev, &tplc, NULL, &tessLayout);
            if (vk->destroy_pipeline_layout && layout != VK_NULL_HANDLE) vk->destroy_pipeline_layout(RDNA4R.dev, layout, NULL);
            if (lr != VK_SUCCESS || tessLayout == VK_NULL_HANDLE) {
                if (vk->destroy_shader_module && fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
                if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"vkCreatePipelineLayout (tess) = %d", lr]);
                return nil;
            }
            layout = tessLayout;
        }

        _pl = layout;
        _fast.layout = layout;
        _fast.push_bytes = merged->push_range_size;
        _fast.sample_count = _pc.samples;

        _vbind = [RDNA4ResourceBindings new];
        _vbind->_plan = *merged;
        _vbind->_set0Layout = dsl;
        _vbind->_pipeLayout = layout;
        _vbind->_pushDesc = usePush;
        _vbind->_useDescBuf = useDescBuf;
        if (_hasFrag || rdna4x_v4_find_stage(merged, RDNA4X_V4_STAGE_FRAGMENT) != NULL) {
            _fbind = [RDNA4ResourceBindings new];
            _fbind->_plan = *merged;
            _fbind->_set0Layout = dsl;
            _fbind->_pipeLayout = layout;
            _fbind->_pushDesc = usePush;
            _fbind->_useDescBuf = useDescBuf;
        }

        const rdna4x_v4_stage_plan_t *spV = rdna4x_v4_find_stage(merged, RDNA4X_V4_STAGE_VERTEX);
        const rdna4x_v4_stage_plan_t *spF = rdna4x_v4_find_stage(merged, RDNA4X_V4_STAGE_FRAGMENT);
        if (RDNA4R.pm4CacheReady) {
            if (vsSpv.length > 0u) {
                uint8_t vsKey[GM_PM4_SHA256_BYTES];
                gm_pm4_sha256(vsSpv.bytes, vsSpv.length, vsKey);
                _pm4VsShader = gm_hotpath_lookup_pm4_shader(&RDNA4R.hotpathRouter, vsKey);
            }
            if (fsSpv.length > 0u) {
                uint8_t fsKey[GM_PM4_SHA256_BYTES];
                gm_pm4_sha256(fsSpv.bytes, fsSpv.length, fsKey);
                _pm4PsShader = gm_hotpath_lookup_pm4_shader(&RDNA4R.hotpathRouter, fsKey);
            }
        }

        rdna4x_v4_spec_ctx_t sctx;
        memset(&sctx, 0, sizeof(sctx));
        sctx.local_xyz[0] = 1u; sctx.local_xyz[1] = 1u; sctx.local_xyz[2] = 1u;
        sctx.sample_count = _pc.samples;
        sctx.amp_count = _maxAmp;

        VkSpecializationMapEntry vEntries[RDNA4X_V4_MAX_SPEC], fEntries[RDNA4X_V4_MAX_SPEC];
        uint32_t vVals[RDNA4X_V4_MAX_SPEC], fVals[RDNA4X_V4_MAX_SPEC];
        VkSpecializationInfo vSpec = { 0 }, fSpec = { 0 };
        if (spV && spV->nspec > 0u) (void)rdna4x_v4_build_vk_spec(spV, &sctx, vEntries, vVals, &vSpec);
        if (spF && spF->nspec > 0u) (void)rdna4x_v4_build_vk_spec(spF, &sctx, fEntries, fVals, &fSpec);

        /* Precompute dynamic-state flags before the shader-object early return so lazy
         * fallback VkPipeline variants and the render encoder agree on viewport/stride state. */
        const BOOL useVpWithCount = (RDNA4R.coreDev.vk.cmd_set_viewport_with_count != NULL &&
                                     RDNA4R.coreDev.vk.cmd_set_scissor_with_count != NULL);
        _usesViewportWithCount = useVpWithCount;
        {
            BOOL psoDynStride = NO;
            for (uint32_t bi = 0u; bi < merged->nvtx_bindings && bi < RDNA4X_V4_MAX_VTX_BINDINGS; ++bi) {
                const uint32_t mSlot = merged->vtx_bindings[bi].buffer_index;
                MTLVertexBufferLayoutDescriptor *ld = (d.vertexDescriptor && mSlot < 31u)
                    ? d.vertexDescriptor.layouts[mSlot] : nil;
                if (merged->vtx_bindings[bi].dynamic_stride != 0u ||
                    merged->vtx_bindings[bi].stride == RDNA4X_V4_STRIDE_DYNAMIC ||
                    (ld && ld.stride == MTLBufferLayoutStrideDynamic)) {
                    psoDynStride = YES;
                    break;
                }
            }
            _hasDynStride = (psoDynStride && merged->nvtx_bindings > 0u) ? YES : NO;
        }

        /* Wire VK_EXT_shader_object when enabled (GARNET_SHADER_OBJECT != 0) and EDS3 is
         * supported; translate ABI v4 / MTLVertexDescriptor vertex inputs into
         * vkCmdSetVertexInputEXT (fail closed to Modern RADV VkPipeline if unsupported). */
        BOOL shaderObjOk = NO;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        const BOOL useBaCache = (baHit && baVk.length > 0u) ? YES : NO;
#else
        const BOOL useBaCache = NO;
#endif
        if (useDynRender && !forceNoShaderObj && !_isTess && !useBaCache &&
            gm_so_is_enabled(&RDNA4R.coreDev) && gm_eds3_is_enabled(&RDNA4R.coreDev) &&
            (vsSpv.length & 3u) == 0u && (!fsSpv.length || (fsSpv.length & 3u) == 0u)) {
            gm_so_vtx_binding_in_t soVtxBinds[GM_SO_MAX_VTX_BINDINGS];
            gm_so_vtx_attr_in_t soVtxAttrs[GM_SO_MAX_VTX_ATTRS];
            gm_so_vertex_input_t soVtx;
            memset(&soVtx, 0, sizeof(soVtx));
            BOOL soVtxOk = YES;
            if (merged->nvtx_bindings > GM_SO_MAX_VTX_BINDINGS || merged->nvtx_attrs > GM_SO_MAX_VTX_ATTRS) {
                soVtxOk = NO;
            } else {
                for (uint32_t bi = 0u; bi < merged->nvtx_bindings; ++bi) {
                    const rdna4x_v4_vtx_binding_t *vb = &merged->vtx_bindings[bi];
                    uint32_t stepFn = vb->per_instance ? GARNET_VSTEP_PER_INSTANCE : GARNET_VSTEP_PER_VERTEX;
                    uint64_t stepRate = 1u;
                    BOOL dynStride = (vb->dynamic_stride != 0u || vb->stride == RDNA4X_V4_STRIDE_DYNAMIC);
                    if (d.vertexDescriptor && vb->buffer_index < GM_SO_MAX_VTX_BINDINGS) {
                        MTLVertexBufferLayoutDescriptor *ld = d.vertexDescriptor.layouts[vb->buffer_index];
                        if (ld && ld.stride != 0u) {
                            stepFn = (uint32_t)ld.stepFunction;
                            stepRate = (uint64_t)ld.stepRate;
                            if (ld.stride == MTLBufferLayoutStrideDynamic) dynStride = YES;
                        }
                    }
                    soVtxBinds[bi] = (gm_so_vtx_binding_in_t){
                        .binding = vb->binding,
                        .buffer_index = vb->buffer_index,
                        .stride = dynStride ? GM_SO_STRIDE_DYNAMIC : vb->stride,
                        .step_function = stepFn,
                        .step_rate = stepRate,
                        .dynamic_stride = dynStride ? true : false,
                    };
                }
                for (uint32_t ai = 0u; ai < merged->nvtx_attrs; ++ai) {
                    const rdna4x_v4_vtx_attr_t *va = &merged->vtx_attrs[ai];
                    uint32_t mtlFmt = 0u;
                    if (va->vk_format == VK_FORMAT_UNDEFINED && d.vertexDescriptor &&
                        va->location < GM_SO_MAX_VTX_ATTRS) {
                        MTLVertexAttributeDescriptor *ad = d.vertexDescriptor.attributes[va->location];
                        if (ad) mtlFmt = (uint32_t)ad.format;
                    }
                    soVtxAttrs[ai] = (gm_so_vtx_attr_in_t){
                        .location = va->location,
                        .binding = va->binding,
                        .mtl_format = mtlFmt,
                        .vk_format = (VkFormat)va->vk_format,
                        .offset = va->offset,
                    };
                }
                /* Conservative caps: fail closed to VkPipeline when divisor != 1 / Constant. */
                const garnet_vdiv_caps_t vdivCaps = { 0u, 0u, 1u };
                soVtxOk = gm_so_translate_vertex_input(&RDNA4R.coreDev,
                                                       soVtxBinds, merged->nvtx_bindings,
                                                       soVtxAttrs, merged->nvtx_attrs,
                                                       &vdivCaps, &soVtx) ? YES : NO;
            }
            if (soVtxOk) {
            VkDescriptorSetLayout soLayouts[2] = { _dsl[0], _dsl[1] };
            uint32_t nSoLayouts = (_dsl[1] != VK_NULL_HANDLE) ? 2u : 1u;
            VkPushConstantRange soPcr = {
                .stageFlags = merged->push_stage_mask ? (VkShaderStageFlags)merged->push_stage_mask
                                                      : VK_SHADER_STAGE_ALL_GRAPHICS,
                .offset = merged->push_range_offset,
                .size = merged->push_range_size,
            };
            const char *soCacheDir = (RDNA4R.cachePlan.disk_writes_allowed && RDNA4R.cachePlan.cache_root[0])
                ? RDNA4R.cachePlan.cache_root : NULL;
            #ifdef VK_SHADER_CREATE_DESCRIPTOR_BUFFER_BIT_EXT
            VkShaderCreateFlagsEXT soFlags = useDescBuf ? VK_SHADER_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u;
#else
            VkShaderCreateFlagsEXT soFlags = useDescBuf ? (VkShaderCreateFlagsEXT)0x00000010u : 0u;
#endif
            uint64_t lhash = gm_fnv1a64(&merged->nset0, sizeof(merged->nset0));
            for (uint32_t bi = 0u; bi < merged->nset0; ++bi) {
                uint32_t bFields[6] = {
                    merged->set0[bi].binding,
                    merged->set0[bi].vk_type,
                    merged->set0[bi].count ? merged->set0[bi].count : 1u,
                    merged->set0[bi].stage_mask,
                    merged->set0[bi].slot_stage,
                    merged->set0[bi].slot_index,
                };
                lhash = gm_fnv1a64_update(lhash, bFields, sizeof(bFields));
            }
            lhash = gm_fnv1a64_update(lhash, &merged->nconstexpr, sizeof(merged->nconstexpr));
            for (uint32_t ci = 0u; ci < merged->nconstexpr && ci < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++ci) {
                lhash = gm_fnv1a64_update(lhash, &merged->constexpr_samplers[ci], sizeof(merged->constexpr_samplers[ci]));
            }
            uint32_t pFields[5] = {
                merged->push_range_offset,
                merged->push_range_size,
                merged->push_stage_mask,
                (uint32_t)(useDescBuf ? 1u : 0u),
                (uint32_t)(merged->uses_bindless_heap ? 1u : 0u),
            };
            lhash = gm_fnv1a64_update(lhash, pFields, sizeof(pFields));

            gm_so_stage_desc_t vsDesc;
            memset(&vsDesc, 0, sizeof(vsDesc));
            vsDesc.stage = GM_SO_STAGE_VERTEX;
            vsDesc.next_stage = gm_so_default_next_stage(GM_SO_STAGE_VERTEX, fsSpv.length > 0u);
            vsDesc.flags = soFlags;
            vsDesc.spirv_words = (const uint32_t *)vsSpv.bytes;
            vsDesc.spirv_bytes = vsSpv.length;
            vsDesc.entry_point = (spV && spV->entry[0]) ? spV->entry : "main";
            vsDesc.set_layout_count = nSoLayouts;
            vsDesc.set_layouts = soLayouts;
            vsDesc.push_range_count = merged->push_range_size > 0u ? 1u : 0u;
            vsDesc.push_ranges = merged->push_range_size > 0u ? &soPcr : NULL;
            vsDesc.spec_info = vSpec.mapEntryCount ? &vSpec : NULL;
            vsDesc.layout_hash = lhash;
            vsDesc.disk_cache_dir = soCacheDir;

            VkShaderEXT vsSo = VK_NULL_HANDLE, fsSo = VK_NULL_HANDLE;
            VkResult rVs = gm_so_get_or_create_stage(&RDNA4R.shaderObjMgr, &vsDesc, &vsSo, NULL);
            if (rVs == VK_SUCCESS && vsSo != VK_NULL_HANDLE) {
                if (fsSpv.length > 0u) {
                    gm_so_stage_desc_t fsDesc = vsDesc;
                    fsDesc.stage = GM_SO_STAGE_FRAGMENT;
                    fsDesc.next_stage = 0u;
                    fsDesc.spirv_words = (const uint32_t *)fsSpv.bytes;
                    fsDesc.spirv_bytes = fsSpv.length;
                    fsDesc.entry_point = (spF && spF->entry[0]) ? spF->entry : "main";
                    fsDesc.spec_info = fSpec.mapEntryCount ? &fSpec : NULL;
                    VkResult rFs = gm_so_get_or_create_stage(&RDNA4R.shaderObjMgr, &fsDesc, &fsSo, NULL);
                    if (rFs == VK_SUCCESS && fsSo != VK_NULL_HANDLE) {
                        _vsShaderObj = vsSo;
                        _fsShaderObj = fsSo;
                        _soVertexInput = soVtx;
                        _useShaderObj = YES;
                        shaderObjOk = YES;
                    } else {
                        gm_so_release_stage(&RDNA4R.shaderObjMgr, vsSo);
                        VkShaderEXT linked[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
                        if (gm_so_create_linked_pair(&RDNA4R.shaderObjMgr, &vsDesc, &fsDesc, linked) == VK_SUCCESS) {
                            _vsShaderObj = linked[0];
                            _fsShaderObj = linked[1];
                            _soVertexInput = soVtx;
                            _useShaderObj = YES;
                            _shaderObjLinked = YES;
                            shaderObjOk = YES;
                        }
                    }
                } else {
                    _vsShaderObj = vsSo;
                    _fsShaderObj = VK_NULL_HANDLE;
                    _soVertexInput = soVtx;
                    _useShaderObj = YES;
                    shaderObjOk = YES;
                }
            }
            }
        }

        if (shaderObjOk) {
            if (vk->destroy_shader_module) {
                vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
            }
            goto rpso_insert_cache;
        }

        VkPipelineShaderStageCreateInfo stages[4];
        uint32_t nStages = 0u;
        const char *vsEntry = _vep[0] ? _vep : ((spV && spV->entry[0]) ? spV->entry : "main");
        const char *fsEntry = (spF && spF->entry[0]) ? spF->entry : "main";
        if (_isTess) {
            stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = _vs,
                .pName = "main",
            };
            stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                .module = _tcs,
                .pName = "main",
            };
            stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
                .module = _tes,
                .pName = vsEntry,
                .pSpecializationInfo = vSpec.mapEntryCount ? &vSpec : NULL,
            };
            if (fsMod != VK_NULL_HANDLE) {
                stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = fsMod,
                    .pName = fsEntry,
                    .pSpecializationInfo = fSpec.mapEntryCount ? &fSpec : NULL,
                };
            }
        } else {
            stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = vsMod,
                .pName = vsEntry,
                .pSpecializationInfo = vSpec.mapEntryCount ? &vSpec : NULL,
            };
            if (fsMod != VK_NULL_HANDLE) {
                stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = fsMod,
                    .pName = fsEntry,
                    .pSpecializationInfo = fSpec.mapEntryCount ? &fSpec : NULL,
                };
            }
        }

        /* Wire VkPipelineVertexInputStateCreateInfo ONLY if translated ABI v4 SPIR-V uses vertex attributes. */
        VkVertexInputBindingDescription vtxBinds[RDNA4X_V4_MAX_VTX_BINDINGS];
        VkVertexInputBindingDivisorDescriptionEXT vtxDivs[RDNA4X_V4_MAX_VTX_BINDINGS];
        VkVertexInputAttributeDescription vtxAttrs[RDNA4X_V4_MAX_VTX_ATTRS];
        uint32_t nvb = 0u, ndiv = 0u, nva = 0u;
        BOOL hasDynStride = NO;
        for (uint32_t i = 0u; i < merged->nvtx_bindings && i < RDNA4X_V4_MAX_VTX_BINDINGS; ++i) {
            const uint32_t mSlot = merged->vtx_bindings[i].buffer_index;
            MTLVertexBufferLayoutDescriptor *ld = (d.vertexDescriptor && mSlot < 31u)
                ? d.vertexDescriptor.layouts[mSlot] : nil;
            BOOL isDyn = (merged->vtx_bindings[i].dynamic_stride != 0u ||
                          merged->vtx_bindings[i].stride == RDNA4X_V4_STRIDE_DYNAMIC ||
                          (ld && ld.stride == MTLBufferLayoutStrideDynamic));
            if (isDyn) hasDynStride = YES;
            VkVertexInputRate rate = merged->vtx_bindings[i].per_instance
                ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
            if (ld && ld.stepFunction == MTLVertexStepFunctionConstant && RDNA4R.vertexZeroDivisor) {
                rate = VK_VERTEX_INPUT_RATE_INSTANCE;
                vtxDivs[ndiv++] = (VkVertexInputBindingDivisorDescriptionEXT){
                    .binding = merged->vtx_bindings[i].binding,
                    .divisor = 0u,
                };
            } else if (ld && rate == VK_VERTEX_INPUT_RATE_INSTANCE &&
                       ld.stepRate != 1u && RDNA4R.vertexDivisorExt) {
                uint32_t sr = (uint32_t)ld.stepRate;
                if (sr == 0u && !RDNA4R.vertexZeroDivisor) sr = 1u;
                if (RDNA4R.maxVertexDivisor && sr > RDNA4R.maxVertexDivisor) sr = RDNA4R.maxVertexDivisor;
                if (sr != 1u) {
                    vtxDivs[ndiv++] = (VkVertexInputBindingDivisorDescriptionEXT){
                        .binding = merged->vtx_bindings[i].binding,
                        .divisor = sr,
                    };
                }
            }
            vtxBinds[nvb++] = (VkVertexInputBindingDescription){
                .binding = merged->vtx_bindings[i].binding,
                .stride = isDyn ? 0u : merged->vtx_bindings[i].stride,
                .inputRate = rate,
            };
        }
        for (uint32_t i = 0u; i < merged->nvtx_attrs && i < RDNA4X_V4_MAX_VTX_ATTRS; ++i) {
            vtxAttrs[nva++] = (VkVertexInputAttributeDescription){
                .location = merged->vtx_attrs[i].location,
                .binding = merged->vtx_attrs[i].binding,
                .format = (VkFormat)merged->vtx_attrs[i].vk_format,
                .offset = merged->vtx_attrs[i].offset,
            };
        }
        VkPipelineVertexInputDivisorStateCreateInfoEXT divCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
            .vertexBindingDivisorCount = ndiv,
            .pVertexBindingDivisors = ndiv ? vtxDivs : NULL,
        };
        VkPipelineVertexInputStateCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
            .pNext = ndiv ? &divCi : NULL,
            .vertexBindingDescriptionCount = nvb,
            .pVertexBindingDescriptions = nvb ? vtxBinds : NULL,
            .vertexAttributeDescriptionCount = nva,
            .pVertexAttributeDescriptions = nva ? vtxAttrs : NULL,
        };
        VkPipelineInputAssemblyStateCreateInfo ia = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = _isTess ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        };
        VkPipelineTessellationDomainOriginStateCreateInfo tdo = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO,
            .domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT,
        };
        VkPipelineTessellationStateCreateInfo ts = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
            .pNext = &tdo,
            .patchControlPoints = 1u,
        };
        _usesViewportWithCount = useVpWithCount;
        _hasDynStride = (hasDynStride && nvb > 0u) ? YES : NO;
        VkPipelineViewportStateCreateInfo vps = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = useVpWithCount ? 0u : 1u,
            .scissorCount = useVpWithCount ? 0u : 1u,
        };
        VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pvci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
            .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT,
        };
        const BOOL depthClipDynamic =
            (RDNA4R.depthClipEnable && RDNA4R.cmdSetDepthClipEnable) ? YES : NO;
        VkPipelineRasterizationDepthClipStateCreateInfoEXT dcci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT,
            .depthClipEnable = VK_TRUE,
        };
        const void *rsNext = RDNA4R.provokingVertex ? (const void *)&pvci : NULL;
        if (RDNA4R.depthClipEnable && !depthClipDynamic) {
            dcci.pNext = rsNext;
            rsNext = &dcci;
        }
        VkPipelineRasterizationStateCreateInfo rs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
            .pNext = rsNext,
            .rasterizerDiscardEnable = d.isRasterizationEnabled ? VK_FALSE : VK_TRUE,
            .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE,
            .frontFace = VK_FRONT_FACE_CLOCKWISE,
            .depthBiasEnable = (_dpf != MTLPixelFormatInvalid) ? VK_TRUE : VK_FALSE,
            .lineWidth = 1.0f,
        };
        /* Match v0.2.0: enable VK_EXT_sample_locations ONLY for pipelines built for a pass
         * with explicit programmable sample positions (internal option bit 30), never by default. */
        const BOOL wantSampleLoc = ((options & RDNA4_PSO_OPT_SAMPLE_LOC) != 0u) ? YES : NO;
        const BOOL sampleLoc = (wantSampleLoc && RDNA4R.sampleLocationsExt &&
                                (RDNA4R.sampleLocationCounts & _pc.samples)) ? YES : NO;
        VkSampleLocationEXT defSL[8];
        for (uint32_t s = 0u; s < _pc.samples && s < 8u; ++s) {
            defSL[s] = (VkSampleLocationEXT){ 0.5f, 0.5f };
        }
        VkPipelineSampleLocationsStateCreateInfoEXT psli = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT,
            .sampleLocationsEnable = VK_TRUE,
            .sampleLocationsInfo = {
                .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
                .sampleLocationsPerPixel = (VkSampleCountFlagBits)_pc.samples,
                .sampleLocationGridSize = { 1u, 1u },
                .sampleLocationsCount = _pc.samples,
                .pSampleLocations = defSL,
            },
        };
        VkSampleMask sampleMaskStorage = (VkSampleMask)_sampleMaskVal;
        VkPipelineMultisampleStateCreateInfo ms = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
            .pNext = sampleLoc ? &psli : NULL,
            .rasterizationSamples = (VkSampleCountFlagBits)_pc.samples,
            .pSampleMask = _hasSampleMaskOverride ? &sampleMaskStorage : NULL,
            .alphaToCoverageEnable = d.isAlphaToCoverageEnabled ? VK_TRUE : VK_FALSE,
            .alphaToOneEnable = d.isAlphaToOneEnabled ? VK_TRUE : VK_FALSE,
        };
        VkPipelineDepthStencilStateCreateInfo ds = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
            .depthCompareOp = VK_COMPARE_OP_ALWAYS,
        };
        const BOOL applyLogicOp = (_logicOpEnabled && !_logicOpFloatSkip && RDNA4R.logicOp) ? YES : NO;
        VkPipelineColorBlendStateCreateInfo cb = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .flags = (_fetch && RDNA4R.orderedColorAccess)
                ? VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT : 0u,
            .logicOpEnable = applyLogicOp ? VK_TRUE : VK_FALSE,
            .logicOp = gm_metal_logic_op_to_vk(_logicOp),
            .attachmentCount = nColors,
            .pAttachments = nColors ? blends : NULL,
        };

        VkDynamicState kDynStates[32];
        uint32_t nDyn = 0u;
        kDynStates[nDyn++] = useVpWithCount ? VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT : VK_DYNAMIC_STATE_VIEWPORT;
        kDynStates[nDyn++] = useVpWithCount ? VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT : VK_DYNAMIC_STATE_SCISSOR;
        if (_hasDynStride)                 kDynStates[nDyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_CULL_MODE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_FRONT_FACE;
        if (!_isTess)                      kDynStates[nDyn++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE;
        kDynStates[nDyn++] = VK_DYNAMIC_STATE_STENCIL_OP;
        if (RDNA4R.cmdSetPolygonMode)      kDynStates[nDyn++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
        if (RDNA4R.cmdSetDepthClampEnable) kDynStates[nDyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
        if (depthClipDynamic)              kDynStates[nDyn++] = VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT;
        if (RDNA4R.cmdSetProvokingVertexMode && RDNA4R.eds3ProvokingVertexMode)
            kDynStates[nDyn++] = VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT;
        if (sampleLoc)                     kDynStates[nDyn++] = VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT;

        VkPipelineDynamicStateCreateInfo dyn = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = nDyn,
            .pDynamicStates = kDynStates,
        };
        VkPipelineRenderingCreateInfo prci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = nColors,
            .pColorAttachmentFormats = nColors ? colorFmts : NULL,
            .depthAttachmentFormat = (_dpf != MTLPixelFormatInvalid) ? dsFmt : VK_FORMAT_UNDEFINED,
            .stencilAttachmentFormat = (_spf != MTLPixelFormatInvalid) ? dsFmt : VK_FORMAT_UNDEFINED,
        };
        VkPipelineCreateFlags psoFlags = useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u;
        if (_fetch && RDNA4R.coreDev.feats.attachment_feedback_loop_layout) {
            psoFlags |= VK_PIPELINE_CREATE_COLOR_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
        }
        VkGraphicsPipelineCreateInfo gci = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = useDynRender ? &prci : NULL,
            .flags = psoFlags,
            .stageCount = nStages,
            .pStages = stages,
            .pVertexInputState = _isTess ? &(VkPipelineVertexInputStateCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO
            } : &vi,
            .pInputAssemblyState = &ia,
            .pTessellationState = _isTess ? &ts : NULL,
            .pViewportState = &vps,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pDepthStencilState = (dsFmt != VK_FORMAT_UNDEFINED) ? &ds : NULL,
            .pColorBlendState = &cb,
            .pDynamicState = &dyn,
            .layout = layout,
            .renderPass = useDynRender ? VK_NULL_HANDLE : _rp,
        };
        VkPipeline pipe = VK_NULL_HANDLE;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        rdna4_ba_vkcache_scope_t baScope;
        if (useBaCache) rdna4_ba_vkcache_scope_begin(&baScope, baVk, &baFp);
        VkPipelineCache pipeCache = rdna4_ba_vkcache();
#else
        VkPipelineCache pipeCache = RDNA4R.pc;
#endif
        VkResult pr = ((useDynRender || _rp != VK_NULL_HANDLE) && layout != VK_NULL_HANDLE)
            ? vk->create_graphics_pipelines(RDNA4R.dev, pipeCache, 1u, &gci, NULL, &pipe)
            : VK_ERROR_INITIALIZATION_FAILED;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        if (useBaCache) rdna4_ba_vkcache_scope_end(&baScope);
#endif
        if (vk->destroy_shader_module) {
            if (vsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
            if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
        }
        if (pr != VK_SUCCESS || pipe == VK_NULL_HANDLE) {
            if (err) *err = rdna4_err(87, [NSString stringWithFormat:@"vkCreateGraphicsPipelines failed (%d)", pr]);
            return nil;
        }
        atomic_store_explicit(&_fast.vk_pipeline, (uintptr_t)pipe, memory_order_release);
    }

rpso_insert_cache:
    if (cacheEligible && !baHit &&
        gm_render_pso_cache_admit(&RDNA4R.pipeMgr, _isRenderFallback, _isTess, _icb, hasVftMeta, hasRenderRT)) {
        void *evicted = gm_render_pso_cache_insert(&RDNA4R.pipeMgr, &key, (__bridge_retained void *)self);
        if (evicted) CFRelease(evicted);
    }
    rdna4_pc_maybe_save_after_compile(rdna4_now() - tInit, "gfx-pipeline-init");
    return self;
}

- (void)rdna4DestroyICBGPUState {
    if (RDNA4R.ok) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        if (vk->destroy_pipeline) {
            for (NSValue *v in _icbVariants.allValues) {
                vk->destroy_pipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
            }
        }
        if (_icbPl != VK_NULL_HANDLE && vk->destroy_pipeline_layout) {
            vk->destroy_pipeline_layout(RDNA4R.dev, _icbPl, NULL);
        }
        if (vk->destroy_descriptor_set_layout) {
            for (int i = 0; i < 2; ++i) {
                if (_icbDsl[i] != VK_NULL_HANDLE) vk->destroy_descriptor_set_layout(RDNA4R.dev, _icbDsl[i], NULL);
            }
            if (_icbTessDsl != VK_NULL_HANDLE) vk->destroy_descriptor_set_layout(RDNA4R.dev, _icbTessDsl, NULL);
        }
        if (vk->destroy_shader_module) {
            if (_icbVs != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _icbVs, NULL);
            if (_icbTes != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _icbTes, NULL);
            if (_icbFs != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _icbFs, NULL);
        }
    }
    [_icbVariants removeAllObjects];
    _icbPl = VK_NULL_HANDLE;
    _icbDsl[0] = _icbDsl[1] = _icbTessDsl = VK_NULL_HANDLE;
    _icbVs = _icbTes = _icbFs = VK_NULL_HANDLE;
    free(_icbPbV); _icbPbV = NULL; _icbNpbV = 0u;
    free(_icbPbF); _icbPbF = NULL; _icbNpbF = 0u;
    _icbGpuReady = NO;
    _icbHasVsParams = NO;
}

- (void)dealloc {
    [self rdna4DestroyICBGPUState];
    rdna4_argument_scan_reflection_plan_destroy(&_scanV);
    rdna4_argument_scan_reflection_plan_destroy(&_scanF);
    rdna4vft_refl_destroy(&_vftV);
    rdna4vft_refl_destroy(&_vftF);
    rdna4rtr_refl_destroy(&_rtV);
    rdna4rtr_refl_destroy(&_rtF);
    free(_pbV); _pbV = NULL; _npbV = 0u;
    free(_pbF); _pbF = NULL; _npbF = 0u;
    if (RDNA4R.ok) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        for (uint32_t i = 0u; i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
            if (_v4ConstexprIdx[i] || _v4ConstexprSamps[i] != VK_NULL_HANDLE) {
                rdna4_v4_release_constexpr_sampler(_v4ConstexprIdx[i], _v4ConstexprSamps[i]);
                _v4ConstexprIdx[i] = 0u;
                _v4ConstexprSamps[i] = VK_NULL_HANDLE;
            }
        }
        if (_shaderObjLinked) {
            uint64_t retireSer = gm_memory_pool_retire_serial(&RDNA4P.core);
            if (_vsShaderObj != VK_NULL_HANDLE) {
                (void)gm_so_mgr_retire(&RDNA4R.shaderObjMgr, _vsShaderObj, retireSer);
                _vsShaderObj = VK_NULL_HANDLE;
            }
            if (_fsShaderObj != VK_NULL_HANDLE) {
                (void)gm_so_mgr_retire(&RDNA4R.shaderObjMgr, _fsShaderObj, retireSer);
                _fsShaderObj = VK_NULL_HANDLE;
            }
        } else {
            if (_vsShaderObj != VK_NULL_HANDLE) {
                gm_so_release_stage(&RDNA4R.shaderObjMgr, _vsShaderObj);
                _vsShaderObj = VK_NULL_HANDLE;
            }
            if (_fsShaderObj != VK_NULL_HANDLE) {
                gm_so_release_stage(&RDNA4R.shaderObjMgr, _fsShaderObj);
                _fsShaderObj = VK_NULL_HANDLE;
            }
        }
        if (vk->destroy_pipeline) {
            for (NSValue *v in _variants.allValues) {
                vk->destroy_pipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
            }
        }
        VkPipeline p = (VkPipeline)atomic_load_explicit(&_fast.vk_pipeline, memory_order_acquire);
        if (p != VK_NULL_HANDLE && p != _fast.placeholder && vk->destroy_pipeline) {
            vk->destroy_pipeline(RDNA4R.dev, p, NULL);
        }
        if (_fast.layout != VK_NULL_HANDLE && vk->destroy_pipeline_layout) {
            vk->destroy_pipeline_layout(RDNA4R.dev, _fast.layout, NULL);
        }
        if (_dsl[0] != VK_NULL_HANDLE && vk->destroy_descriptor_set_layout) {
            gm_v4_desc_buf_layout_forget(_dsl[0]);
            vk->destroy_descriptor_set_layout(RDNA4R.dev, _dsl[0], NULL);
        }
        if (_tessDsl != VK_NULL_HANDLE && vk->destroy_descriptor_set_layout) {
            vk->destroy_descriptor_set_layout(RDNA4R.dev, _tessDsl, NULL);
        }
        rdna4_argument_tables_destroy(&_argumentTables);
        if (vk->destroy_shader_module) {
            if (_vs != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _vs, NULL);
            if (_tcs != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _tcs, NULL);
            if (_tes != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _tes, NULL);
            if (_fs != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, _fs, NULL);
        }
        if (_rp != VK_NULL_HANDLE && vk->destroy_render_pass) {
            vk->destroy_render_pass(RDNA4R.dev, _rp, NULL);
        }
    }
    [_v5Variants removeAllObjects];
    _v5Variants = nil;
}

- (const rdna4x_v5_runtime_facts_t *)rdna4V5Facts {
    return &_v5Facts;
}

- (RDNA4RenderPipelineState *)rdna4V5VariantForJson:(NSData *)variantJson {
    if (!variantJson.length || !_specDesc || !_dev) return self;
    NSString *key = [[NSString alloc] initWithData:variantJson encoding:NSUTF8StringEncoding];
    if (!key.length) return self;
    [_lock lock];
    if (!_v5Variants) _v5Variants = [NSMutableDictionary dictionary];
    RDNA4RenderPipelineState *hit = _v5Variants[key];
    if (!hit) {
        NSError *ve = nil;
        hit = [[RDNA4RenderPipelineState alloc] initWithDevice:_dev
                                                    descriptor:_specDesc
                                                       options:0u
                                                    noFallback:NO
                                                   variantJson:variantJson
                                                         error:&ve];
        if (hit) {
            _v5Variants[key] = hit;
        } else if (ve) {
            RDNA4LOG_WARN("v5 render variant compilation skipped (%s): %s",
                          key.UTF8String ?: "", ve.localizedDescription.UTF8String ?: "refused");
        }
    }
    [_lock unlock];
    return hit ?: self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (VkPipeline)vkPipeline { return (VkPipeline)atomic_load_explicit(&_fast.vk_pipeline, memory_order_acquire); }
- (VkPipeline)rdna4VkPipelineForDynamicRendering:(BOOL)dynRender sampleLocations:(BOOL)wantSampleLoc {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real && real != self) {
        return [real rdna4VkPipelineForDynamicRendering:dynRender sampleLocations:wantSampleLoc];
    }
    if ([self rdna4IsMeshPipeline] || !_specDesc || !_dev) {
        return [self vkPipeline];
    }
    const BOOL needSL = (wantSampleLoc && RDNA4R.sampleLocationsExt &&
                         (RDNA4R.sampleLocationCounts & _pc.samples)) ? YES : NO;
    if (dynRender) {
        if (!needSL) {
            VkPipeline selfPipe = [self vkPipeline];
            if (_useDynamicRendering && !_useShaderObj && selfPipe != VK_NULL_HANDLE) {
                return selfPipe;
            }
            if (_fetch || !gm_dr_is_enabled(&RDNA4R.coreDev)) {
                return selfPipe;
            }
            [_lock lock];
            if (!_dynPipeVariant) {
                _dynPipeVariant = [[RDNA4RenderPipelineState alloc] initWithDevice:_dev
                                                                        descriptor:_specDesc
                                                                           options:RDNA4_PSO_OPT_NO_SHADER_OBJ
                                                                        noFallback:NO variantJson:_v5VariantJson error:NULL];
            }
            VkPipeline dp = _dynPipeVariant ? [_dynPipeVariant vkPipeline] : VK_NULL_HANDLE;
            [_lock unlock];
            return dp;
        }
        [_lock lock];
        if (!_slVariant) {
            _slVariant = [[RDNA4RenderPipelineState alloc] initWithDevice:_dev
                                                               descriptor:_specDesc
                                                                  options:(RDNA4_PSO_OPT_SAMPLE_LOC | RDNA4_PSO_OPT_NO_SHADER_OBJ)
                                                               noFallback:NO variantJson:_v5VariantJson error:NULL];
        }
        VkPipeline slPipe = _slVariant ? [_slVariant vkPipeline] : VK_NULL_HANDLE;
        [_lock unlock];
        return slPipe != VK_NULL_HANDLE ? slPipe : [self rdna4VkPipelineForDynamicRendering:YES sampleLocations:NO];
    }
    /* Legacy VkRenderPass (dynRender == NO): never bind a dynamic-rendering VkPipeline or
     * return VK_NULL_HANDLE from a shader-object PSO; lazily build a legacy VkRenderPass variant. */
    if (!needSL) {
        if (!_useDynamicRendering && !_useShaderObj) {
            return [self vkPipeline];
        }
        [_lock lock];
        if (!_legacyRpVariant) {
            _legacyRpVariant = [[RDNA4RenderPipelineState alloc] initWithDevice:_dev
                                                                     descriptor:_specDesc
                                                                        options:RDNA4_PSO_OPT_LEGACY_RP
                                                                     noFallback:NO variantJson:_v5VariantJson error:NULL];
        }
        VkPipeline lp = _legacyRpVariant ? [_legacyRpVariant vkPipeline] : VK_NULL_HANDLE;
        [_lock unlock];
        return lp;
    }
    [_lock lock];
    if (!_legacyRpSlVariant) {
        _legacyRpSlVariant = [[RDNA4RenderPipelineState alloc] initWithDevice:_dev
                                                                   descriptor:_specDesc
                                                                      options:(RDNA4_PSO_OPT_LEGACY_RP | RDNA4_PSO_OPT_SAMPLE_LOC)
                                                                   noFallback:NO variantJson:_v5VariantJson error:NULL];
    }
    VkPipeline lslPipe = _legacyRpSlVariant ? [_legacyRpSlVariant vkPipeline] : VK_NULL_HANDLE;
    [_lock unlock];
    return lslPipe != VK_NULL_HANDLE ? lslPipe : [self rdna4VkPipelineForDynamicRendering:NO sampleLocations:NO];
}
- (VkPipeline)vkPipelineForSampleLocations:(BOOL)wantSampleLoc {
    return [self rdna4VkPipelineForDynamicRendering:_useDynamicRendering sampleLocations:wantSampleLoc];
}
- (VkPipelineLayout)vkLayout { return _pl ?: _fast.layout; }
- (VkPipelineLayout)layout { return _pl ?: _fast.layout; }
- (VkDescriptorSetLayout)dsl:(uint32_t)stage { return stage < 2u ? _dsl[stage] : VK_NULL_HANDLE; }
- (BOOL)pushDesc { return _pushDesc; }
- (void)rdna4FillFast:(gm_render_pso_fast_t *)out { if (out) *out = _fast; }
- (BOOL)supportIndirectCommandBuffers { return _icb; }
- (uint64_t)rdna4ICBToken { return _icbToken; }
- (BOOL)rdna4ICBHasVsParams { return _icbHasVsParams; }
- (VkPipelineLayout)icbLayout { return _icbPl; }
- (VkDescriptorSetLayout)icbDsl:(uint32_t)stage { return stage < 2u ? _icbDsl[stage] : VK_NULL_HANDLE; }
- (VkDescriptorSetLayout)icbTessDsl { return _icbTessDsl; }
- (const RDNA4PB *)icbPbV { return _icbPbV; }
- (uint32_t)icbNpbV { return _icbNpbV; }
- (const RDNA4PB *)icbPbF { return _icbPbF; }
- (uint32_t)icbNpbF { return _icbNpbF; }
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err {
    if (err) *err = rdna4_err(49, @"GPU render ICB lowering is unavailable under ABI v4");
    return NO;
}
- (VkPipeline)icbPipelineForTopology:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk {
    NSNumber *k = @((uint64_t)topo | ((uint64_t)cull << 8) | ((uint64_t)front << 16) | ((uint64_t)dk << 24));
    [_lock lock];
    if (!_icbGpuReady) {
        [_lock unlock];
        return VK_NULL_HANDLE;
    }
    NSValue *v = _icbVariants[k];
    [_lock unlock];
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}
- (MTLRenderPipelineDescriptor *)rdna4BaseDescriptor {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real && real != self) return [real rdna4BaseDescriptor];
    return _specDesc;
}
- (BOOL)rdna4HasFragment { return _hasFrag; }
- (BOOL)rdna4HasDS { return _dsVk != VK_FORMAT_UNDEFINED; }
- (BOOL)rdna4HasDepth { return (_dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) != 0; }
- (BOOL)rdna4IsRenderFallback { return _isRenderFallback; }
- (BOOL)rdna4IsMeshPipeline { return NO; }
- (BOOL)rdna4IsTessellation { return _isTess; }
- (const rdna4_tess_cfg_t *)tessCfg { return &_tessCfg; }
- (VkDescriptorSetLayout)tessDsl { return _tessDsl; }
- (uint32_t)tessSet { return _tessSet; }
- (uint64_t)tessCacheKey { return _tessKey; }
- (const RDNA4PB *)pbV { return _pbV; }
- (uint32_t)npbV { return _npbV; }
- (const RDNA4PB *)pbF { return _pbF; }
- (uint32_t)npbF { return _npbF; }
- (const uint32_t *)needBindings { return _need; }
- (uint32_t)nNeed { return _nneed; }
- (const RDNA4ArgumentTables *)argumentTables { return &_argumentTables; }
- (const rdna4_argument_scan_reflection_plan *)scanPlanV { return &_scanV; }
- (const rdna4_argument_scan_reflection_plan *)scanPlanF { return &_scanF; }
- (id)reflection {
    [_lock lock];
    id r = _reflection;
    [_lock unlock];
    return r;
}
- (void)rdna4SetReflection:(id)reflection {
    [_lock lock];
    if (!_reflection) _reflection = reflection;
    [_lock unlock];
}
- (const uint32_t *)rdna4V4ConstexprIndices { return _v4ConstexprIdx; }
- (BOOL)fetch { return _fetch; }
- (BOOL)fetchUsesFeedbackLoop { return _fetchUsesFeedbackLoop; }
- (uint32_t)fetchMax { return _fetchMax; }
- (VkFormat)rdna4DSVk { return _dsVk; }
- (uint32_t)rdna4SampleCount { return _pc.samples ? _pc.samples : 1u; }
- (uint32_t)rdna4MaxVertexAmplificationCount { return _maxAmp ? _maxAmp : 1u; }
- (BOOL)rdna4IsV4 { return (_vbind != nil || _fbind != nil); }
- (BOOL)rdna4HasAddressRegistry { return _hasAddressRegistry; }
- (BOOL)rdna4HasDynamicVertexStride { return _hasDynStride; }
- (BOOL)rdna4UsesViewportWithCount { return _usesViewportWithCount; }
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan { return _vbind ? &_vbind->_plan : (_fbind ? &_fbind->_plan : NULL); }
- (RDNA4RenderPipelineState *)rdna4Real { return self; }
- (uint32_t)rdna4DSKey:(const RDNA4DSInfo *)dsi {
    if (!dsi) return 0u;
    uint32_t k = (dsi->write ? 1u : 0u) | ((uint32_t)dsi->cmp << 1);
    return k;
}

- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id)binaryFunction stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real && real != self) return [real functionHandleWithBinaryFunction:binaryFunction stage:stage];
    SEL sel = sel_registerName("rdna4Function");
    if (!binaryFunction || ![binaryFunction respondsToSelector:sel]) return nil;
    id<MTLFunction> fn = ((id<MTLFunction> (*)(id, SEL))objc_msgSend)(binaryFunction, sel);
    return fn ? [self functionHandleWithFunction:fn stage:stage] : nil;
}

- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real && real != self) return [real functionHandleWithFunction:function stage:stage];
    if (function && [function respondsToSelector:@selector(functionType)] &&
        [function functionType] == MTLFunctionTypeIntersection) {
        const rdna4rtr_ift_reflection_t *ir = (stage == MTLRenderStageVertex) ? &_rtV.ift :
            (stage == MTLRenderStageFragment) ? &_rtF.ift : NULL;
        return rdna4_rt_pipeline_function_handle(self, _dev, _iftOwnerToken, ir, function, (NSUInteger)stage);
    }
    const rdna4vft_reflection_t *r = (stage == MTLRenderStageVertex) ? &_vftV :
        (stage == MTLRenderStageFragment) ? &_vftF : NULL;
    return rdna4_vft_pipeline_handle(self, _dev, _vftOwnerToken, r, function, (NSUInteger)stage);
}

- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor
                                                               stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real && real != self) return [real newVisibleFunctionTableWithDescriptor:descriptor stage:stage];
    if (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment) return nil;
    const rdna4vft_reflection_t *r = (stage == MTLRenderStageVertex) ? &_vftV : &_vftF;
    return rdna4_vft_pipeline_new_table(self, _dev, _vftOwnerToken, r, descriptor, (NSUInteger)stage);
}

- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor
                                                                         stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real && real != self) return [real newIntersectionFunctionTableWithDescriptor:descriptor stage:stage];
    if (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment) return nil;
    const rdna4rtr_ift_reflection_t *ir = (stage == MTLRenderStageVertex) ? &_rtV.ift : &_rtF.ift;
    return rdna4_rt_pipeline_new_ift(self, _dev, _iftOwnerToken, ir, descriptor, (NSUInteger)stage);
}

@end
