/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tess.mm - Hidden-visibility Objective-C++ Tessellation
 * validation and GarnetNativeRenderCommandEncoder category over
 * gm_native_mesh_tess.{h,cpp}. Default-OFF via GARNET_NATIVE_TESS=1;
 * WindowServer always disabled.
 */
#import "gm_native_objc_tess.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render_encoder_internal.h"
#import <objc/runtime.h>
#include <simd/simd.h>

#include "gm_native_mesh_tess.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

__attribute__((visibility("hidden")))
@interface GarnetNativeTessEncoderState : NSObject
@property (nonatomic, strong, nullable) GarnetNativeBuffer *factorBuffer;
@property (nonatomic, assign) NSUInteger factorOffset;
@property (nonatomic, assign) NSUInteger factorInstanceStride;
@property (nonatomic, assign) float factorScale;
@end

@implementation GarnetNativeTessEncoderState
- (instancetype)init {
    self = [super init];
    if (self) _factorScale = 1.0f;
    return self;
}
@end

__attribute__((visibility("hidden")))
@interface GarnetNativeTessPipelineMetaObj : NSObject
@property (nonatomic, assign) gm::native::mtl::TessPipelineMeta meta;
@property (nonatomic, assign) std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
@end

@implementation GarnetNativeTessPipelineMetaObj
@end

namespace {

static char kTessStateAssocKey = 0;
static char kTessPipelineMetaAssocKey = 0;

static bool compile_and_upload_hs_variant(
    gm::native::mtl::GarnetDeviceCore &core,
    const struct radeon_info *radInfo,
    uint32_t patchType,
    uint32_t cpCount,
    uint32_t tcsNumPatches,
    uint32_t maxTessFactor,
    bool factorPerInstance,
    bool hasPatchIndexBuf,
    uint8_t patchIndexBytes,
    const gm::native::mtl::TessPipelineMeta &fetch,
    uint64_t &outCodeVA,
    uint32_t &outRsrc1,
    uint32_t &outRsrc2,
    uint32_t &outRsrc3,
    uint32_t &outRsrc4,
    NSError * _Nullable * _Nullable error) {
    outCodeVA = 0ull;
    outRsrc1 = 0u;
    outRsrc2 = 0u;
    outRsrc3 = 0u;
    outRsrc4 = 0u;

    GmTessCtrlPassthroughOptions hsOpts{};
    hsOpts.patch_type = patchType;
    hsOpts.control_point_count = cpCount;
    hsOpts.tcs_num_patches = tcsNumPatches;
    hsOpts.max_tess_factor = maxTessFactor;
    hsOpts.factor_per_instance = factorPerInstance;
    hsOpts.has_patch_index_buf = hasPatchIndexBuf;
    hsOpts.patch_index_bytes = patchIndexBytes;
    hsOpts.vertex_descriptor = fetch.vertex_descriptor.get();
    hsOpts.per_vertex_mask = fetch.per_vertex_mask;
    hsOpts.per_patch_mask = fetch.per_patch_mask;
    hsOpts.control_point_index_bytes = static_cast<uint8_t>(fetch.cp_index_type * 2u);
    hsOpts.instance_id_patch_slot = fetch.instance_id_patch_slot;
    hsOpts.record_asm = false;
    hsOpts.record_ir = false;

    gm_aco_compiled_shader hsCompiled =
        gm_mesa_compile_tess_ctrl_passthrough_gfx12(radInfo, hsOpts);
    if (!hsCompiled.ok || hsCompiled.code.empty()) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"GFX12 passthrough LS+HS compile failed: %s",
                                              hsCompiled.error.c_str()]);
        }
        return false;
    }

    std::string err;
    uint64_t hsCodeVA = 0ull;
    {
        std::lock_guard<std::mutex> gfxLock(core.gfxMutex);
        if (!gm::native::mtl::ensure_gfx_runner(core, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"NativeGfxRunner::init failed for HS: %s",
                                                  err.c_str()]);
            }
            return false;
        }
        if (!core.gfxRunner->upload_shader_isa(
                hsCompiled.code.data(), hsCompiled.code.size(), hsCodeVA, err) ||
            hsCodeVA == 0ull || (hsCodeVA & 0xFFull) != 0ull) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"HS ISA upload failed: %s", err.c_str()]);
            }
            return false;
        }
    }

    /* Exact GFX12 SPI_SHADER_PGM_RSRC1_HS / RSRC2_HS fields (Mesa gfx12.json):
     *   RSRC1_HS: [5:0]=VGPRS (wave32 gran 8), [19:12]=FLOAT_MODE,
     *             [25]=FWD_PROGRESS, [26]=WGP_MODE (must be 0),
     *             [29:28]=LS_VGPR_COMP_CNT (1 when factor_per_instance reads instance_id).
     *   RSRC2_HS: [0]=SCRATCH_EN, [5:1]=USER_SGPR (11), [26:18]=LDS_SIZE (512B gran). */
    const uint32_t vgprGran = (hsCompiled.wave_size == 64u) ? 4u : 8u;
    const uint32_t rawVgprs = std::max<uint32_t>(hsCompiled.config.num_vgprs, 1u);
    const uint32_t vgprsField = ((rawVgprs + vgprGran - 1u) / vgprGran) - 1u;
    const uint32_t ldsBlocks = (hsCompiled.config.lds_size + 511u) / 512u;
    /* The LS passes instance_id on for per-instance factors and per-instance patch data. */
    bool needsInstance = factorPerInstance || fetch.instance_id_patch_slot >= 0;
    if (fetch.vertex_descriptor) {
        for (const auto &a : fetch.vertex_descriptor->attributes) {
            if (a.attribute_index < 32u && (fetch.per_patch_mask & (1u << a.attribute_index)) &&
                a.buffer_index < kGmGfx12MaxVertexBuffers &&
                fetch.vertex_descriptor->layouts[a.buffer_index].step_function == GM_VERTEX_STEP_PER_INSTANCE) {
                needsInstance = true;
            }
        }
    }
    const uint32_t lsVgprCompCnt = needsInstance ? 1u : 0u;

    outCodeVA = hsCodeVA;
    outRsrc1 = (vgprsField & 0x3Fu) |
               ((hsCompiled.config.float_mode & 0xFFu) << 12u) |
               (1u << 25u) |              /* FWD_PROGRESS */
               (0u << 26u) |              /* WGP_MODE = 0 */
               ((lsVgprCompCnt & 0x3u) << 28u);
    outRsrc2 = (hsCompiled.config.scratch_bytes_per_wave > 0u ? 1u : 0u) |
               ((GmTessCtrlUserSgprLayout::kNumUserSgprs & 0x1Fu) << 1u) |
               ((ldsBlocks & 0x1FFu) << 18u);
    outRsrc3 = 0xFFFFFFFFu;
    outRsrc4 = (1u << 10u) | 0x3FFu;
    return true;
}

