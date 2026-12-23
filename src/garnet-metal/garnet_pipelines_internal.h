/*
 * garnet_pipelines_internal.h - Slim cross-TU ObjC declarations for render/compute
 * pipelines, descriptor bindings, dummy resources, and argument-scan helpers.
 */
#ifndef GARNET_PIPELINES_INTERNAL_H
#define GARNET_PIPELINES_INTERNAL_H

#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_null_shape.h"
#include "garnet_argument_scan.h"
#include "garnet_logstate.h"

#ifdef __OBJC__

typedef struct {
    VkPipeline pipe;
    VkPipelineLayout layout;
} RDNA4RenderHandles;

struct RDNA4RenderScratch {
    RDNA4StageState sv;
    RDNA4StageState sf;
    rdna4dc_enc dc;
};

@interface RDNA4ResourceBindings : NSObject {
@public
    VkDescriptorSetLayout _set0Layout;
    VkPipelineLayout _pipeLayout;
    rdna4x_v4_bind_plan_t _plan;
    BOOL _pushDesc;
    BOOL _useDescBuf;
    BOOL rtPrimDataTable;
}
@end

typedef struct {
    uint32_t samples;
    BOOL depthBias;
    BOOL alphaToCoverage;
    BOOL hasDS;
    uint32_t ndyn;
    VkDynamicState dyn[9];
    uint32_t nca;
    VkFormat caFmt[8];
    VkPipelineColorBlendAttachmentState blends[8];
} RDNA4RenderPipeCfg;