static bool ensure_hs_code_for_draw(GarnetNativeRenderPipelineState *pso,
                                    bool hasPatchIdxBuf,
                                    gm::native::mtl::TessPipelineMeta &meta,
                                    uint64_t &outCodeVA,
                                    uint32_t &outRsrc1,
                                    uint32_t &outRsrc2,
                                    uint32_t &outRsrc3,
                                    uint32_t &outRsrc4,
                                    NSError * _Nullable * _Nullable error) {
    if (!hasPatchIdxBuf) {
        outCodeVA = meta.hs_code_va;
        outRsrc1 = meta.hs_rsrc1;
        outRsrc2 = meta.hs_rsrc2;
        outRsrc3 = meta.hs_rsrc3;
        outRsrc4 = meta.hs_rsrc4;
        return outCodeVA != 0ull;
    }
    if (meta.hs_pidx_code_va != 0ull) {
        outCodeVA = meta.hs_pidx_code_va;
        outRsrc1 = meta.hs_pidx_rsrc1;
        outRsrc2 = meta.hs_pidx_rsrc2;
        outRsrc3 = meta.hs_pidx_rsrc3;
        outRsrc4 = meta.hs_pidx_rsrc4;
        return true;
    }
    GarnetNativeTessPipelineMetaObj *obj =
        objc_getAssociatedObject(pso, &kTessPipelineMetaAssocKey);
    if (!obj || !obj.core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                2, @"device core unavailable to compile patchIndexBuffer HS variant");
        }
        return false;
    }
    @synchronized (obj) {
        gm::native::mtl::TessPipelineMeta locked = obj.meta;
        if (locked.hs_pidx_code_va != 0ull) {
            meta = locked;
            outCodeVA = locked.hs_pidx_code_va;
            outRsrc1 = locked.hs_pidx_rsrc1;
            outRsrc2 = locked.hs_pidx_rsrc2;
            outRsrc3 = locked.hs_pidx_rsrc3;
            outRsrc4 = locked.hs_pidx_rsrc4;
            return true;
        }
        const struct radeon_info *radInfo = nullptr;
        {
            std::lock_guard<std::mutex> runLock(obj.core->runnerMutex);
            if (!obj.core->runner || !obj.core->runner->is_initialized()) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        2, @"runner unavailable for patchIndexBuffer HS compile");
                }
                return false;
            }
            radInfo = obj.core->runner->radeon_info();
        }
        if (!compile_and_upload_hs_variant(
                *obj.core, radInfo, locked.patch_type, locked.input_control_points,
                locked.tcs_num_patches, locked.max_tess_factor, locked.factor_per_instance,
                /*hasPatchIndexBuf=*/true, /*patchIndexBytes=*/4u, locked,
                outCodeVA, outRsrc1, outRsrc2, outRsrc3, outRsrc4, error)) {
            return false;
        }
        locked.hs_pidx_code_va = outCodeVA;
        locked.hs_pidx_rsrc1 = outRsrc1;
        locked.hs_pidx_rsrc2 = outRsrc2;
        locked.hs_pidx_rsrc3 = outRsrc3;
        locked.hs_pidx_rsrc4 = outRsrc4;
        obj.meta = locked;
        meta = locked;
        return true;
    }
}

static GarnetNativeTessEncoderState *get_tess_state(GarnetNativeRenderCommandEncoder *enc) {
    GarnetNativeTessEncoderState *st = objc_getAssociatedObject(enc, &kTessStateAssocKey);
    if (!st) {
        st = [[GarnetNativeTessEncoderState alloc] init];
        objc_setAssociatedObject(enc, &kTessStateAssocKey, st, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return st;
}

static uint32_t map_mtl_factor_format(MTLTessellationFactorFormat f, bool &ok) {
    ok = true;
    switch (f) {
    case MTLTessellationFactorFormatHalf: return 0u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_cp_index_type(MTLTessellationControlPointIndexType t, bool &ok) {
    ok = true;
    switch (t) {
    case MTLTessellationControlPointIndexTypeNone:   return 0u;
    case MTLTessellationControlPointIndexTypeUInt16: return 1u;
    case MTLTessellationControlPointIndexTypeUInt32: return 2u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_step_fn(MTLTessellationFactorStepFunction s, bool &ok) {
    ok = true;
    switch (s) {
    case MTLTessellationFactorStepFunctionConstant:               return 0u;
    case MTLTessellationFactorStepFunctionPerPatch:               return 1u;
    case MTLTessellationFactorStepFunctionPerInstance:            return 2u;
    case MTLTessellationFactorStepFunctionPerPatchAndPerInstance: return 3u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_winding(MTLWinding w, bool &ok) {
    ok = true;
    switch (w) {
    case MTLWindingClockwise:        return 0u;
    case MTLWindingCounterClockwise: return 1u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_partition(MTLTessellationPartitionMode m, bool &ok) {
    ok = true;
    switch (m) {
    case MTLTessellationPartitionModePow2:           return 0u;
    case MTLTessellationPartitionModeInteger:        return 1u;
    case MTLTessellationPartitionModeFractionalOdd:  return 2u;
    case MTLTessellationPartitionModeFractionalEven: return 3u;
    default: ok = false; return 0u;
    }
}

} // namespace

namespace gm::native::mtl {

BOOL validate_tess_render_descriptor(MTLRenderPipelineDescriptor *rpd,
                                     bool isWindowServer,
                                     NSError * _Nullable * _Nullable error) {
    if (!rpd) return YES;
    id vf = rpd.vertexFunction;
    MTLPatchType patchType = MTLPatchTypeNone;
    if (vf && [vf respondsToSelector:@selector(patchType)]) {
        patchType = [vf patchType];
    }
    NSInteger rawPatchCp = -1;
    if (vf && [vf respondsToSelector:@selector(patchControlPointCount)]) {
        rawPatchCp = [vf patchControlPointCount];
    }
    if (rawPatchCp < -1) {
        if (error) {
            *error = make_native_objc_error(
                5, @"MTLFunction patchControlPointCount must be >= -1");
        }
        return NO;
    }
    const bool hasPatchVertex = (patchType != MTLPatchTypeNone);
    const bool hasNonDefaultTess =
        hasPatchVertex ||
        rpd.maxTessellationFactor != 16u ||
        rpd.isTessellationFactorScaleEnabled ||
        rpd.tessellationFactorFormat != MTLTessellationFactorFormatHalf ||
        rpd.tessellationControlPointIndexType != MTLTessellationControlPointIndexTypeNone ||
        rpd.tessellationFactorStepFunction != MTLTessellationFactorStepFunctionConstant ||
        rpd.tessellationOutputWindingOrder != MTLWindingClockwise ||
        rpd.tessellationPartitionMode != MTLTessellationPartitionModePow2;

    bool fmtOk = true, idxOk = true, stepOk = true, windOk = true, partOk = true;
    gm::native::TessDescriptorValidationInput in{};
    in.max_tess_factor = static_cast<uint64_t>(rpd.maxTessellationFactor);
    in.factor_format = map_mtl_factor_format(rpd.tessellationFactorFormat, fmtOk);
    in.cp_index_type = map_mtl_cp_index_type(rpd.tessellationControlPointIndexType, idxOk);
    in.step_function = map_mtl_step_fn(rpd.tessellationFactorStepFunction, stepOk);
    in.winding = map_mtl_winding(rpd.tessellationOutputWindingOrder, windOk);
    in.partition_mode = map_mtl_partition(rpd.tessellationPartitionMode, partOk);
    if (rawPatchCp > static_cast<NSInteger>(gm::native::kTessMaxControlPoints)) {
        if (error) {
            *error = make_native_objc_error(
                5, @"MTLFunction patchControlPointCount exceeds 32");
        }
        return NO;
    }
    in.input_control_points = (rawPatchCp > 0) ? static_cast<uint32_t>(rawPatchCp) : 0u;

    if (!fmtOk || !idxOk || !stepOk || !windOk || !partOk) {
        if (error) {
            *error = make_native_objc_error(
                5, @"invalid MTLRenderPipelineDescriptor tessellation enum value");
        }
        return NO;
    }

    std::string err;
    const gm::native::MeshTessStatus st = gm::native::validate_tess_descriptor_params(in, &err);
    if (st != gm::native::MeshTessStatus::Ok) {
        if (error) {
            *error = make_native_objc_error(
                5, [NSString stringWithFormat:@"invalid tessellation descriptor (%s): %s",
                                              gm::native::mesh_tess_status_name(st), err.c_str()]);
        }
        return NO;
    }

    if (hasNonDefaultTess &&
        !gm::native::native_tess_ready(isWindowServer, std::getenv("GARNET_NATIVE_TESS"))) {
        if (error) {
            *error = make_native_objc_error(
                1, @"UNSUPPORTED: pure-native tessellation requires GARNET_NATIVE_TESS=1 (disabled on WindowServer)");
        }
        return NO;
    }
    return YES;
}

GmGfxCompiledPipeline compile_tess_render_pipeline(
    std::shared_ptr<GarnetDeviceCore> core,
    MTLRenderPipelineDescriptor *rpd,
    nir_shader *tesNir,
    nir_shader * _Nullable fsNir,
    const struct radeon_info *radInfo,
    const gm_native_gpu_profile_t &gpuProfile,
    const GmGfxCompileOptions &gfxOpts,
    TessPipelineMeta &outMeta,
    NSError * _Nullable * _Nullable error) {
    GmGfxCompiledPipeline empty{};
    outMeta = {};
    if (error) *error = nil;
    const bool isWs = is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        if (error) {
            *error = make_native_objc_error(
                1, @"UNSUPPORTED: pure-native tessellation requires GARNET_NATIVE_TESS=1 (disabled on WindowServer)");
        }
        empty.error = "tessellation disabled";
        return empty;
    }
    id vf = rpd ? rpd.vertexFunction : nil;
    if (!core || !rpd || !tesNir || !radInfo || !vf || ![vf respondsToSelector:@selector(patchType)]) {
        if (error) {
            *error = make_native_objc_error(5, @"invalid arguments for tessellation pipeline compile");
        }
        empty.error = "invalid tess compile args";
        return empty;
    }
    const MTLPatchType patchType = [vf patchType];
    gm::native::TessDomain domain = gm::native::TessDomain::Tri;
    uint32_t hsPatchType = 1u;
    uint32_t defaultCp = 3u;
    uint32_t vertsPerPrim = 3u;
    if (patchType == MTLPatchTypeTriangle) {
        domain = gm::native::TessDomain::Tri;
        hsPatchType = 1u;
        defaultCp = 3u;
        vertsPerPrim = 3u;
    } else if (patchType == MTLPatchTypeQuad) {
        domain = gm::native::TessDomain::Quad;
        hsPatchType = 2u;
        defaultCp = 4u;
        vertsPerPrim = 3u; /* GFX12 tessellator emits triangles for both Tri and Quad domains. */
    } else {
        if (error) {
            *error = make_native_objc_error(
                5, @"unsupported MTLPatchType for pure-native tessellation");
        }
        empty.error = "unsupported patchType";
        return empty;
    }
    NSInteger rawCp = -1;
    if ([vf respondsToSelector:@selector(patchControlPointCount)]) {
        rawCp = [vf patchControlPointCount];
    }
    const bool fixedCp = (rawCp > 0);
    const uint32_t cpCount = fixedCp ? static_cast<uint32_t>(rawCp) : (rawCp == 0 ? 1u : defaultCp);
    if (cpCount == 0u || cpCount > gm::native::kTessMaxControlPoints) {
        if (error) {
            *error = make_native_objc_error(
                5, @"tessellation patchControlPointCount must be in [1..32]");
        }
        empty.error = "invalid control point count";
        return empty;
    }

    bool idxOk = true, stepOk = true, windOk = true, partOk = true;
    const uint32_t cpIdxType = map_mtl_cp_index_type(rpd.tessellationControlPointIndexType, idxOk);
    const uint32_t stepFn = map_mtl_step_fn(rpd.tessellationFactorStepFunction, stepOk);
    const uint32_t windRaw = map_mtl_winding(rpd.tessellationOutputWindingOrder, windOk);
    const uint32_t partRaw = map_mtl_partition(rpd.tessellationPartitionMode, partOk);
    if (!idxOk || !stepOk || !windOk || !partOk) {
        if (error) {
            *error = make_native_objc_error(5, @"invalid tessellation descriptor enum value");
        }
        empty.error = "invalid tess enum";
        return empty;
    }
    if (rpd.maxTessellationFactor < 1u || rpd.maxTessellationFactor > 64u) {
        if (error) {
            *error = make_native_objc_error(
                5, @"MTLRenderPipelineDescriptor maxTessellationFactor must be in [1..64]");
        }
        empty.error = "invalid maxTessellationFactor";
        return empty;
    }
    const uint32_t maxTessFactor = static_cast<uint32_t>(rpd.maxTessellationFactor);
    const bool factorPerInstance = (stepFn == 2u || stepFn == 3u);
    const uint32_t factorPatchStride =
        (stepFn == 1u || stepFn == 3u) ? ((hsPatchType == 2u) ? 12u : 8u) : 0u;

    gm::native::TessPipelineConfig cfg{};
    cfg.domain = domain;
    switch (partRaw) {
    case 0u: cfg.partition_mode = gm::native::TessPartitionMode::Pow2; break;
    case 1u: cfg.partition_mode = gm::native::TessPartitionMode::Integer; break;
    case 2u: cfg.partition_mode = gm::native::TessPartitionMode::FractionalOdd; break;
    case 3u: cfg.partition_mode = gm::native::TessPartitionMode::FractionalEven; break;
    default: break;
    }
    cfg.output_winding = (windRaw == 0u) ? gm::native::TessOutputWinding::TriangleCw
                                         : gm::native::TessOutputWinding::TriangleCcw;
    cfg.input_control_points = cpCount;
    cfg.output_control_points = cpCount;
    cfg.min_tess_factor = 1.0f;
    cfg.max_tess_factor = static_cast<float>(maxTessFactor);
    cfg.hs_lds_bytes = 0u;
    cfg.hs_wave32 = true;
    cfg.gs_wave32 = gfxOpts.vs_requires_simdgroup_32;

    gm::native::TessEncodedRegs regs{};
    std::string rerr;
    if (gm::native::encode_tess_pipeline_regs(&gpuProfile, cfg, regs, &rerr) !=
        gm::native::MeshTessStatus::Ok || regs.patches_per_tg == 0u) {
        empty.ok = false;
        empty.error = rerr.empty() ? "encode_tess_pipeline_regs failed" : rerr;
        if (error) {
            *error = make_native_objc_error(5, [NSString stringWithUTF8String:empty.error.c_str()]);
        }
        return empty;
    }
    /* Control points and per-patch data travel off chip; both must fit one block. */
    const int instanceSlot = gm_mesa_lower_tes_instance_id(tesNir);
    if (instanceSlot == -2) {
        empty.error = "no patch slot left for [[instance_id]]";
        if (error) {
            *error = make_native_objc_error(5, [NSString stringWithUTF8String:empty.error.c_str()]);
        }
        return empty;
    }
    nir_shader_gather_info(tesNir, nir_shader_get_entrypoint(tesNir));
    const uint32_t perVertexMask = static_cast<uint32_t>(tesNir->info.inputs_read >> VARYING_SLOT_VAR0);
    const uint32_t perPatchMask = tesNir->info.patch_inputs_read;
    const uint32_t tcsNumPatches = gm_tess_patches_per_offchip_block(
        regs.patches_per_tg, cpCount, 32u - (perVertexMask ? __builtin_clz(perVertexMask) : 32u),
        32u - (perPatchMask ? __builtin_clz(perPatchMask) : 32u), gm::native::kTessOffchipBlockBytes);
    if (tcsNumPatches == 0u) {
        empty.error = "patch [[stage_in]] data exceeds one off-chip tessellation block";
        if (error) {
            *error = make_native_objc_error(5, [NSString stringWithUTF8String:empty.error.c_str()]);
        }
        return empty;
    }

    GmTessCompileOptions topts;
    topts.family = radInfo->family;
    topts.num_tess_patches = tcsNumPatches;
    topts.patch_control_points = cpCount;
    topts.num_vertices_per_primitive = vertsPerPrim;
    topts.color_formats = gfxOpts.color_formats;
    std::memcpy(topts.color_write_masks, gfxOpts.color_write_masks, sizeof(topts.color_write_masks));
    topts.raster_sample_count = gfxOpts.raster_sample_count;
    topts.sample_shading = gfxOpts.sample_shading;
    topts.alpha_to_coverage = gfxOpts.alpha_to_coverage;
    topts.alpha_to_one = gfxOpts.alpha_to_one;
    topts.enable_inline_buffer_sgprs = true;
    topts.tes_requires_simdgroup_32 = gfxOpts.vs_requires_simdgroup_32;
    topts.fs_requires_simdgroup_32 = gfxOpts.fs_requires_simdgroup_32;
    topts.rt_opts = gfxOpts.rt_opts;
    topts.record_asm = false;
    topts.record_ir = false;

    GmGfxCompiledPipeline compiled = gm_mesa_compile_tess_eval_gfx12(tesNir, fsNir, radInfo, topts);
    if (!compiled.ok) {
        if (error) {
            *error = make_native_objc_error(
                3, [NSString stringWithFormat:@"GFX12 tessellation compile failed: %s",
                                              compiled.error.c_str()]);
        }
        return compiled;
    }

    cfg.patches_per_tg = tcsNumPatches;
    cfg.gs_wave32 = (compiled.vs.wave_size == 32u);
    if (gm::native::encode_tess_pipeline_regs(&gpuProfile, cfg, regs, &rerr) !=
        gm::native::MeshTessStatus::Ok) {
        compiled.ok = false;
        compiled.error = rerr.empty() ? "encode_tess_pipeline_regs failed" : rerr;
        if (error) {
            *error = make_native_objc_error(5, [NSString stringWithUTF8String:compiled.error.c_str()]);
        }
        return compiled;
    }

    uint64_t hsCodeVA = 0ull;
    uint32_t hsR1 = 0u, hsR2 = 0u, hsR3 = 0u, hsR4 = 0u;
    outMeta.vertex_descriptor = std::make_shared<const GmVertexDescriptor>(gfxOpts.vertex_descriptor);
    outMeta.per_vertex_mask = perVertexMask;
    outMeta.per_patch_mask = perPatchMask & ~(instanceSlot >= 0 ? 1u << instanceSlot : 0u);
    outMeta.instance_id_patch_slot = instanceSlot;
    outMeta.cp_index_type = cpIdxType;
    if (!compile_and_upload_hs_variant(
            *core, radInfo, hsPatchType, cpCount, tcsNumPatches, maxTessFactor,
            factorPerInstance, /*hasPatchIndexBuf=*/false, /*patchIndexBytes=*/4u, outMeta,
            hsCodeVA, hsR1, hsR2, hsR3, hsR4, error)) {
        compiled.ok = false;
        compiled.error = "passthrough LS+HS compile/upload failed";
        return compiled;
    }

    outMeta.is_tess_pipeline = true;
    outMeta.config = cfg;
    outMeta.regs = regs;
    outMeta.patch_type = hsPatchType;
    outMeta.cp_index_type = cpIdxType;
    outMeta.input_control_points = cpCount;
    outMeta.tcs_num_patches = tcsNumPatches;
    outMeta.fixed_cp_count = fixedCp;
    outMeta.zero_control_points = rawCp == 0;
    outMeta.factor_per_instance = factorPerInstance;
    outMeta.factor_patch_stride = factorPatchStride;
    outMeta.max_tess_factor = maxTessFactor;
    outMeta.tcs_offchip_layout = 0u;
    outMeta.hs_code_va = hsCodeVA;
    outMeta.hs_rsrc1 = hsR1;
    outMeta.hs_rsrc2 = hsR2;
    outMeta.hs_rsrc3 = hsR3;
    outMeta.hs_rsrc4 = hsR4;
    return compiled;
}

void write_tess_fetch_table(const TessPipelineMeta &meta, void *table, uint64_t controlPointIndexVA,
                            const uint64_t *bufferVAs, const uint32_t *bufferLengths,
                            const uint32_t *dynamicStrides) {
    uint8_t *bytes = static_cast<uint8_t *>(table);
    std::memset(bytes, 0, kGmTessFetchTableBytes);
    std::memcpy(bytes, &controlPointIndexVA, sizeof(controlPointIndexVA));
    for (uint32_t b = 0u; meta.vertex_descriptor && b < kGmGfx12MaxVertexBuffers; ++b) {
        const GmVertexBufferLayout &layout = meta.vertex_descriptor->layouts[b];
        const uint32_t tail[2] = {bufferVAs[b] ? bufferLengths[b] : 0u,
                                  layout.dynamic_stride ? dynamicStrides[b] : layout.stride};
        std::memcpy(bytes + 16u + b * 16u, &bufferVAs[b], sizeof(uint64_t));
        std::memcpy(bytes + 24u + b * 16u, tail, sizeof(tail));
    }
}

void set_tess_pipeline_meta(GarnetNativeRenderPipelineState *pso,
                            std::shared_ptr<GarnetDeviceCore> core,
                            const TessPipelineMeta &meta) {
    if (!pso) return;
    GarnetNativeTessPipelineMetaObj *obj = [[GarnetNativeTessPipelineMetaObj alloc] init];
    obj.core = std::move(core);
    obj.meta = meta;
    objc_setAssociatedObject(pso, &kTessPipelineMetaAssocKey, obj, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

bool get_tess_pipeline_meta(GarnetNativeRenderPipelineState * _Nullable pso,
                            TessPipelineMeta &outMeta) {
    outMeta = {};
    if (!pso) return false;
    GarnetNativeTessPipelineMetaObj *obj =
        objc_getAssociatedObject(pso, &kTessPipelineMetaAssocKey);
    if (!obj || !obj.meta.is_tess_pipeline) return false;
    outMeta = obj.meta;
    return true;
}

} // namespace gm::native::mtl

/* Whether the factor buffer holds every entry a direct patch draw reads. Which
 * patches a patch index buffer names is only known to the GPU, so only one entry
 * per instance is required then. */
static bool tess_factor_range_fits(const gm::native::mtl::TessPipelineMeta &meta, uint64_t length,
                                   uint64_t offset, uint64_t instanceStride, uint64_t patchStart,
                                   uint64_t patchCount, uint64_t instanceCount, bool patchIndexed) {
    if (!patchCount || !instanceCount) return true;
    const uint64_t entry = meta.patch_type == 2u ? 12u : 8u;
    __uint128_t needed = entry;
    if (meta.factor_patch_stride && !patchIndexed)
        needed += static_cast<__uint128_t>(patchStart + patchCount - 1u) * meta.factor_patch_stride;
    if (meta.factor_per_instance)
        needed += static_cast<__uint128_t>(instanceCount - 1u) * instanceStride;
    return offset <= length && needed <= length - offset;
}

@implementation GarnetNativeRenderCommandEncoder (Tessellation)

- (void)setTessellationFactorBuffer:(nullable id)buffer
                             offset:(NSUInteger)offset
                     instanceStride:(NSUInteger)instanceStride {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: setTessellationFactorBuffer requires GARNET_NATIVE_TESS=1")];
        return;
    }
    GarnetNativeTessEncoderState *st = get_tess_state(self);
    if (!buffer) {
        st.factorBuffer = nil;
        st.factorOffset = 0u;
        st.factorInstanceStride = 0u;
        return;
    }
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTessellationFactorBuffer requires GarnetNativeBuffer")];
        return;
    }
    GarnetNativeBuffer *nb = static_cast<GarnetNativeBuffer *>(buffer);
    if (nb.device != self.device) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTessellationFactorBuffer device mismatch")];
        return;
    }
    std::string err;
    const gm::native::MeshTessStatus vst = gm::native::validate_tess_factor_buffer_binding(
        nb.gpuAddress, static_cast<uint64_t>(nb.length),
        static_cast<uint64_t>(offset), static_cast<uint64_t>(instanceStride), &err);
    if (vst != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"invalid tessellation factor buffer (%s): %s",
                                          gm::native::mesh_tess_status_name(vst), err.c_str()])];
        return;
    }
    st.factorBuffer = nb;
    st.factorOffset = offset;
    st.factorInstanceStride = instanceStride;
}

- (NSArray *)gmSaveTessFactorBinding {
    GarnetNativeTessEncoderState *st = get_tess_state(self);
    return @[ st.factorBuffer ?: (id)[NSNull null], @(st.factorOffset), @(st.factorInstanceStride) ];
}

- (void)gmRestoreTessFactorBinding:(NSArray *)saved {
    GarnetNativeTessEncoderState *st = get_tess_state(self);
    st.factorBuffer = saved[0] == [NSNull null] ? nil : saved[0];
    st.factorOffset = [saved[1] unsignedIntegerValue];
    st.factorInstanceStride = [saved[2] unsignedIntegerValue];
}

- (void)setTessellationFactorScale:(float)scale {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: setTessellationFactorScale requires GARNET_NATIVE_TESS=1")];
        return;
    }
    std::string err;
    if (gm::native::validate_tess_factor_scale(scale, &err) != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    get_tess_state(self).factorScale = scale;
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(nullable id)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: drawPatches requires GARNET_NATIVE_TESS=1")];
        return;
    }
    gm::native::TessDrawPatchesValidationInput in{};
    in.control_points_per_patch = static_cast<uint64_t>(numberOfPatchControlPoints ?: 1u);
    in.patch_start = static_cast<uint64_t>(patchStart);
    in.patch_count = static_cast<uint64_t>(patchCount);
    in.instance_count = static_cast<uint64_t>(instanceCount);
    in.base_instance = static_cast<uint64_t>(baseInstance);
    if (patchIndexBuffer) {
        if (![patchIndexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
            static_cast<GarnetNativeBuffer *>(patchIndexBuffer).device != self.device) {
            [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"drawPatches patchIndexBuffer invalid or device mismatch")];
            return;
        }
        GarnetNativeBuffer *pb = static_cast<GarnetNativeBuffer *>(patchIndexBuffer);
        in.has_patch_index_buffer = true;
        in.patch_index_va = pb.gpuAddress;
        in.patch_index_len = static_cast<uint64_t>(pb.length);
        in.patch_index_offset = static_cast<uint64_t>(patchIndexBufferOffset);
    }
    std::string err;
    const gm::native::MeshTessStatus st = gm::native::validate_draw_patches_args(in, &err);
    if (st != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"drawPatches rejected (%s): %s",
                                          gm::native::mesh_tess_status_name(st), err.c_str()])];
        return;
    }
    GarnetNativeRenderPipelineState *pso = [self gmActiveRenderPipeline];
    gm::native::mtl::TessPipelineMeta meta{};
    if (!gm::native::mtl::get_tess_pipeline_meta(pso, meta) || !meta.regs.valid) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawPatches requires a bound tessellation GarnetNativeRenderPipelineState")];
        return;
    }
    if (numberOfPatchControlPoints != (meta.zero_control_points ? 0u : meta.input_control_points)) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawPatches numberOfPatchControlPoints does not match compiled tessellation pipeline")];
        return;
    }
    GarnetNativeTessEncoderState *ts = get_tess_state(self);
    if (!ts.factorBuffer) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawPatches requires a non-nil tessellationFactorBuffer")];
        return;
    }
    {
        const gm::native::MeshTessStatus fst = gm::native::validate_tess_factor_buffer_binding(
            ts.factorBuffer.gpuAddress, static_cast<uint64_t>(ts.factorBuffer.length),
            static_cast<uint64_t>(ts.factorOffset), static_cast<uint64_t>(ts.factorInstanceStride),
            &err);
        if (fst != gm::native::MeshTessStatus::Ok) {
            [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"drawPatches tessFactorBuffer invalid (%s): %s",
                                              gm::native::mesh_tess_status_name(fst), err.c_str()])];
            return;
        }
    }
    if (!tess_factor_range_fits(meta, ts.factorBuffer.length, ts.factorOffset,
                                ts.factorInstanceStride, patchStart, patchCount, instanceCount,
                                patchIndexBuffer != nil)) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawPatches tessellationFactorBuffer is smaller than the draw reads")];
        return;
    }
    if (numberOfPatchControlPoints > UINT32_MAX || patchStart > UINT32_MAX ||
        patchCount > UINT32_MAX || instanceCount > UINT32_MAX || baseInstance > UINT32_MAX) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawPatches parameter exceeds uint32_t")];
        return;
    }

    uint64_t hsCodeVA = 0ull;
    uint32_t hsR1 = 0u, hsR2 = 0u, hsR3 = 0u, hsR4 = 0u;
    NSError *hsErr = nil;
    if (!ensure_hs_code_for_draw(pso, (patchIndexBuffer != nil), meta,
                                 hsCodeVA, hsR1, hsR2, hsR3, hsR4, &hsErr)) {
        [cb gmRecordEncodeError:hsErr ?: gm::native::mtl::make_native_objc_error(
            3, @"drawPatches failed to prepare GFX12 passthrough LS+HS shader")];
        return;
    }

    gm::native::NativeGfxDrawCall call{};
    call.kind = gm::native::NativeGfxDrawKind::TessPatches;
    call.prim_type = GM_NATIVE_PRIM_PATCH;
    call.instance_count = static_cast<uint32_t>(instanceCount);
    call.base_instance = static_cast<uint32_t>(baseInstance);
    /* Do not clobber GS_4 (tcs_offchip_layout) or GS_5 (ngg_state) on TES. */
    call.base_vtx_sh_reg = 0u;
    call.base_inst_sh_reg = 0u;
    call.has_tess_config = true;
    call.special().tess_regs = meta.regs;
    call.special().hs_code_va = hsCodeVA;
    call.special().hs_rsrc1 = hsR1;
    call.special().hs_rsrc2 = hsR2;
    call.special().hs_rsrc3 = hsR3;
    call.special().hs_rsrc4 = hsR4;
    call.special().tess_offchip_layout = meta.tcs_offchip_layout;
    call.special().tess_cp_count = meta.input_control_points;
    call.special().tess_patch_start = static_cast<uint32_t>(patchStart);
    call.special().tess_patch_count = static_cast<uint32_t>(patchCount);
    call.special().tess_factor_va = ts.factorBuffer.gpuAddress + ts.factorOffset;
    call.special().tess_patch_index_va = patchIndexBuffer
        ? (static_cast<GarnetNativeBuffer *>(patchIndexBuffer).gpuAddress + patchIndexBufferOffset)
        : 0ull;
    call.special().tess_factor_stride = meta.factor_per_instance ? static_cast<uint32_t>(ts.factorInstanceStride) : 0u;
    call.special().tess_factor_patch_stride = meta.factor_patch_stride;
    call.special().tess_factor_scale = ts.factorScale;

    NSMutableArray<GarnetNativeBuffer *> *retained = [NSMutableArray array];
    if (ts.factorBuffer) [retained addObject:ts.factorBuffer];
    if (patchIndexBuffer) [retained addObject:static_cast<GarnetNativeBuffer *>(patchIndexBuffer)];
    [self gmRecordTessDraw:call retainedBuffers:retained];
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(nullable id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: drawIndexedPatches requires GARNET_NATIVE_TESS=1")];
        return;
    }
    if (!controlPointIndexBuffer ||
        ![controlPointIndexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        static_cast<GarnetNativeBuffer *>(controlPointIndexBuffer).device != self.device) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches controlPointIndexBuffer invalid or device mismatch")];
        return;
    }
    gm::native::TessDrawPatchesValidationInput in{};
    in.control_points_per_patch = static_cast<uint64_t>(numberOfPatchControlPoints ?: 1u);
    in.patch_start = static_cast<uint64_t>(patchStart);
    in.patch_count = static_cast<uint64_t>(patchCount);
    in.instance_count = static_cast<uint64_t>(instanceCount);
    in.base_instance = static_cast<uint64_t>(baseInstance);
    if (patchIndexBuffer) {
        if (![patchIndexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
            static_cast<GarnetNativeBuffer *>(patchIndexBuffer).device != self.device) {
            [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"drawIndexedPatches patchIndexBuffer invalid or device mismatch")];
            return;
        }
        GarnetNativeBuffer *pb = static_cast<GarnetNativeBuffer *>(patchIndexBuffer);
        in.has_patch_index_buffer = true;
        in.patch_index_va = pb.gpuAddress;
        in.patch_index_len = static_cast<uint64_t>(pb.length);
        in.patch_index_offset = static_cast<uint64_t>(patchIndexBufferOffset);
    }
    GarnetNativeBuffer *cpb = static_cast<GarnetNativeBuffer *>(controlPointIndexBuffer);
    if (cpb.gpuAddress == 0ull ||
        static_cast<uint64_t>(controlPointIndexBufferOffset) > static_cast<uint64_t>(cpb.length) ||
        cpb.gpuAddress > UINT64_MAX - static_cast<uint64_t>(controlPointIndexBufferOffset)) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches controlPointIndexBuffer invalid or offset out of bounds")];
        return;
    }
    GarnetNativeRenderPipelineState *pso = [self gmActiveRenderPipeline];
    gm::native::mtl::TessPipelineMeta meta{};
    if (!gm::native::mtl::get_tess_pipeline_meta(pso, meta) || !meta.regs.valid) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawIndexedPatches requires a bound tessellation GarnetNativeRenderPipelineState")];
        return;
    }
    if (meta.cp_index_type != 1u && meta.cp_index_type != 2u) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches requires explicit controlPointIndexType (UInt16/UInt32)")];
        return;
    }
    if (numberOfPatchControlPoints != (meta.zero_control_points ? 0u : meta.input_control_points)) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches numberOfPatchControlPoints does not match compiled tessellation pipeline")];
        return;
    }
    const uint32_t cpIdxStride = (meta.cp_index_type == 2u) ? 4u : 2u;
    in.indexed_control_points = true;
    in.cp_index_va = cpb.gpuAddress;
    in.cp_index_len = static_cast<uint64_t>(cpb.length);
    in.cp_index_offset = static_cast<uint64_t>(controlPointIndexBufferOffset);
    in.cp_index_stride = cpIdxStride;
    std::string err;
    const gm::native::MeshTessStatus st = gm::native::validate_draw_patches_args(in, &err);
    if (st != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"drawIndexedPatches rejected (%s): %s",
                                          gm::native::mesh_tess_status_name(st), err.c_str()])];
        return;
    }
    GarnetNativeTessEncoderState *ts = get_tess_state(self);
    if (!ts.factorBuffer) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches requires a non-nil tessellationFactorBuffer")];
        return;
    }
    {
        const gm::native::MeshTessStatus fst = gm::native::validate_tess_factor_buffer_binding(
            ts.factorBuffer.gpuAddress, static_cast<uint64_t>(ts.factorBuffer.length),
            static_cast<uint64_t>(ts.factorOffset), static_cast<uint64_t>(ts.factorInstanceStride),
            &err);
        if (fst != gm::native::MeshTessStatus::Ok) {
            [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"drawIndexedPatches tessFactorBuffer invalid (%s): %s",
                                              gm::native::mesh_tess_status_name(fst), err.c_str()])];
            return;
        }
    }
    if (!tess_factor_range_fits(meta, ts.factorBuffer.length, ts.factorOffset,
                                ts.factorInstanceStride, patchStart, patchCount, instanceCount,
                                patchIndexBuffer != nil)) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches tessellationFactorBuffer is smaller than the draw reads")];
        return;
    }
    const uint64_t remIdxBytes = static_cast<uint64_t>(cpb.length) - static_cast<uint64_t>(controlPointIndexBufferOffset);
    const uint64_t maxIdxCount = remIdxBytes / cpIdxStride;
    const uint64_t idxCount = static_cast<uint64_t>(patchCount) * static_cast<uint64_t>(numberOfPatchControlPoints);
    if (numberOfPatchControlPoints > UINT32_MAX || patchStart > UINT32_MAX ||
        patchCount > UINT32_MAX || instanceCount > UINT32_MAX || baseInstance > UINT32_MAX ||
        idxCount == 0ull || idxCount > UINT32_MAX || idxCount > maxIdxCount) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches index count out of bounds or overflows uint32_t")];
        return;
    }

    uint64_t hsCodeVA = 0ull;
    uint32_t hsR1 = 0u, hsR2 = 0u, hsR3 = 0u, hsR4 = 0u;
    NSError *hsErr = nil;
    if (!ensure_hs_code_for_draw(pso, (patchIndexBuffer != nil), meta,
                                 hsCodeVA, hsR1, hsR2, hsR3, hsR4, &hsErr)) {
        [cb gmRecordEncodeError:hsErr ?: gm::native::mtl::make_native_objc_error(
            3, @"drawIndexedPatches failed to prepare GFX12 passthrough LS+HS shader")];
        return;
    }

    gm::native::NativeGfxDrawCall call{};
    call.kind = gm::native::NativeGfxDrawKind::TessIndexedPatches;
    call.prim_type = GM_NATIVE_PRIM_PATCH;
    call.index_type = (meta.cp_index_type == 2u) ? GM_NATIVE_INDEX_TYPE_U32 : GM_NATIVE_INDEX_TYPE_U16;
    call.index_va = cpb.gpuAddress + static_cast<uint64_t>(controlPointIndexBufferOffset);
    call.index_count = static_cast<uint32_t>(idxCount);
    call.max_index_count = static_cast<uint32_t>(std::min<uint64_t>(maxIdxCount, UINT32_MAX));
    call.instance_count = static_cast<uint32_t>(instanceCount);
    call.base_instance = static_cast<uint32_t>(baseInstance);
    /* Do not clobber GS_4 (tcs_offchip_layout) or GS_5 (ngg_state) on TES. */
    call.base_vtx_sh_reg = 0u;
    call.base_inst_sh_reg = 0u;
    call.has_tess_config = true;
    call.special().tess_regs = meta.regs;
    call.special().hs_code_va = hsCodeVA;
    call.special().hs_rsrc1 = hsR1;
    call.special().hs_rsrc2 = hsR2;
    call.special().hs_rsrc3 = hsR3;
    call.special().hs_rsrc4 = hsR4;
    call.special().tess_offchip_layout = meta.tcs_offchip_layout;
    call.special().tess_cp_count = meta.input_control_points;
    call.special().tess_patch_start = static_cast<uint32_t>(patchStart);
    call.special().tess_patch_count = static_cast<uint32_t>(patchCount);
    call.special().tess_factor_va = ts.factorBuffer.gpuAddress + ts.factorOffset;
    call.special().tess_patch_index_va = patchIndexBuffer
        ? (static_cast<GarnetNativeBuffer *>(patchIndexBuffer).gpuAddress + patchIndexBufferOffset)
        : 0ull;
    call.special().tess_factor_stride = meta.factor_per_instance ? static_cast<uint32_t>(ts.factorInstanceStride) : 0u;
    call.special().tess_factor_patch_stride = meta.factor_patch_stride;
    call.special().tess_factor_scale = ts.factorScale;

    NSMutableArray<GarnetNativeBuffer *> *retained = [NSMutableArray array];
    [retained addObject:cpb];
    if (ts.factorBuffer) [retained addObject:ts.factorBuffer];
    if (patchIndexBuffer) [retained addObject:static_cast<GarnetNativeBuffer *>(patchIndexBuffer)];
    [self gmRecordTessDraw:call retainedBuffers:retained];
}