static inline BOOL rdna4pc_config(BOOL hasDepth, BOOL hasStencil,
                                  unsigned long sampleCount, int alphaToCov,
                                  uint32_t msMask, RDNA4RenderPipeCfg *out,
                                  const char **whyOut) {
    if (whyOut) *whyOut = NULL;
    if (!out) return NO;
    memset(out, 0, sizeof(*out));
    uint32_t sc = (uint32_t)(sampleCount ? sampleCount : 1ul);
    if (sc != 1u && sc != 2u && sc != 4u && sc != 8u) {
        if (whyOut) *whyOut = "unsupported raster sample count";
        return NO;
    }
    if (msMask && !(msMask & sc)) {
        if (whyOut) *whyOut = "sample count unsupported by device mask";
        return NO;
    }
    out->samples = sc;
    out->hasDS = (hasDepth || hasStencil) ? YES : NO;
    out->depthBias = hasDepth ? YES : NO;
    out->alphaToCoverage = alphaToCov ? YES : NO;
    uint32_t n = 0u;
    out->dyn[n++] = VK_DYNAMIC_STATE_VIEWPORT;
    out->dyn[n++] = VK_DYNAMIC_STATE_SCISSOR;
    out->dyn[n++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    if (hasDepth) out->dyn[n++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    if (hasStencil) {
        out->dyn[n++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
        out->dyn[n++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
        out->dyn[n++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
    }
    out->ndyn = n;
    return YES;
}

@interface RDNA4RenderPipelineState : _MTLRenderPipelineState {
@public
    id _dev;
    NSString *_lbl;
    NSLock *_lock;
    gm_render_pso_fast_t _fast;
    RDNA4ResourceBindings *_vbind;
    RDNA4ResourceBindings *_fbind;
    VkRenderPass _rp;
    VkPipelineLayout _pl;
    uint64_t _ownerToken;
    RDNA4RenderPipeCfg _pc;
    uint32_t _na;
    VkPipelineColorBlendAttachmentState _cba[8];
    NSMutableDictionary *_variants;
    NSMutableArray *_owned;
    BOOL _hasFrag;
    VkShaderModule _vs;
    VkShaderModule _tcs;
    VkShaderModule _tes;
    VkShaderModule _fs;
    char _vep[128];
    char _fep[128];
    BOOL _rastOff;
    BOOL _alphaToOne;
    BOOL _fetch;
    BOOL _fetchUsesFeedbackLoop;
    uint32_t _fetchMax;
    BOOL _icb;
    uint64_t _icbToken;
    BOOL _icbGpuReady;
    BOOL _icbHasVsParams;
    VkPipelineLayout _icbPl;
    VkDescriptorSetLayout _icbDsl[2];
    VkDescriptorSetLayout _icbTessDsl;
    VkShaderModule _icbVs;
    VkShaderModule _icbTes;
    VkShaderModule _icbFs;
    RDNA4PB *_icbPbV;
    uint32_t _icbNpbV;
    RDNA4PB *_icbPbF;
    uint32_t _icbNpbF;
    NSMutableDictionary *_icbVariants;
    MTLRenderPipelineDescriptor *_specDesc;
    RDNA4ArgumentTables _argumentTables;
    BOOL _hasAddressRegistry;
    BOOL _isTess;
    rdna4_tess_cfg_t _tessCfg;
    VkDescriptorSetLayout _tessDsl;
    uint32_t _tessSet;
    uint64_t _tessKey;
    VkFormat _dsVk;
    MTLPixelFormat _dpf;
    MTLPixelFormat _spf;
    VkImageAspectFlags _dsAsp;
    uint32_t _maxAmp;
    VkDescriptorSetLayout _dsl[2];
    RDNA4PB *_pbV;
    uint32_t _npbV;
    RDNA4PB *_pbF;
    uint32_t _npbF;
    uint32_t _need[32];
    uint32_t _nneed;
    rdna4_argument_scan_reflection_plan _scanV;
    rdna4_argument_scan_reflection_plan _scanF;
    uint32_t _pcs;
    VkShaderStageFlags _pcf;
    id _reflection;
    BOOL _pushDesc;
    BOOL _useDescBuf;
    BOOL _useDynamicRendering;
    BOOL _useShaderObj;
    BOOL _shaderObjLinked;
    BOOL _rasterizerDisabled;
    VkShaderEXT _vsShaderObj;
    VkShaderEXT _fsShaderObj;
    gm_so_vertex_input_t _soVertexInput;
    const gm_pm4_shader_entry_t *_pm4VsShader;
    const gm_pm4_shader_entry_t *_pm4PsShader;
    VkSampler _v4ConstexprSamps[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    uint32_t _v4ConstexprIdx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    rdna4vft_reflection_t _vftV;
    rdna4vft_reflection_t _vftF;
    uint64_t _vftOwnerToken;
    rdna4rtr_reflection_t _rtV;
    rdna4rtr_reflection_t _rtF;
    uint64_t _iftOwnerToken;
    BOOL _isRenderFallback;
    RDNA4RenderPipelineState *_slVariant;
    BOOL _logicOpEnabled;
    BOOL _logicOpFloatSkip;
    uint8_t _logicOp;
    BOOL _depthStencilWriteDisabled;
    BOOL _hasSampleMaskOverride;
    uint32_t _sampleMaskVal;
    BOOL _twoSideEnabled;
    BOOL _pointCoordLowerLeft;
    BOOL _pointSizeOutputVS;
    BOOL _openGLModeEnabled;
    BOOL _needsCustomBorderColorSamplers;
    rdna4x_v5_runtime_facts_t _v5Facts;
    uint32_t _psoColorMask;
    MTLPixelFormat _psoColorFmts[8];
    NSData *_v5VariantJson;
    NSMutableDictionary<NSString *, RDNA4RenderPipelineState *> *_v5Variants;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                    noFallback:(BOOL)nofb error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                       options:(NSUInteger)options noFallback:(BOOL)nofb error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                       options:(NSUInteger)options noFallback:(BOOL)nofb
                   variantJson:(NSData *)variantJson error:(NSError **)err;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)l;
- (VkPipeline)vkPipeline;
- (VkPipeline)vkPipelineForSampleLocations:(BOOL)wantSampleLoc;
- (VkPipelineLayout)vkLayout;
- (VkPipelineLayout)layout;
- (VkDescriptorSetLayout)dsl:(uint32_t)stage;
- (BOOL)pushDesc;
- (void)rdna4FillFast:(gm_render_pso_fast_t *)out GM_OBJC_DIRECT;
- (void)rdna4SetReflection:(id)reflection;
- (const uint32_t *)rdna4V4ConstexprIndices;
- (VkPipelineLayout)icbLayout;
- (VkDescriptorSetLayout)icbDsl:(uint32_t)stage;
- (VkDescriptorSetLayout)tessDsl;
- (VkDescriptorSetLayout)icbTessDsl;
- (uint32_t)tessSet;
- (BOOL)rdna4HasFragment GM_OBJC_DIRECT;
- (BOOL)rdna4HasDS;
- (BOOL)rdna4HasDepth;
- (BOOL)rdna4IsRenderFallback GM_OBJC_DIRECT;
- (BOOL)rdna4IsMeshPipeline;
- (BOOL)rdna4HasAddressRegistry;
- (const RDNA4PB *)pbV;
- (uint32_t)npbV;
- (const RDNA4PB *)pbF;
- (uint32_t)npbF;
- (const RDNA4PB *)icbPbV;
- (uint32_t)icbNpbV;
- (const RDNA4PB *)icbPbF;
- (uint32_t)icbNpbF;
- (const RDNA4ArgumentTables *)argumentTables;
- (id)reflection;
- (BOOL)fetch;
- (BOOL)fetchUsesFeedbackLoop;
- (uint32_t)fetchMax;
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err;
- (VkPipeline)icbPipelineForTopology:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)ds;
- (MTLRenderPipelineDescriptor *)rdna4BaseDescriptor GM_OBJC_DIRECT;
- (uint64_t)rdna4ICBToken;
- (BOOL)rdna4ICBHasVsParams GM_OBJC_DIRECT;
- (BOOL)rdna4IsV4;
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan;
- (RDNA4RenderPipelineState *)rdna4Real;
- (VkFormat)rdna4DSVk;
- (uint32_t)rdna4SampleCount;
- (BOOL)rdna4IsTessellation GM_OBJC_DIRECT;
- (const rdna4_tess_cfg_t *)tessCfg;
- (const uint32_t *)needBindings;
- (uint32_t)nNeed;
- (BOOL)supportIndirectCommandBuffers;
- (uint32_t)rdna4DSKey:(const RDNA4DSInfo *)dsi GM_OBJC_DIRECT;
- (BOOL)rdna4HasDynamicVertexStride GM_OBJC_DIRECT;
- (BOOL)rdna4UsesViewportWithCount GM_OBJC_DIRECT;
- (VkPipeline)rdna4VkPipelineForDynamicRendering:(BOOL)dynRender sampleLocations:(BOOL)wantSampleLoc GM_OBJC_DIRECT;
- (const rdna4x_v5_runtime_facts_t *)rdna4V5Facts;
- (RDNA4RenderPipelineState *)rdna4V5VariantForJson:(NSData *)variantJson;
@end

@interface RDNA4ComputePipelineState : NSObject {
@public
    id _dev;
    NSString *_lbl;
    gm_compute_pso_fast_t _fast;
    RDNA4ResourceBindings *_bind;
    uint32_t _nominalLocal[3];
    uint32_t _local[3];
    BOOL _noop;
    uint64_t _ownerToken;
    NSLock *_lock;
    NSMutableArray *_owned;
    NSMutableDictionary *_variants;
    NSMutableDictionary *_pm4Variants;
    NSMutableDictionary *_icbVariants;
    id _hsFn;
    RDNA4LinkCtx *_hsLk;
    _Atomic uintptr_t _realp;
    BOOL _icb;
    uint64_t _icbToken;
    BOOL _icbAllowFallback;
    BOOL _icbFoldsGroups;
    BOOL _icbGpuReady;
    BOOL _icbUsesV4Slots;
    id _icbFn;
    RDNA4LinkCtx *_icbLk;
    rdna4x_v4_bind_plan_t _icbV4Plan;
    VkShaderModule _icbSm;
    VkPipelineLayout _icbPl;
    VkDescriptorSetLayout _icbDsl;
    RDNA4PB *_icbPb;
    uint32_t _icbNpb;
    NSData *_icbSpv;
    BOOL _lumaWorkgroup;
    RDNA4WorkgroupSpec _wgSpec;
    NSData *_spv;
    char _ep[128];
    VkShaderModule _sm;
    VkPipelineLayout _pl;
    VkDescriptorSetLayout _dsl;
    VkDescriptorSetLayout _emptySet;
    RDNA4PB *_pb;
    uint32_t _npb;
    uint32_t _pcSize;
    uint32_t _pcOff;
    int _mode;
    BOOL _pushDesc;
    BOOL _hasAddressRegistry;
    BOOL _isV4;
    BOOL _tensorMatrix;
    BOOL _usesSubgroup;
    uint32_t _readonlyBufferSlots;
    uint64_t _storageSlots[2];
    BOOL _indirectStorageImages;
    rdna4x_v4_bind_plan_t _v4Plan;
    uint32_t _v4ConstexprIdx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    VkSampler _v4ConstexprSamps[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    RDNA4LogDictionary *_v4LogDict;
    garnet_mps_wmma_kernel_info_t _mpsWmma;
    gm_mlx_wmma_kernel_info_t _mlxWmma;
    RDNA4ArgumentTables _argumentTables;
    rdna4_argument_scan_reflection_plan _scan;
    rdna4vft_reflection_t _vft;
    uint64_t _vftOwnerToken;
    rdna4rtr_reflection_t _rt;
    uint64_t _iftOwnerToken;
    VkPipeline _tracePipeline;
    VkPipelineLayout _traceLayout;
    VkDescriptorSetLayout _traceDsl;
    BOOL _tracePushDesc;
    BOOL _traceUsesIFT;
    uint32_t _traceProfile;
    uint32_t _traceHitGroupCount;
    RDNA4Buffer *_traceSBT;
    VkStridedDeviceAddressRegionKHR _traceRegions[4];
    MTLComputePipelineReflection *_reflection;
    uint32_t _compiledLocals[32][3];
    uint32_t _nCompiledLocals;
    BOOL _useDescBuf;
    const gm_pm4_shader_entry_t *_pm4Shader;
    uint8_t _pm4Key[GM_PM4_SHA256_BYTES];
    BOOL _pm4KeyValid;
    id _ptgFn;
    RDNA4LinkCtx *_ptgLk;
    _Atomic uint8_t _ptgState; /* 0=untried, 1=ready, 2=refused/failed */
    BOOL _ptgGridTiles;
    BOOL _ptgPushDesc;
    BOOL _ptgUseDescBuf;
    BOOL _ptgIndirectStorageImages;
    BOOL _ptgHasSpvSha;
    uint64_t _ptgStorageSlots[2];
    uint64_t _ptgLayoutHash;
    uint8_t _ptgSpvSha[32];
    uint32_t _ptgConstexprIdx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    VkSampler _ptgConstexprSamps[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    rdna4x_v4_bind_plan_t _ptgV4Plan;
    NSData *_ptgSpv;
    char _ptgEp[128];
    VkShaderModule _ptgSm;
    VkShaderModule _ptgStorageAlphaModule;
    VkPipelineLayout _ptgPl;
    VkDescriptorSetLayout _ptgDsl;
    NSMutableDictionary *_ptgVariants;
    NSMutableArray<NSValue *> *_ptgOwnedVariants;
    rdna4x_v5_runtime_facts_t _v5Facts;
    id _compDesc;
    BOOL _isTile;
    uint32_t _tileColorMask;
    MTLPixelFormat _tileColorFmts[8];
    uint32_t _tileSampleCount;
    NSMutableDictionary<NSString *, id> *_v5Variants;
    /* Fold variant of a kernel without runtime facts, looked up per indirect dispatch: 0 unasked, 1 held, 2 refused. */
    RDNA4ComputePipelineState *_foldedPlain;
    _Atomic(uint8_t)           _foldedPlainState;
    _Atomic uint64_t _uid;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLComputePipelineDescriptor *)d
                       options:(NSUInteger)options error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev tileDescriptor:(id)d
                       options:(NSUInteger)options error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev function:(id)fn error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev function:(id)fn spv:(NSData *)spv meta:(NSDictionary *)meta fname:(NSString *)fname error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev function:(id)fn spv:(NSData *)spv metaData:(NSData *)metaData meta:(NSDictionary *)meta fname:(NSString *)fname error:(NSError **)err;
- (instancetype)initPlaceholderWithDevice:(id)device function:(id)fn;
- (id)device;
- (NSString *)label;
- (void)setLabel:(NSString *)labelText;
- (BOOL)supportIndirectCommandBuffers;
- (VkPipeline)vkPipeline;
- (VkPipelineLayout)vkLayout;
- (VkPipelineLayout)layout;
- (VkDescriptorSetLayout)dsl;
- (const RDNA4PB *)pb;
- (uint32_t)npb;
- (VkPipelineLayout)icbLayout;
- (VkDescriptorSetLayout)icbDsl;
- (VkPipeline)icbPipelineForLocal:(const uint32_t *)l;
- (const RDNA4PB *)icbPb;
- (uint32_t)icbNpb;
- (BOOL)rdna4ICBUsesV4Slots;
- (const rdna4x_v4_bind_plan_t *)rdna4ICBV4Plan;
- (BOOL)rdna4ICBAllowFallback GM_OBJC_DIRECT;
- (BOOL)rdna4ICBFoldsGroups GM_OBJC_DIRECT;
- (uint32_t)rdna4CopyCompiledLocals:(uint32_t (*)[3])outLocals maxCount:(uint32_t)maxCount GM_OBJC_DIRECT;
- (const uint32_t *)nominalLocal;
- (BOOL)noop;
- (BOOL)pushDesc;
- (const rdna4_argument_scan_reflection_plan *)scanPlan;
- (BOOL)rdna4HasAddressRegistry;
- (BOOL)rdna4IsV4;
- (BOOL)rdna4IsTensorMatrix GM_OBJC_DIRECT;
- (NSString *)rdna4MatmulPath;
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan;
- (const uint32_t *)rdna4V4ConstexprIndices;
- (RDNA4LogDictionary *)rdna4V4LogDict GM_OBJC_DIRECT;
- (const garnet_mps_wmma_kernel_info_t *)rdna4MpsWmmaInfo GM_OBJC_DIRECT;
- (const gm_mlx_wmma_kernel_info_t *)rdna4MlxWmmaInfo GM_OBJC_DIRECT;
- (uint32_t)pcSize;
- (uint32_t)pcOffset;
- (int)mode;
- (const RDNA4WorkgroupSpec *)rdna4WorkgroupSpec GM_OBJC_DIRECT;
- (BOOL)rdna4LumaWorkgroup GM_OBJC_DIRECT;
- (BOOL)rdna4IsCacheable GM_OBJC_DIRECT;
- (RDNA4ComputePipelineState *)rdna4Real;
- (BOOL)rdna4HotRebuild GM_OBJC_DIRECT;
- (void)rdna4EnableICBForDescriptor:(MTLComputePipelineDescriptor *)descriptor GM_OBJC_DIRECT;
- (BOOL)rdna4ValidateTensorMatrixBindings:(const RDNA4StageState *)st cb:(RDNA4CommandBuffer *)cb dev:(id)dev GM_OBJC_DIRECT;
- (void)rdna4SetReflection:(MTLComputePipelineReflection *)reflection;
- (id)reflection;
- (BOOL)rdna4TraceExtent:(const uint32_t *)grid local:(const uint32_t *)local exact:(BOOL)exact extent:(uint32_t *)extent GM_OBJC_DIRECT;
- (BOOL)rdna4TraceUsesIFT GM_OBJC_DIRECT;
- (BOOL)rdna4V4TraceCommand:(VkCommandBuffer)cmd cb:(RDNA4CommandBuffer *)cb dev:(id)dev stageState:(const RDNA4StageState *)st pushBuf:(const uint8_t *)pushBuf extent:(const uint32_t *)extent GM_OBJC_DIRECT;
- (VkPipeline)pipelineForLocal:(const uint32_t *)l;
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect;
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect threadgroupBytes:(NSUInteger)bytes;
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect threadgroupElems:(const uint32_t *)elems elemCount:(uint32_t)elemCount;
- (VkPipeline)rdna4V4PipelineForLocal:(const uint32_t[3])local multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLengths tgCount:(uint32_t)tgCount GM_OBJC_DIRECT;
- (VkPipeline)rdna4V4PipelineForLocal:(const uint32_t[3])local multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLengths tgCount:(uint32_t)tgCount sparseLo:(uint64_t)sparseLo sparseHi:(uint64_t)sparseHi storageAlpha:(BOOL)storageAlpha GM_OBJC_DIRECT;
- (BOOL)rdna4V4PreparePartialPlan:(const rdna4x_v4_bind_plan_t **)planOut
                           layout:(VkPipelineLayout *)layoutOut
                              dsl:(VkDescriptorSetLayout *)dslOut
                         pushDesc:(BOOL *)pushDescOut
                  indirectStorage:(BOOL *)indirectStorageOut
                     storageSlots:(const uint64_t **)storageSlotsOut
                 constexprIndices:(const uint32_t **)constexprIdxOut GM_OBJC_DIRECT;
- (VkPipeline)rdna4V4PartialPipelineForLocal:(const uint32_t[3])local multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLengths tgCount:(uint32_t)tgCount sparseLo:(uint64_t)sparseLo sparseHi:(uint64_t)sparseHi storageAlpha:(BOOL)storageAlpha GM_OBJC_DIRECT;
- (BOOL)rdna4V4PM4ExportForLocal:(const uint32_t[3])local multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLengths tgCount:(uint32_t)tgCount outInfo:(radv_darwin_compute_pm4_v1 *)outInfo GM_OBJC_DIRECT;
- (const RDNA4ArgumentTables *)argumentTables;
- (BOOL)rdna4IsTilePipeline;
- (const rdna4x_v5_runtime_facts_t *)rdna4V5Facts;
- (RDNA4ComputePipelineState *)rdna4V5VariantForJson:(NSData *)variantJson;
- (RDNA4ComputePipelineState *)rdna4FoldedPlainVariant;
@end

@interface RDNA4ComputePipelineState (RDNA4ComputeICBInternal)
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err;
- (uint64_t)rdna4ICBToken;
@end

/* Cross-TU pipeline, SPIR-V cache, dummy resource, and binding entry points. */
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_lookup(id fn, const char *role, NSError **err,
                                                NSString **fnameOut, NSDictionary **metaOut);
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_lookup_raw(id fn, const char *role, uint32_t flags,
                                                    NSError **err, NSString **fnameOut,
                                                    NSData **metaDataOut, NSDictionary **metaOut);
GARNET_INTERNAL_EXTERN NSDictionary *rdna4_meta_dict_for_sha(NSString *sha, NSData *metaJson);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_translate_compute_wide(id fn, RDNA4LinkCtx *lctx,
                                                             NSData **spvOut, NSData **metaDataOut,
                                                             NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_translate_compute_partial(id fn, RDNA4LinkCtx *lctx,
                                                                NSData **spvOut, NSData **metaDataOut,
                                                                NSDictionary **metaOut, NSError **err);
GARNET_INTERNAL_EXTERN NSData *rdna4_storage_alpha_shader(NSData *shader, NSError **err);
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_set(NSData *spv, uint32_t setIdx);
GARNET_INTERNAL_EXTERN VkShaderModule rdna4_spv_module(const void *spvBytes, size_t spvLen,
                                                       const char *label, NSError **err);
GARNET_INTERNAL_EXTERN VkFormat rdna4_vkvfmt(NSUInteger mtlFmt);
GARNET_INTERNAL_EXTERN NSDictionary *rdna4_meta_for_spv(NSData *spv);

GARNET_INTERNAL_EXTERN RDNA4Buffer *rdna4_dummy_buffer(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture_read(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture_write(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_null_texture(id dev, uint32_t shape);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_null_image(id dev, const rdna4ns_shape *shape);
GARNET_INTERNAL_EXTERN VkBufferView rdna4_dummy_null_texel(id dev, const rdna4ns_shape *shape, const char **whyOut);
GARNET_INTERNAL_EXTERN NSArray *rdna4_icb_compute_reg_for_device(id dev);
GARNET_INTERNAL_EXTERN RDNA4SamplerState *rdna4_dummy_sampler(id dev);

GARNET_INTERNAL_EXTERN VkDescriptorSetLayout rdna4_v4_bindless_layout(void);
GARNET_INTERNAL_EXTERN VkDescriptorSet rdna4_v4_bindless_set(void);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_texture(uint32_t slot, VkImageView view,
                                                            VkImageLayout layout, BOOL hasStorage);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_texture_ex(uint32_t slot, VkImageView sampledView,
                                                               VkImageLayout layout, VkImageView storageView, BOOL alphaInRed);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_texel(uint32_t slot, VkBufferView tv, BOOL writable);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_storage_slot(uint32_t slot, VkImageView storageView);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_sampler(uint32_t slot, VkSampler sampler);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_sampler_triad(uint32_t slot, VkSampler plain,
                                                                  VkSampler cmp, VkSampler intSmp);
GARNET_INTERNAL_EXTERN PFN_vkCmdSetDepthWriteEnable  rdna4_vkCmdSetDepthWriteEnable;
GARNET_INTERNAL_EXTERN PFN_vkCmdSetDepthCompareOp    rdna4_vkCmdSetDepthCompareOp;
GARNET_INTERNAL_EXTERN PFN_vkCmdSetStencilTestEnable rdna4_vkCmdSetStencilTestEnable;
GARNET_INTERNAL_EXTERN gm_db_set_kind_t gm_v4_plan_desc_buf_kind(const rdna4x_v4_bind_plan_t *plan);
GARNET_INTERNAL_EXTERN BOOL gm_v4_plan_uses_desc_buf(const rdna4x_v4_bind_plan_t *plan);
GARNET_INTERNAL_EXTERN BOOL gm_v4_dsl_uses_desc_buf(VkDescriptorSetLayout dsl, const rdna4x_v4_bind_plan_t *plan);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_set0_slice(RDNA4CommandBuffer *cb, VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                  VkPipelineLayout layout, uint32_t bufIdx, VkDeviceSize offset);
GARNET_INTERNAL_EXTERN BOOL gm_v4_fill_set0_desc_buf_slice(id dev,
                                                           VkDescriptorSetLayout dsl,
                                                           const rdna4x_v4_bind_plan_t *plan,
                                                           const gm_stage_slots_t *vSlots,
                                                           const gm_stage_slots_t *fSlots,
                                                           const gm_stage_slots_t *cSlots,
                                                           rdna4x_v4_stage_inputs_t *vIn,
                                                           rdna4x_v4_stage_inputs_t *fIn,
                                                           rdna4x_v4_stage_inputs_t *cIn,
                                                           gm_db_slice_t *outSlice,
                                                           uint32_t *outBufIdx);
GARNET_INTERNAL_EXTERN BOOL rdna4_v4_create_set0_and_layout(const rdna4x_v4_bind_plan_t *plan,
                                                            VkDescriptorSetLayout *dslOut,
                                                            VkPipelineLayout *layoutOut,
                                                            VkSampler *constexprSamps,
                                                            uint32_t *constexprIdx,
                                                            BOOL *pushDescOut,
                                                            NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4_v4_bind_set0(RDNA4CommandBuffer *cb, id dev, VkCommandBuffer cmd,
                                               VkPipelineBindPoint bp, VkPipelineLayout layout,
                                               VkDescriptorSetLayout dsl, BOOL pushDesc,
                                               const rdna4x_v4_bind_plan_t *plan,
                                               const RDNA4StageState *vSt, const RDNA4StageState *fSt,
                                               const RDNA4StageState *cSt);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_stage_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                  uint32_t stageKind, VkPipelineLayout layout,
                                                  const rdna4x_v4_bind_plan_t *plan,
                                                  const gm_stage_slots_t *slots,
                                                  const rdna4x_v4_stage_inputs_t *in);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_stage_set0_ex(RDNA4CommandBuffer *cb, id dev,
                                                     VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                     uint32_t stageKind, VkPipelineLayout layout,
                                                     VkDescriptorSetLayout dsl, BOOL usePush,
                                                     const rdna4x_v4_bind_plan_t *plan,
                                                     const gm_stage_slots_t *slots,
                                                     const rdna4x_v4_stage_inputs_t *in,
                                                     const id __unsafe_unretained *accelSlots);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_stage_set0_dirty(RDNA4CommandBuffer *cb, id dev,
                                                        VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                        uint32_t stageKind, VkPipelineLayout layout,
                                                        VkDescriptorSetLayout dsl, BOOL usePush,
                                                        const rdna4x_v4_bind_plan_t *plan,
                                                        const gm_stage_slots_t *slots,
                                                        const rdna4x_v4_stage_inputs_t *in,
                                                        const id __unsafe_unretained *accelSlots,
                                                        gm_draw_dirty_t *dd);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_render_set0(RDNA4CommandBuffer *cb, id dev,
                                                   VkCommandBuffer cmd, VkPipelineLayout layout,
                                                   VkDescriptorSetLayout dsl, BOOL usePush,
                                                   const rdna4x_v4_bind_plan_t *plan,
                                                   const gm_stage_slots_t *vSlots,
                                                   const gm_stage_slots_t *fSlots,
                                                   const rdna4x_v4_stage_inputs_t *vIn,
                                                   const rdna4x_v4_stage_inputs_t *fIn,
                                                   const id __unsafe_unretained *vAccelSlots,
                                                   const id __unsafe_unretained *fAccelSlots);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_render_set0_dirty(RDNA4CommandBuffer *cb, id dev,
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
                                                         gm_draw_cache_t *dc);
GARNET_INTERNAL_EXTERN BOOL gm_v4_bind_render_set0_dirty_ex(RDNA4CommandBuffer *cb, id dev,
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
                                                            gm_draw_cache_t *dc);
GARNET_INTERNAL_EXTERN BOOL rdna4_stage_dsl(const void *refl, uint32_t set, VkShaderStageFlags stage,
                                            NSDictionary *meta, VkDescriptorSetLayout *dslOut,
                                            void *pbOut, uint32_t *npbOut,
                                            NSMutableArray *ownedSamplers, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                                RDNA4Buffer *buf, uint64_t off);
GARNET_INTERNAL_EXTERN VkRenderPass rdna4_mk_rp(const VkFormat *colorFmts, uint32_t colorCount,
                                                VkFormat dsFmt, uint32_t samples);
GARNET_INTERNAL_EXTERN VkRenderPass rdna4_mk_rp_ex(const VkFormat *colorFmts, uint32_t colorCount,
                                                   VkFormat dsFmt, uint32_t samples, BOOL fetch);

GARNET_INTERNAL_EXTERN RDNA4ComputePipelineState *rdna4_compute_pso_cache_get(id dev, id fn);
GARNET_INTERNAL_EXTERN RDNA4ComputePipelineState *rdna4_compute_pso_cache_get_labeled(id dev, id fn, NSString *label);
GARNET_INTERNAL_EXTERN void rdna4_compute_pso_cache_put(id dev, id fn, RDNA4ComputePipelineState *pso);
GARNET_INTERNAL_EXTERN void rdna4_compute_pso_cache_put_labeled(id dev, id fn, NSString *label, RDNA4ComputePipelineState *pso);
GARNET_INTERNAL_EXTERN id rdna4_ba_compile_compute_state(id dev, id fn, NSData *spv, NSDictionary *meta,
                                                         NSString *fname, NSError **err);
GARNET_INTERNAL_EXTERN VkBlendFactor rdna4_bf(MTLBlendFactor f, BOOL *bad);
GARNET_INTERNAL_EXTERN NSData *rdna4_fragment_attachment_exports(NSData *shader, id attachments, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_alpha_attachment_blend(VkPipelineColorBlendAttachmentState *blend);
GARNET_INTERNAL_EXTERN VkBlendOp rdna4_bo(MTLBlendOperation op, BOOL *bad);
GARNET_INTERNAL_EXTERN rdna4_as_storage rdna4_argument_scan_storage(MTLStorageMode sm);
GARNET_INTERNAL_EXTERN const char *rdna4_argument_scan_status_name(rdna4_as_status st);
GARNET_INTERNAL_EXTERN BOOL rdna4_argument_scan_writable(NSSet *writable, id res);
GARNET_INTERNAL_EXTERN void rdna4_argument_scan_prepared_destroy(RDNA4ArgumentScanPrepared *scan);
GARNET_INTERNAL_EXTERN BOOL rdna4_argument_scan_plan_build(rdna4_argument_scan_reflection_plan *out,
                                                           NSDictionary *pre, NSDictionary *meta,
                                                           const char *stageLabel, NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4_argument_scan_prepare(RDNA4ArgumentScanPrepared *out,
                                                        const RDNA4StageState *const *stages,
                                                        size_t stageCount, NSSet *writable,
                                                        id dev, NSString **why);
GARNET_INTERNAL_EXTERN NSArray *rdna4nc_stage_arguments(id reflection, unsigned stage);
GARNET_INTERNAL_EXTERN void rdna4_each_tex(const void *pb, uint32_t npb, const RDNA4StageState *st, id dev,
                                           void (^cb)(RDNA4Texture *, VkImageLayout, BOOL));
GARNET_INTERNAL_EXTERN void rdna4_argument_stage_resources(NSMutableSet *resources, NSMutableSet *writable,
                                                           const void *pb, uint32_t npb,
                                                           const RDNA4StageState *st, id extra);
GARNET_INTERNAL_EXTERN void rdna4_gpl_prewarm_start(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_gpl_prewarm_v4_one(NSString *sha);

static inline VkColorComponentFlags gm_mtl_write_mask_to_vk(MTLColorWriteMask mask) {
    /* Metal 4 MTLColorWriteMaskUnspecialized (0x10) writes all RGBA channels. */
    if ((NSUInteger)mask == 0x10u) {
        return VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    }
    VkColorComponentFlags flags = 0u;
    if (mask & MTLColorWriteMaskRed)   flags |= VK_COLOR_COMPONENT_R_BIT;
    if (mask & MTLColorWriteMaskGreen) flags |= VK_COLOR_COMPONENT_G_BIT;
    if (mask & MTLColorWriteMaskBlue)  flags |= VK_COLOR_COMPONENT_B_BIT;
    if (mask & MTLColorWriteMaskAlpha) flags |= VK_COLOR_COMPONENT_A_BIT;
    return flags;
}

static inline uint32_t gm_fill_render_pass_deps(BOOL hasDS, BOOL fetch, VkSubpassDependency deps[3]) {
    const VkPipelineStageFlags dsStage = hasDS
        ? (VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT) : 0u;
    const VkAccessFlags dsWrite = hasDS ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0u;
    const VkAccessFlags dsRW = hasDS
        ? (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT) : 0u;
    deps[0] = (VkSubpassDependency){
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0u,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | dsStage |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | dsWrite |
                         VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         dsRW | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                         VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                         VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
    };
    deps[1] = (VkSubpassDependency){
        .srcSubpass = 0u,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | dsStage |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                        VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | dsWrite | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         dsRW | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                         VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                         VK_ACCESS_INDEX_READ_BIT,
    };
    if (!fetch && !RDNA4R.coreDev.feats.attachment_feedback_loop_layout) return 2u;
    deps[2] = (VkSubpassDependency){
        .srcSubpass = 0u,
        .dstSubpass = 0u,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                         VK_ACCESS_SHADER_READ_BIT |
                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT |
                           (RDNA4R.coreDev.feats.attachment_feedback_loop_layout
                               ? VK_DEPENDENCY_FEEDBACK_LOOP_BIT_EXT : 0u),
    };
    return 3u;
}

static inline VkAttachmentDescription gm_make_color_attachment_desc(VkFormat fmt, uint32_t samples) {
    VkAttachmentDescription d;
    memset(&d, 0, sizeof(d));
    VkImageLayout lay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    d.format = fmt;
    d.samples = (VkSampleCountFlagBits)samples;
    d.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    d.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    d.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    d.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    d.initialLayout = lay;
    d.finalLayout = lay;
    return d;
}

static inline VkAttachmentDescription gm_make_ds_attachment_desc(VkFormat fmt, uint32_t samples,
                                                                 BOOL hasDepth, BOOL hasStencil) {
    VkAttachmentDescription d;
    memset(&d, 0, sizeof(d));
    VkImageLayout lay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    d.format = fmt;
    d.samples = (VkSampleCountFlagBits)samples;
    d.loadOp = hasDepth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    d.storeOp = hasDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    d.stencilLoadOp = hasStencil ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    d.stencilStoreOp = hasStencil ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    d.initialLayout = lay;
    d.finalLayout = lay;
    return d;
}

#endif /* __OBJC__ */

#endif /* GARNET_PIPELINES_INTERNAL_H */