- (void)gmDrawPatchesIndirect:(NSUInteger)cpCount
             patchIndexBuffer:(nullable id)patchIndexBuffer
       patchIndexBufferOffset:(NSUInteger)patchIndexOffset
                   indexBuffer:(nullable id)indexBuffer
             indexBufferOffset:(NSUInteger)indexOffset
                       indexed:(BOOL)indexed
                indirectBuffer:(id)indirectBuffer
          indirectBufferOffset:(NSUInteger)indirectOffset {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    auto fail = [&](NSString *why) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, why)];
    };
    auto bufferOk = [&](id b, NSUInteger off) {
        return [b isKindOfClass:GarnetNativeBuffer.class] &&
               static_cast<GarnetNativeBuffer *>(b).device == self.device &&
               off <= static_cast<GarnetNativeBuffer *>(b).length;
    };
    if (!bufferOk(indirectBuffer, indirectOffset) || (indirectOffset & 3u) ||
        static_cast<GarnetNativeBuffer *>(indirectBuffer).length - indirectOffset <
            sizeof(MTLDrawPatchIndirectArguments)) {
        fail(@"indirect patch draw: invalid indirectBuffer or offset");
        return;
    }
    if ((patchIndexBuffer && !bufferOk(patchIndexBuffer, patchIndexOffset)) ||
        (indexed && !bufferOk(indexBuffer, indexOffset))) {
        fail(@"indirect patch draw: invalid patch or control point index buffer");
        return;
    }
    GarnetNativeRenderPipelineState *pso = [self gmActiveRenderPipeline];
    gm::native::mtl::TessPipelineMeta meta{};
    const bool haveMeta = gm::native::mtl::get_tess_pipeline_meta(pso, meta);
    if (cpCount == 0 && meta.zero_control_points) cpCount = 1;
    if (!haveMeta || !meta.regs.valid ||
        cpCount != meta.input_control_points || cpCount == 0) {
        fail(@"indirect patch draw requires a matching tessellation pipeline");
        return;
    }
    if (indexed && meta.cp_index_type != 1u && meta.cp_index_type != 2u) {
        fail(@"drawIndexedPatches requires explicit controlPointIndexType (UInt16/UInt32)");
        return;
    }
    GarnetNativeTessEncoderState *ts = get_tess_state(self);
    std::string err;
    if (!ts.factorBuffer || gm::native::validate_tess_factor_buffer_binding(
                                ts.factorBuffer.gpuAddress, ts.factorBuffer.length, ts.factorOffset,
                                ts.factorInstanceStride, &err) != gm::native::MeshTessStatus::Ok) {
        fail(@"indirect patch draw requires a valid tessellation factor buffer");
        return;
    }
    uint64_t hsCodeVA = 0ull;
    uint32_t hsR1 = 0u, hsR2 = 0u, hsR3 = 0u, hsR4 = 0u;
    NSError *hsErr = nil;
    if (!ensure_hs_code_for_draw(pso, (patchIndexBuffer != nil), meta,
                                 hsCodeVA, hsR1, hsR2, hsR3, hsR4, &hsErr)) {
        [cb gmRecordEncodeError:hsErr ?: gm::native::mtl::make_native_objc_error(
            3, @"indirect patch draw failed to prepare the LS+HS shader")];
        return;
    }

    /* GPU-written arguments are clamped to what the bound buffers can feed. */
    const uint32_t cpStride = meta.cp_index_type == 2u ? 4u : 2u;
    uint64_t maxPatches = UINT32_MAX / cpCount;
    if (meta.factor_patch_stride)
        maxPatches = std::min<uint64_t>(maxPatches, (ts.factorBuffer.length - ts.factorOffset) /
                                                        meta.factor_patch_stride);
    if (patchIndexBuffer)
        maxPatches = std::min<uint64_t>(
            maxPatches,
            (static_cast<GarnetNativeBuffer *>(patchIndexBuffer).length - patchIndexOffset) / 4u);
    uint64_t maxIndices = 0;
    if (indexed) {
        maxIndices = (static_cast<GarnetNativeBuffer *>(indexBuffer).length - indexOffset) / cpStride;
        maxPatches = std::min<uint64_t>(maxPatches, maxIndices / cpCount);
    }
    const uint64_t instanceStride = meta.factor_per_instance ? ts.factorInstanceStride : 0u;
    const uint64_t factorBytes = std::min<uint64_t>(ts.factorBuffer.length - ts.factorOffset,
                                                    UINT32_MAX);
    if (factorBytes < (meta.patch_type == 2u ? 12u : 8u)) maxPatches = 0u;
    GarnetNativeBuffer *out = (GarnetNativeBuffer *)[(id<MTLDevice>)self.device
        newBufferWithLength:32 options:MTLResourceStorageModeShared];
    if (!out) {
        fail(@"indirect patch draw: argument buffer allocation failed");
        return;
    }
    gm::native::render_detail::PatchPrepass pre;
    pre.args = static_cast<GarnetNativeBuffer *>(indirectBuffer);
    pre.argsOffset = indirectOffset;
    pre.out = out;
    pre.controlPoints = static_cast<uint32_t>(cpCount);
    pre.maxPatches = static_cast<uint32_t>(maxPatches);
    pre.factorBytes = static_cast<uint32_t>(factorBytes);
    /* A patch index buffer's patch numbers are only known to the GPU. */
    pre.patchStride = patchIndexBuffer ? 0u : meta.factor_patch_stride;
    pre.entryBytes = meta.patch_type == 2u ? 12u : 8u;
    pre.instanceStride = static_cast<uint32_t>(std::min<uint64_t>(instanceStride, UINT32_MAX));
    pre.indexed = indexed;
    _patchPrepasses.push_back(pre);

    gm::native::NativeGfxDrawCall call{};
    call.kind = indexed ? gm::native::NativeGfxDrawKind::TessIndexedPatches
                        : gm::native::NativeGfxDrawKind::TessPatches;
    call.prim_type = GM_NATIVE_PRIM_PATCH;
    if (indexed) {
        call.index_type = meta.cp_index_type == 2u ? GM_NATIVE_INDEX_TYPE_U32 : GM_NATIVE_INDEX_TYPE_U16;
        call.index_va = static_cast<GarnetNativeBuffer *>(indexBuffer).gpuAddress + indexOffset;
        call.max_index_count = static_cast<uint32_t>(std::min<uint64_t>(maxIndices, UINT32_MAX));
    }
    call.special().tess_indirect_va = out.gpuAddress;
    call.is_indirect_hazard = true;
    call.has_tess_config = true;
    call.special().tess_regs = meta.regs;
    call.special().hs_code_va = hsCodeVA;
    call.special().hs_rsrc1 = hsR1;
    call.special().hs_rsrc2 = hsR2;
    call.special().hs_rsrc3 = hsR3;
    call.special().hs_rsrc4 = hsR4;
    call.special().tess_offchip_layout = meta.tcs_offchip_layout;
    call.special().tess_cp_count = static_cast<uint32_t>(cpCount);
    call.special().tess_factor_va = ts.factorBuffer.gpuAddress + ts.factorOffset;
    call.special().tess_patch_index_va = patchIndexBuffer
        ? static_cast<GarnetNativeBuffer *>(patchIndexBuffer).gpuAddress + patchIndexOffset
        : 0ull;
    call.special().tess_factor_stride = static_cast<uint32_t>(instanceStride);
    call.special().tess_factor_patch_stride = meta.factor_patch_stride;
    call.special().tess_factor_scale = ts.factorScale;

    NSMutableArray<GarnetNativeBuffer *> *retained = [NSMutableArray array];
    [retained addObject:out];
    [retained addObject:ts.factorBuffer];
    if (indexed) [retained addObject:static_cast<GarnetNativeBuffer *>(indexBuffer)];
    if (patchIndexBuffer) [retained addObject:static_cast<GarnetNativeBuffer *>(patchIndexBuffer)];
    [self gmRecordTessDraw:call retainedBuffers:retained];
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
          patchIndexBuffer:(nullable id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
            indirectBuffer:(id)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    [self gmDrawPatchesIndirect:numberOfPatchControlPoints patchIndexBuffer:patchIndexBuffer
         patchIndexBufferOffset:patchIndexBufferOffset indexBuffer:nil indexBufferOffset:0 indexed:NO
                 indirectBuffer:indirectBuffer indirectBufferOffset:indirectBufferOffset];
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
          patchIndexBuffer:(nullable id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
            indirectBuffer:(id)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    [self gmDrawPatchesIndirect:numberOfPatchControlPoints patchIndexBuffer:patchIndexBuffer
         patchIndexBufferOffset:patchIndexBufferOffset indexBuffer:controlPointIndexBuffer
              indexBufferOffset:controlPointIndexBufferOffset indexed:YES
                 indirectBuffer:indirectBuffer indirectBufferOffset:indirectBufferOffset];
}

@end

@implementation GarnetNativeRenderCommandEncoder (PatchPrepass)

- (void)gmEncodePatchPrepasses {
    if (_patchPrepasses.empty()) return;
    static NSString *const source = @R"(
#include <metal_stdlib>
using namespace metal;
/* p = control points, max patches, factor entry bytes, indexed;
 * f = factor buffer bytes, per-patch stride, per-instance stride */
kernel void gm_patch_args(device const uint *a [[buffer(0)]], device uint *o [[buffer(1)]],
                          constant uint4 &p [[buffer(2)]], constant uint4 &f [[buffer(3)]]) {
    uint count = a[0], instances = a[1], start = a[2];
    if (start > p.y || count > p.y - start) { count = 0; start = 0; }
    if (f.z && count) {
        /* The last instance's last patch must still lie in the factor buffer. */
        uint reach = f.y ? (start + count - 1) * f.y + p.z : p.z;
        instances = reach > f.x ? 0 : min(instances, (f.x - reach) / f.z + 1);
    }
    o[0] = count * p.x;
    o[1] = instances;
    o[2] = start * p.x;
    o[3] = p.w ? 0 : a[3];
    o[4] = a[3];
    o[5] = start;
})";
    id<MTLDevice> device = (id<MTLDevice>)self.device;
    static char key;
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = nil;
    @synchronized (device) {
        pipeline = objc_getAssociatedObject(device, &key);
        if (!pipeline) {
            id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
            id<MTLFunction> fn = [library newFunctionWithName:@"gm_patch_args"];
            if (fn) pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
            if (pipeline) objc_setAssociatedObject(device, &key, pipeline, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
    [_cmdBuf gmEndActiveEncoder:self];
    id<MTLComputeCommandEncoder> encoder =
        pipeline ? [(id<MTLCommandBuffer>)_cmdBuf computeCommandEncoder] : nil;
    if (!encoder) {
        [_cmdBuf gmRecordEncodeError:error ?: gm::native::mtl::make_native_objc_error(
            3, @"indirect patch draw: prepass unavailable")];
        return;
    }
    [encoder setComputePipelineState:pipeline];
    for (const auto &pre : _patchPrepasses) {
        const simd_uint4 p = simd_make_uint4(pre.controlPoints, pre.maxPatches, pre.entryBytes,
                                             pre.indexed ? 1u : 0u);
        const simd_uint4 f = simd_make_uint4(pre.factorBytes, pre.patchStride, pre.instanceStride, 0u);
        [encoder setBuffer:(id<MTLBuffer>)pre.args offset:pre.argsOffset atIndex:0];
        [encoder setBuffer:(id<MTLBuffer>)pre.out offset:0 atIndex:1];
        [encoder setBytes:&p length:sizeof(p) atIndex:2];
        [encoder setBytes:&f length:sizeof(f) atIndex:3];
        [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    }
    [encoder endEncoding];
    _patchPrepasses.clear();
}

@end
