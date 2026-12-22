/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_mesh.mm - Pure-native mesh-only MTLRenderPipelineState
 * (single GFX ring, no object/ACE stage). Compiles mesh + optional fragment
 * stages via NativeMetal-AMD (gm_mesa_compile_mesh_gfx12), supports 2-pass
 * primitive split (257..512 prims with max_output_vertices <= 256), and
 * enforces Footnote 10 rules across both descriptor flags and parsed AIR
 * reflection metadata (allows privateFunctions, rejects public/binary/group
 * linked functions, VFTs, and render RT). Zero Vulkan / zero SPIR-V.
 */
#import "gm_native_objc_mesh.h"
#import <objc/message.h>

#include "gm_air_metadata.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "gm_mtlb_parser.h"
#include "gm_native_inline_sampler.h"

#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/ac_gpu_info.h"
#include "util/ralloc.h"
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using MeshInlineSamplers = std::vector<std::array<uint32_t, 4>>;
static constexpr uint32_t kMeshStSampBase = 5120u;
static constexpr uint32_t kMeshStVtxStrideBase = 5632u;
static constexpr size_t kMeshInlineSamplerOffset =
    kMeshStSampBase + (gm::air::kGmInlineSamplerSlotBase - gm::air::kGmSamplerSlotBase) * 16u;
static_assert(kMeshInlineSamplerOffset + 16u * 16u <= kMeshStVtxStrideBase,
              "inline sampler table must fit before vertex stride table");

uint32_t collect_linked_fn_flags(id linkedObj) {
    if (!linkedObj) return 0u;
    uint32_t flags = 0u;
    if ([linkedObj respondsToSelector:@selector(functions)]) {
        NSArray *fns = [linkedObj performSelector:@selector(functions)];
        if (fns.count > 0) flags |= gm::native::mesh::kMeshFn10PublicFunctions;
    }
    if ([linkedObj respondsToSelector:@selector(binaryFunctions)]) {
        NSArray *bfns = [linkedObj performSelector:@selector(binaryFunctions)];
        if (bfns.count > 0) flags |= gm::native::mesh::kMeshFn10BinaryFunctions;
    }
    if ([linkedObj respondsToSelector:@selector(groups)]) {
        NSDictionary *grps = [linkedObj performSelector:@selector(groups)];
        if (grps.count > 0) flags |= gm::native::mesh::kMeshFn10Groups;
    }
    if ([linkedObj respondsToSelector:@selector(privateFunctions)]) {
        NSArray *pfns = [linkedObj performSelector:@selector(privateFunctions)];
        if (pfns.count > 0) flags |= gm::native::mesh::kMeshFn10PrivateFunctions;
    }
    return flags;
}

uint32_t collect_footnote10_flags(id desc) {
    uint32_t flags = 0u;
    if ([desc respondsToSelector:@selector(objectLinkedFunctions)]) {
        flags |= collect_linked_fn_flags([desc performSelector:@selector(objectLinkedFunctions)]);
    }
    if ([desc respondsToSelector:@selector(meshLinkedFunctions)]) {
        flags |= collect_linked_fn_flags([desc performSelector:@selector(meshLinkedFunctions)]);
    }
    if ([desc respondsToSelector:@selector(fragmentLinkedFunctions)]) {
        flags |= collect_linked_fn_flags([desc performSelector:@selector(fragmentLinkedFunctions)]);
    }
    if ([desc respondsToSelector:@selector(supportAddingObjectBinaryFunctions)]) {
        BOOL v = ((BOOL (*)(id, SEL))objc_msgSend)(
            desc, @selector(supportAddingObjectBinaryFunctions));
        if (v) flags |= gm::native::mesh::kMeshFn10SupportAddBinFns;
    }
    if ([desc respondsToSelector:@selector(supportAddingMeshBinaryFunctions)]) {
        BOOL v = ((BOOL (*)(id, SEL))objc_msgSend)(
            desc, @selector(supportAddingMeshBinaryFunctions));
        if (v) flags |= gm::native::mesh::kMeshFn10SupportAddBinFns;
    }
    if ([desc respondsToSelector:@selector(supportAddingFragmentBinaryFunctions)]) {
        BOOL v = ((BOOL (*)(id, SEL))objc_msgSend)(
            desc, @selector(supportAddingFragmentBinaryFunctions));
        if (v) flags |= gm::native::mesh::kMeshFn10SupportAddBinFns;
    }
    return flags;
}

uint32_t collect_meta_footnote10_flags(const gm::air::GmAirReflectionMeta &meta) {
    uint32_t flags = 0u;
    if (meta.rt_uses_vft || meta.rt_uses_indirect_vft) {
        flags |= gm::native::mesh::kMeshFn10VftMetadata;
    }
    if (meta.uses_rt || meta.ray_query_count > 0u ||
        meta.rt_uses_ift || meta.rt_uses_indirect_ift) {
        flags |= gm::native::mesh::kMeshFn10Raytracing;
    }
    for (const auto &b : meta.bindings) {
        if (b.kind == gm::air::GM_AIR_BIND_VISIBLE_FN_TABLE) {
            flags |= gm::native::mesh::kMeshFn10VftMetadata;
        } else if (b.kind == gm::air::GM_AIR_BIND_ACCEL_STRUCT ||
                   b.kind == gm::air::GM_AIR_BIND_INTERSECTION_FN_TABLE) {
            flags |= gm::native::mesh::kMeshFn10Raytracing;
        }
    }
    return flags;
}

bool compile_mesh_inline_samplers(const gm::native::NativeSurfaceContext &ctx,
                                  const gm::air::GmAirReflectionMeta &meta,
                                  MeshInlineSamplers &out,
                                  std::string &err) {
    out.clear();
    for (const auto &sampler : meta.inline_samplers) {
        gm::native::NativeSamplerDesc desc;
        if (sampler.desc_set != 0u ||
            sampler.desc_slot != gm::air::kGmInlineSamplerSlotBase + out.size() ||
            out.size() >= 16u || !gm::native::decode_inline_sampler(sampler, desc)) {
            err = "invalid AIR inline sampler or slot in mesh pipeline";
            return false;
        }
        if (!ctx.build_sampler_descriptor(desc, out.emplace_back().data(), err)) {
            return false;
        }
    }
    return true;
}

gm::native::MeshOutputTopology map_mesh_topology(uint32_t nir_prim) {
    switch (nir_prim) {
    case 0u: return gm::native::MeshOutputTopology::Point;
    case 1u: return gm::native::MeshOutputTopology::Line;
    default: return gm::native::MeshOutputTopology::Triangle;
    }
}

void fill_gfx_pso_from_mesh(const GmMeshCompiledPipeline &compiled,
                            uint64_t meshCodeVA,
                            uint64_t fsCodeVA,
                            uint32_t sampleCount,
                            gm_native_gfx_pipeline_state_t &outPso) {
    gm::native::mtl::Gfx12StageRsrcInput msRin;
    msRin.num_vgprs = std::max<uint32_t>(compiled.mesh.config.num_vgprs, 1u);
    msRin.num_sgprs = compiled.mesh.config.num_sgprs;
    msRin.num_user_sgprs = compiled.mesh.num_user_sgprs;
    msRin.float_mode = compiled.mesh.config.float_mode;
    msRin.wave_size = compiled.mesh.wave_size ? compiled.mesh.wave_size : 32u;
    msRin.lds_bytes = compiled.mesh.config.lds_size;
    msRin.scratch_bytes_per_wave = compiled.mesh.config.scratch_bytes_per_wave;
    msRin.is_pixel_shader = false;
    msRin.has_attr_ring = (compiled.io_link.vs_out_count > 0u);
    msRin.gs_vgpr_comp_cnt = 1u;
    msRin.es_vgpr_comp_cnt = 1u;
    gm::native::mtl::Gfx12StageRsrcRegs msRegs = {};
    gm::native::mtl::encode_gfx12_stage_rsrc(msRin, msRegs);

    gm::native::mtl::Gfx12StageRsrcRegs fsRegs = {};
    if (fsCodeVA != 0ull) {
        gm::native::mtl::Gfx12StageRsrcInput fsRin;
        fsRin.num_vgprs = std::max<uint32_t>(compiled.fs.config.num_vgprs, 1u);
        fsRin.num_sgprs = compiled.fs.config.num_sgprs;
        fsRin.num_user_sgprs = compiled.fs.num_user_sgprs;
        fsRin.float_mode = compiled.fs.config.float_mode;
        fsRin.wave_size = compiled.fs.wave_size ? compiled.fs.wave_size : 32u;
        fsRin.scratch_bytes_per_wave = compiled.fs.config.scratch_bytes_per_wave;
        fsRin.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
        fsRin.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
        fsRin.is_pixel_shader = true;
        fsRin.load_provoking_vtx = compiled.io_link.fs_uses_load_provoking_vtx;
        gm::native::mtl::encode_gfx12_stage_rsrc(fsRin, fsRegs);
    }

    outPso = {};
    outPso.gs_code_va = meshCodeVA;
    outPso.gs_rsrc1 = msRegs.rsrc1;
    outPso.gs_rsrc2 = msRegs.rsrc2;
    outPso.gs_rsrc3 = msRegs.rsrc3;
    outPso.gs_rsrc4 = msRegs.rsrc4;
    outPso.gs_wave32 = (msRin.wave_size == 32u);

    outPso.ps_code_va = fsCodeVA;
    outPso.ps_rsrc1 = fsRegs.rsrc1;
    outPso.ps_rsrc2 = fsRegs.rsrc2;
    outPso.ps_rsrc3 = fsRegs.rsrc3;
    outPso.ps_rsrc4 = fsRegs.rsrc4;
    outPso.ps_wave32 = (compiled.fs.wave_size == 32u);

    outPso.spi_gs_out_config_ps = compiled.io_link.spi_vs_out_config;
    outPso.spi_shader_idx_format = 1u;
    outPso.spi_shader_pos_format =
        compiled.io_link.spi_shader_pos_format ? compiled.io_link.spi_shader_pos_format : 4u;
    outPso.spi_shader_z_format = compiled.io_link.spi_shader_z_format;
    outPso.spi_shader_col_format = compiled.io_link.spi_shader_col_format;
    outPso.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    outPso.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    outPso.spi_ps_in_control = compiled.io_link.spi_ps_in_control;
    outPso.pa_cl_vs_out_cntl = compiled.io_link.pa_cl_vs_out_cntl;
    outPso.raster_samples = sampleCount ? sampleCount : 1u;
    outPso.num_ps_inputs = std::min<uint32_t>(compiled.io_link.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < outPso.num_ps_inputs; ++i) {
        outPso.spi_ps_input_cntl[i] = compiled.io_link.ps_input_map[i];
    }
    outPso.vgt_gs_instance_cnt = (1u << 2u);
    outPso.vgt_primitiveid_en = compiled.io_link.vs_exports_prim_id ? 1u : 0u;
}

} // namespace

@implementation GarnetNativeMeshRenderPipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    __weak GarnetDevice *_device;
    NSString *_label;
    NSUInteger _maxThreadsPerMeshTG;
    NSUInteger _meshExecWidth;
    NSUInteger _maxThreadsPerObjectTG;
    NSUInteger _objectExecWidth;
    BOOL _hasObjectStage;
    gm::native::NativeGfxDrawCall::TaskShaderState _taskShaderState;
    MeshInlineSamplers _objectInlineSamplers;
    BOOL _objectUsesStageTable;
    uint32_t _objectThreads[3];
    uint32_t _payloadMemoryLength;
    uint32_t _objectLdsBytes;
    gm_native_gfx_pipeline_state_t _gfxPso;
    gm_native_gfx_pipeline_state_t _pass1GfxPso;
    BOOL _hasPass1;
    gm::native::MeshDispatchPlan _basePlan;
    gm_native_gfx_blend_state_t _blends[gm::native::mtl::kGfx12MaxColorTargets];
    MeshInlineSamplers _meshInlineSamplers;
    MeshInlineSamplers _fsInlineSamplers;
    BOOL _hasFragment;
    BOOL _meshUsesStageTable;
    BOOL _fsUsesStageTable;
    uint8_t _fsInlineCount;
    uint8_t _fsInlineSlots[8];
    BOOL _alphaToCoverage;
    BOOL _alphaToOne;
    BOOL _fsUsesDiscard;
    BOOL _fsWritesDepth;
    BOOL _fsWritesStencil;
    uint32_t _meshThreads[3];
    uint32_t _maxOutputVerts;
    uint32_t _maxOutputPrims;
    uint32_t _meshLdsBytes;
    uint32_t _maxScratchBytesPerWave;
    BOOL _needsScratchRing;
    gm::native::MeshOutputTopology _topology;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) return nil;
    if (!gm::native::mesh::native_mesh_enabled(std::getenv("GARNET_NATIVE_MESH"))) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, @"mesh pipelines disabled via GARNET_NATIVE_MESH=0");
        }
        return nil;
    }
    if (!core || !device || !descriptor) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid mesh pipeline descriptor or device");
        }
        return nil;
    }
    if (@available(macOS 13.0, *)) {
        if (![descriptor isKindOfClass:[MTLMeshRenderPipelineDescriptor class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"expected MTLMeshRenderPipelineDescriptor");
            }
            return nil;
        }
    } else {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, @"UNSUPPORTED: mesh pipelines require macOS 13.0+");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _hasPass1 = NO;
    _hasObjectStage = NO;
    _meshExecWidth = 32u;
    _objectExecWidth = 32u;
    _maxThreadsPerObjectTG = 0u;
    _objectUsesStageTable = NO;
    _payloadMemoryLength = 0u;
    _objectLdsBytes = 0u;
    _taskShaderState = {};
    _objectThreads[0] = 0u; _objectThreads[1] = 0u; _objectThreads[2] = 0u;
    std::memset(_blends, 0, sizeof(_blends));
    std::memset(_fsInlineSlots, 0, sizeof(_fsInlineSlots));
    _meshThreads[0] = 32u; _meshThreads[1] = 1u; _meshThreads[2] = 1u;
    _topology = gm::native::MeshOutputTopology::Triangle;

    id objFn = [descriptor respondsToSelector:@selector(objectFunction)]
                   ? [descriptor performSelector:@selector(objectFunction)]
                   : nil;
    id meshFn = [descriptor respondsToSelector:@selector(meshFunction)]
                    ? [descriptor performSelector:@selector(meshFunction)]
                    : nil;
    id fragFn = [descriptor respondsToSelector:@selector(fragmentFunction)]
                    ? [descriptor performSelector:@selector(fragmentFunction)]
                    : nil;
    if ([descriptor respondsToSelector:@selector(label)]) {
        NSString *lbl = [descriptor performSelector:@selector(label)];
        if (lbl) _label = [lbl copy];
    }

    gm::native::mesh::MeshObjectPipelineDescInput objIn{};
    objIn.has_object_function = (objFn != nil);
    objIn.has_mesh_function = (meshFn != nil);
    objIn.has_fragment_function = (fragFn != nil);
    objIn.footnote10_flags = collect_footnote10_flags(descriptor);

    NSUInteger reqMaxMeshThreads = 0u;
    if ([descriptor respondsToSelector:@selector(maxTotalThreadsPerMeshThreadgroup)]) {
        reqMaxMeshThreads = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(maxTotalThreadsPerMeshThreadgroup));
    }
    objIn.max_threads_per_mesh_tg =
        reqMaxMeshThreads ? static_cast<uint32_t>(reqMaxMeshThreads) : 256u;

    NSUInteger reqMaxObjThreads = 0u;
    if ([descriptor respondsToSelector:@selector(maxTotalThreadsPerObjectThreadgroup)]) {
        reqMaxObjThreads = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(maxTotalThreadsPerObjectThreadgroup));
    }
    if (objFn != nil) {
        if (!gm::native::mesh::native_mesh_object_ready(
                gm::native::mtl::is_current_process_window_server(),
                std::getenv("GARNET_NATIVE_MESH"),
                std::getenv("GARNET_NATIVE_MESH_OBJECT"))) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    1, @"UNSUPPORTED: objectFunction pipelines require GARNET_NATIVE_MESH_OBJECT=1");
            }
            return nil;
        }
        objIn.max_threads_per_object_tg =
            reqMaxObjThreads ? static_cast<uint32_t>(reqMaxObjThreads) : 1024u;
    }
    if ([descriptor respondsToSelector:@selector(payloadMemoryLength)]) {
        const NSUInteger plen = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(payloadMemoryLength));
        objIn.payload_memory_length = static_cast<uint32_t>(std::min<NSUInteger>(plen, UINT32_MAX));
    }
    if ([descriptor respondsToSelector:@selector(maxTotalThreadgroupsPerMeshGrid)]) {
        objIn.max_total_threadgroups_per_mesh_grid = static_cast<uint64_t>(
            ((NSUInteger (*)(id, SEL))objc_msgSend)(
                descriptor, @selector(maxTotalThreadgroupsPerMeshGrid)));
    }

    /* Pre-check object/mesh/payload/Footnote 10 before touching AIR lowering. */
    std::string verr;
    objIn.max_output_vertices = 1u;
    objIn.max_output_primitives = 1u;
    if (!gm::native::mesh::validate_mesh_object_pipeline_desc(objIn, verr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:verr.c_str()]);
        }
        return nil;
    }

    if ((objFn && ![objFn isKindOfClass:[GarnetNativeFunction class]]) ||
        ![meshFn isKindOfClass:[GarnetNativeFunction class]] ||
        (fragFn && ![fragFn isKindOfClass:[GarnetNativeFunction class]])) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"object/mesh/fragment functions must belong to GarnetDevice");
        }
        return nil;
    }
    if ([descriptor respondsToSelector:@selector(alphaToCoverageEnabled)]) {
        _alphaToCoverage = ((BOOL (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(alphaToCoverageEnabled));
    }
    if ([descriptor respondsToSelector:@selector(alphaToOneEnabled)]) {
        _alphaToOne = ((BOOL (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(alphaToOneEnabled));
    }

    uint32_t sampleCount = 1u;
    if ([descriptor respondsToSelector:@selector(rasterSampleCount)]) {
        const NSUInteger sc = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(rasterSampleCount));
        if (sc > 0u) sampleCount = static_cast<uint32_t>(sc);
    }

    /* Validate full blend factors, ops, write masks, and attachment formats. */
    gm::native::mtl::RenderPipelineDescInput rpdIn;
    rpdIn.has_vertex_function = true; /* Reuse shared color-attachment blend validator */
    rpdIn.vertex_function_type = static_cast<uint64_t>(MTLFunctionTypeVertex);
    rpdIn.has_fragment_function = (fragFn != nil);
    rpdIn.fragment_function_type = static_cast<uint64_t>(MTLFunctionTypeFragment);
    rpdIn.sample_count = sampleCount;
    if ([descriptor respondsToSelector:@selector(depthAttachmentPixelFormat)]) {
        rpdIn.depth_format = static_cast<uint32_t>(
            ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, @selector(depthAttachmentPixelFormat)));
    }
    if ([descriptor respondsToSelector:@selector(stencilAttachmentPixelFormat)]) {
        rpdIn.stencil_format = static_cast<uint32_t>(
            ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, @selector(stencilAttachmentPixelFormat)));
    }
    rpdIn.color_count = gm::native::mtl::kGfx12MaxColorTargets;
    if ([descriptor respondsToSelector:@selector(colorAttachments)]) {
        id cas = [descriptor performSelector:@selector(colorAttachments)];
        if (cas && [cas respondsToSelector:@selector(objectAtIndexedSubscript:)]) {
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                id ca = [cas objectAtIndexedSubscript:i];
                if (!ca) continue;
                if ([ca respondsToSelector:@selector(pixelFormat)]) {
                    rpdIn.colors[i].pixel_format = static_cast<uint32_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(pixelFormat)));
                }
                if ([ca respondsToSelector:@selector(isBlendingEnabled)]) {
                    rpdIn.colors[i].blend_enable =
                        ((BOOL (*)(id, SEL))objc_msgSend)(ca, @selector(isBlendingEnabled)) ? true : false;
                }
                if ([ca respondsToSelector:@selector(sourceRGBBlendFactor)]) {
                    rpdIn.colors[i].src_rgb = static_cast<uint64_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(sourceRGBBlendFactor)));
                }
                if ([ca respondsToSelector:@selector(destinationRGBBlendFactor)]) {
                    rpdIn.colors[i].dst_rgb = static_cast<uint64_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(destinationRGBBlendFactor)));
                }
                if ([ca respondsToSelector:@selector(rgbBlendOperation)]) {
                    rpdIn.colors[i].op_rgb = static_cast<uint64_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(rgbBlendOperation)));
                }
                if ([ca respondsToSelector:@selector(sourceAlphaBlendFactor)]) {
                    rpdIn.colors[i].src_alpha = static_cast<uint64_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(sourceAlphaBlendFactor)));
                }
                if ([ca respondsToSelector:@selector(destinationAlphaBlendFactor)]) {
                    rpdIn.colors[i].dst_alpha = static_cast<uint64_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(destinationAlphaBlendFactor)));
                }
                if ([ca respondsToSelector:@selector(alphaBlendOperation)]) {
                    rpdIn.colors[i].op_alpha = static_cast<uint64_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(alphaBlendOperation)));
                }
                if ([ca respondsToSelector:@selector(writeMask)]) {
                    rpdIn.colors[i].write_mask = static_cast<uint8_t>(
                        ((NSUInteger (*)(id, SEL))objc_msgSend)(ca, @selector(writeMask)) & 0xFu);
                }
            }
        }
    }
    const auto vst = gm::native::mtl::validate_render_pipeline_desc(rpdIn, _blends, verr);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                (vst == gm::native::mtl::MtlStatus::Unsupported) ? 1 : 5,
                [NSString stringWithUTF8String:verr.c_str()]);
        }
        return nil;
    }

#ifndef HAVE_AMDGPU_DARWIN
    if (error) {
        *error = gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: mesh pipeline compilation requires macOS HAVE_AMDGPU_DARWIN");
    }
    return nil;
#else
    auto *gObj = static_cast<GarnetNativeFunction *>(objFn);
    auto *gMesh = static_cast<GarnetNativeFunction *>(meshFn);
    auto *gFrag = static_cast<GarnetNativeFunction *>(fragFn);
    std::string err;
    {
        std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
        if (!gm::native::mtl::ensure_gfx_runner(*_core, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"NativeGfxRunner::init failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    const struct radeon_info *radInfo = nullptr;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"device runner not initialized");
            }
            return nil;
        }
        radInfo = _core->runner->radeon_info();
    }
    if (!radInfo) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"radeon_info unavailable");
        }
        return nil;
    }
    struct nir_shader_compiler_options nirOpts = {};
    ac_nir_set_options(&radInfo->compiler_info, false, &nirOpts);

    const auto &prof = _core->gfxRunner->gpu_profile();

    auto lowerStage = [&](GarnetNativeFunction *fn, uint32_t passIndex, bool allowSplit,
                          gm::air::GmAirNirOutput &outNir, std::string &outErr) -> bool {
        NSData *bc = [fn gmBitcodeData];
        NSString *entryName = [fn gmEntryName];
        if (!bc || bc.length == 0 || !entryName || entryName.length == 0) {
            outErr = "function missing AIR bitcode or entry name";
            return false;
        }
        const uint8_t *rawBc = nullptr;
        size_t rawSize = 0u;
        if (!gm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                     static_cast<size_t>(bc.length),
                                     rawBc, rawSize, outErr)) {
            return false;
        }
        gm::air::AirModule mod;
        if (!gm::air::parse_air_bitcode(rawBc, rawSize, mod, outErr) ||
            !gm::air::parse_air_metadata(mod, outErr)) {
            return false;
        }
        const std::string want(entryName.UTF8String);
        const std::string wantBase = gm::air::extract_itanium_base_name(want);
        const gm::air::AirEntryPointMeta *entry = nullptr;
        for (const auto &ep : mod.entries) {
            if (ep.func_name == want ||
                (!wantBase.empty() && gm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
                entry = &ep;
                break;
            }
        }
        if (!entry) {
            outErr = "AIR entry point not found: " + want;
            return false;
        }
        gm::air::GmAirCompilerOptions copts;
        copts.nir_options = &nirOpts;
        copts.max_shared_memory_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;
        copts.default_wave_size = 32u;
        copts.simdgroup_wave_size = 32u;
        gm::air::GmAirLoweringOptions lopts;
        lopts.allow_mesh_prim_split = allowSplit;
        lopts.mesh_prim_pass_index = passIndex;
        lopts.tier2_argbuf = true;
        outNir = gm::air::lower_air_to_nir(copts, mod, *entry, lopts);
        if (outNir.status != gm::air::GM_AIR_OK || !outNir.nir) {
            outErr = "lower_air_to_nir failed: " + outNir.error_detail;
            return false;
        }
        return true;
    };

    gm::air::GmAirNirOutput objNir{};
    if (gObj) {
        if (!lowerStage(gObj, 0u, false, objNir, err)) {
            if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
            return nil;
        }
        objIn.shader_payload_bytes = objNir.nir->info.task_payload_size;
        objIn.object_lds_bytes = objNir.nir->info.shared_size;
        objIn.footnote10_flags |= collect_meta_footnote10_flags(objNir.meta);
        _objectLdsBytes = objIn.object_lds_bytes;
        _payloadMemoryLength = objIn.payload_memory_length
                                   ? objIn.payload_memory_length
                                   : objIn.shader_payload_bytes;
        _objectThreads[0] = objNir.nir->info.workgroup_size[0]
                                ? objNir.nir->info.workgroup_size[0]
                                : 32u;
        _objectThreads[1] = std::max<uint32_t>(1u, objNir.nir->info.workgroup_size[1]);
        _objectThreads[2] = std::max<uint32_t>(1u, objNir.nir->info.workgroup_size[2]);
    }

    gm::air::GmAirNirOutput meshNir0{};
    if (!lowerStage(gMesh, 0u, true, meshNir0, err)) {
        if (objNir.nir) ralloc_free(objNir.nir);
        if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
        return nil;
    }
    const uint32_t splitPasses = std::max<uint32_t>(1u, meshNir0.meta.mesh_prim_split_passes);

    /* Lower pass 1 before finalizing total primitive count so 300-prim shaders don't inflate to 512. */
    gm::air::GmAirNirOutput meshNir1{};
    if (splitPasses > 1u) {
        if (!lowerStage(gMesh, 1u, true, meshNir1, err)) {
            if (objNir.nir) ralloc_free(objNir.nir);
            ralloc_free(meshNir0.nir);
            if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
            return nil;
        }
    }

    const uint32_t pass0Prims = meshNir0.nir->info.mesh.max_primitives_out;
    const uint32_t pass1Prims = (splitPasses > 1u) ? meshNir1.nir->info.mesh.max_primitives_out : 0u;
    const uint32_t maxP =
        gm::native::mesh::compute_split_mesh_total_prims(splitPasses, pass0Prims, pass1Prims);
    const uint32_t maxV = meshNir0.nir->info.mesh.max_vertices_out;

    gm::air::GmAirNirOutput fragNir0{};
    if (gFrag) {
        if (!lowerStage(gFrag, 0u, false, fragNir0, err)) {
            if (objNir.nir) ralloc_free(objNir.nir);
            ralloc_free(meshNir0.nir);
            if (meshNir1.nir) ralloc_free(meshNir1.nir);
            if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
            return nil;
        }
    }

    /* Enforce Footnote 10 on parsed AIR metadata (catches VFT/RT even without descriptor flags). */
    objIn.footnote10_flags |= collect_meta_footnote10_flags(meshNir0.meta);
    if (splitPasses > 1u) {
        objIn.footnote10_flags |= collect_meta_footnote10_flags(meshNir1.meta);
    }
    if (gFrag) {
        objIn.footnote10_flags |= collect_meta_footnote10_flags(fragNir0.meta);
    }

    _meshLdsBytes = meshNir0.nir->info.shared_size;
    if (splitPasses > 1u) {
        _meshLdsBytes = std::max(_meshLdsBytes, meshNir1.nir->info.shared_size);
    }
    _maxOutputVerts = maxV;
    _maxOutputPrims = maxP;
    _topology = map_mesh_topology(static_cast<uint32_t>(meshNir0.nir->info.mesh.primitive_type));
    if (meshNir0.nir->info.workgroup_size[0] > 0u) {
        _meshThreads[0] = meshNir0.nir->info.workgroup_size[0];
        _meshThreads[1] = std::max<uint32_t>(1u, meshNir0.nir->info.workgroup_size[1]);
        _meshThreads[2] = std::max<uint32_t>(1u, meshNir0.nir->info.workgroup_size[2]);
    }

    objIn.max_output_vertices = _maxOutputVerts;
    objIn.max_output_primitives = _maxOutputPrims;
    objIn.mesh_lds_bytes = _meshLdsBytes;
    if (!gm::native::mesh::validate_mesh_object_pipeline_desc(objIn, verr)) {
        if (objNir.nir) ralloc_free(objNir.nir);
        ralloc_free(meshNir0.nir);
        if (meshNir1.nir) ralloc_free(meshNir1.nir);
        if (fragNir0.nir) ralloc_free(fragNir0.nir);
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @(verr.c_str()));
        return nil;
    }

    /* Compile inline/constexpr samplers for object, mesh, and fragment stages. */
    if ((gObj && !compile_mesh_inline_samplers(_core->surfaceCtx, objNir.meta, _objectInlineSamplers, err)) ||
        !compile_mesh_inline_samplers(_core->surfaceCtx, meshNir0.meta, _meshInlineSamplers, err) ||
        (gFrag && !compile_mesh_inline_samplers(_core->surfaceCtx, fragNir0.meta, _fsInlineSamplers, err))) {
        if (objNir.nir) ralloc_free(objNir.nir);
        ralloc_free(meshNir0.nir);
        if (meshNir1.nir) ralloc_free(meshNir1.nir);
        if (fragNir0.nir) ralloc_free(fragNir0.nir);
        if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
        return nil;
    }

    if (gObj) {
        GmTaskCompileOptions topts{};
        topts.family = radInfo->family;
        topts.requires_simdgroup_32 = true;
        topts.enable_inline_buffer_sgprs = false;
        topts.record_asm = false;
        topts.record_ir = false;
        gm_aco_compiled_shader tcomp = gm_mesa_compile_task_gfx12(objNir.nir, radInfo, topts);
        ralloc_free(objNir.nir);
        objNir.nir = nullptr;
        if (!tcomp.ok || tcomp.code.empty()) {
            ralloc_free(meshNir0.nir);
            if (meshNir1.nir) ralloc_free(meshNir1.nir);
            if (fragNir0.nir) ralloc_free(fragNir0.nir);
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"object/task compile failed: %s", tcomp.error.c_str()]);
            }
            return nil;
        }
        uint64_t taskCodeVA = 0ull;
        {
            std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
            if (!_core->gfxRunner->upload_shader_isa(tcomp.code.data(), tcomp.code.size(), taskCodeVA, err)) {
                ralloc_free(meshNir0.nir);
                if (meshNir1.nir) ralloc_free(meshNir1.nir);
                if (fragNir0.nir) ralloc_free(fragNir0.nir);
                if (error) *error = gm::native::mtl::make_native_objc_error(2, @(err.c_str()));
                return nil;
            }
        }
        gm_native_shader_rsrc_input_t trin{};
        trin.num_vgprs = std::max<uint32_t>(tcomp.config.num_vgprs, 1u);
        trin.float_mode = tcomp.config.float_mode;
        trin.wave_size = tcomp.wave_size ? tcomp.wave_size : 32u;
        trin.num_user_sgprs = tcomp.num_user_sgprs ? tcomp.num_user_sgprs
                                                   : gm::native::mesh::kTaskNumUserSgprs;
        trin.lds_bytes = tcomp.config.lds_size;
        trin.scratch_bytes_per_wave = tcomp.config.scratch_bytes_per_wave;
        trin.exec_size_bytes = tcomp.exec_size;
        trin.tidig_comp_cnt = 2u;
        trin.wgp_mode = true;
        trin.tgid_x_en = true;
        trin.tgid_y_en = true;
        trin.tgid_z_en = true;
        gm_native_shader_rsrc_regs_t tregs{};
        if (!gm_native_derive_shader_rsrc(&prof, &trin, &tregs)) {
            ralloc_free(meshNir0.nir);
            if (meshNir1.nir) ralloc_free(meshNir1.nir);
            if (fragNir0.nir) ralloc_free(fragNir0.nir);
            if (error) *error = gm::native::mtl::make_native_objc_error(3, @"failed to encode task PGM_RSRC");
            return nil;
        }
        if (tcomp.config.scratch_bytes_per_wave > 0u) {
            ralloc_free(meshNir0.nir);
            if (meshNir1.nir) ralloc_free(meshNir1.nir);
            if (fragNir0.nir) ralloc_free(fragNir0.nir);
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    1, @"UNSUPPORTED: object/task shader register spilling (ACE scratch) is not yet wired");
            }
            return nil;
        }
        _taskShaderState.code_va = taskCodeVA;
        _taskShaderState.rsrc1 = tregs.rsrc1;
        _taskShaderState.rsrc2 = tregs.rsrc2;
        _taskShaderState.rsrc3 = tregs.rsrc3;
        _taskShaderState.scratch_bytes_per_wave = tcomp.config.scratch_bytes_per_wave;
        _taskShaderState.threads_x = _objectThreads[0];
        _taskShaderState.threads_y = _objectThreads[1];
        _taskShaderState.threads_z = _objectThreads[2];
        _taskShaderState.wave32 = (trin.wave_size == 32u);
        _objectUsesStageTable = tcomp.uses_stage_table;
        _objectExecWidth = trin.wave_size;
        _maxThreadsPerObjectTG = objIn.max_threads_per_object_tg;
        _hasObjectStage = YES;
    }

    GmMeshCompileOptions mopts;
    mopts.family = radInfo->family;
    mopts.has_task_shader = (_hasObjectStage == YES);
    mopts.raster_sample_count = sampleCount;
    mopts.ms_wave32 = true;
    mopts.fs_wave32 = true;
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        mopts.color_formats[i] = static_cast<GmColorAttachmentFormat>(
            gm::native::mtl::mtl_format_to_color_attachment_fmt(rpdIn.colors[i].pixel_format));
        mopts.color_write_masks[i] = _blends[i].write_mask & 0xFu;
    }

    GmMeshCompiledPipeline comp0 =
        gm_mesa_compile_mesh_gfx12(meshNir0.nir, fragNir0.nir, radInfo, mopts);
    ralloc_free(meshNir0.nir);
    if (fragNir0.nir) ralloc_free(fragNir0.nir);
    if (!comp0.ok) {
        if (meshNir1.nir) ralloc_free(meshNir1.nir);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"mesh compile pass 0 failed: %s", comp0.error.c_str()]);
        }
        return nil;
    }

    uint64_t ms0VA = 0ull, fsVA = 0ull;
    {
        std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
        if (!_core->gfxRunner->upload_shader_isa(comp0.mesh.code.data(), comp0.mesh.code.size(), ms0VA, err) ||
            (gFrag && !comp0.fs.code.empty() &&
             !_core->gfxRunner->upload_shader_isa(comp0.fs.code.data(), comp0.fs.code.size(), fsVA, err))) {
            if (meshNir1.nir) ralloc_free(meshNir1.nir);
            if (error) *error = gm::native::mtl::make_native_objc_error(2, @(err.c_str()));
            return nil;
        }
    }
    fill_gfx_pso_from_mesh(comp0, ms0VA, fsVA, sampleCount, _gfxPso);
    _hasFragment = (fsVA != 0ull);
    _meshUsesStageTable = comp0.mesh.uses_stage_table;
    _fsUsesStageTable = comp0.fs.uses_stage_table;
    _fsInlineCount = std::min<uint8_t>(comp0.fs.num_inline_buffers, 8u);
    for (uint8_t i = 0u; i < _fsInlineCount; ++i) {
        _fsInlineSlots[i] = comp0.fs.inline_buffer_slots[i];
    }
    _fsUsesDiscard = comp0.io_link.fs_uses_discard;
    _fsWritesDepth = comp0.io_link.fs_writes_depth;
    _fsWritesStencil = comp0.io_link.fs_writes_stencil;
    _maxScratchBytesPerWave = std::max(_maxScratchBytesPerWave,
                                       std::max(comp0.mesh.config.scratch_bytes_per_wave,
                                                comp0.fs.config.scratch_bytes_per_wave));
    _needsScratchRing = comp0.needs_scratch_ring;
    _maxThreadsPerMeshTG = objIn.max_threads_per_mesh_tg;

    if (splitPasses > 1u) {
        gm::air::GmAirNirOutput fragNir1{};
        if (gFrag) {
            if (!lowerStage(gFrag, 0u, false, fragNir1, err)) {
                ralloc_free(meshNir1.nir);
                if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
                return nil;
            }
        }
        GmMeshCompiledPipeline comp1 =
            gm_mesa_compile_mesh_gfx12(meshNir1.nir, fragNir1.nir, radInfo, mopts);
        ralloc_free(meshNir1.nir);
        if (fragNir1.nir) ralloc_free(fragNir1.nir);
        if (!comp1.ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"mesh compile pass 1 failed: %s", comp1.error.c_str()]);
            }
            return nil;
        }
        uint64_t ms1VA = 0ull, fs1VA = 0ull;
        {
            std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
            if (!_core->gfxRunner->upload_shader_isa(comp1.mesh.code.data(), comp1.mesh.code.size(), ms1VA, err) ||
                (gFrag && !comp1.fs.code.empty() &&
                 !_core->gfxRunner->upload_shader_isa(comp1.fs.code.data(), comp1.fs.code.size(), fs1VA, err))) {
                if (error) *error = gm::native::mtl::make_native_objc_error(2, @(err.c_str()));
                return nil;
            }
        }
        fill_gfx_pso_from_mesh(comp1, ms1VA, fs1VA, sampleCount, _pass1GfxPso);
        _maxScratchBytesPerWave = std::max(
            _maxScratchBytesPerWave,
            std::max(comp1.mesh.config.scratch_bytes_per_wave,
                     comp1.fs.config.scratch_bytes_per_wave));
        _needsScratchRing = _needsScratchRing || comp1.needs_scratch_ring;
        _hasPass1 = YES;
    }

    gm::native::MeshDispatchPlanRequest preq{};
    preq.has_object_stage = (_hasObjectStage == YES);
    preq.object_threads[0] = _objectThreads[0];
    preq.object_threads[1] = _objectThreads[1];
    preq.object_threads[2] = _objectThreads[2];
    preq.payload_bytes = _payloadMemoryLength;
    preq.mesh_threads[0] = _meshThreads[0];
    preq.mesh_threads[1] = _meshThreads[1];
    preq.mesh_threads[2] = _meshThreads[2];
    preq.grid_dims[0] = 1u; preq.grid_dims[1] = 1u; preq.grid_dims[2] = 1u;
    preq.max_output_vertices = _maxOutputVerts;
    preq.max_output_primitives = _maxOutputPrims;
    preq.mesh_lds_bytes = _meshLdsBytes;
    preq.topology = _topology;
    preq.mesh_wave32 = true;
    preq.mesh_requires_scratch_ring = (_needsScratchRing == YES);
    std::string perr;
    if (gm::native::plan_mesh_dispatch(&prof, preq, _basePlan, &perr) != gm::native::MeshTessStatus::Ok) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @(perr.c_str()));
        return nil;
    }
    return self;
#endif
}

- (GarnetDevice *)device { return _device; }
- (NSString *)label { return _label; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return _maxThreadsPerMeshTG; }
- (NSUInteger)meshThreadExecutionWidth { return _meshExecWidth; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return _maxThreadsPerObjectTG; }
- (NSUInteger)objectThreadExecutionWidth { return _hasObjectStage ? _objectExecWidth : 0u; }
- (BOOL)supportIndirectCommandBuffers { return NO; }

- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState { return _gfxPso; }
- (const gm_native_gfx_pipeline_state_t &)gmPass1GfxPipelineState { return _pass1GfxPso; }
- (BOOL)gmHasPass1Pipeline { return _hasPass1; }
- (const gm::native::MeshDispatchPlan &)gmBaseMeshPlan { return _basePlan; }
- (const gm_native_gfx_blend_state_t &)gmBlendForAttachment:(NSUInteger)index {
    return _blends[index < gm::native::mtl::kGfx12MaxColorTargets ? index : 0u];
}
- (BOOL)gmHasFragmentStage { return _hasFragment; }
- (void)gmWriteInlineSamplers:(void *)table fragment:(BOOL)fragment {
    const auto &samplers = fragment ? _fsInlineSamplers : _meshInlineSamplers;
    if (!samplers.empty()) {
        std::memcpy(static_cast<uint8_t *>(table) + kMeshInlineSamplerOffset,
                    samplers.data(), samplers.size() * sizeof(samplers.front()));
    }
}
- (BOOL)gmMeshUsesStageTable { return _meshUsesStageTable; }
- (BOOL)gmFsUsesStageTable { return _fsUsesStageTable; }
- (uint8_t)gmFsInlineCount { return _fsInlineCount; }
- (uint8_t)gmFsInlineSlot:(uint8_t)i { return i < _fsInlineCount ? _fsInlineSlots[i] : 0u; }
- (BOOL)gmAlphaToCoverage { return _alphaToCoverage; }
- (BOOL)gmAlphaToOne { return _alphaToOne; }
- (BOOL)gmFsUsesDiscard { return _fsUsesDiscard; }
- (BOOL)gmFsWritesDepth { return _fsWritesDepth; }
- (BOOL)gmFsWritesStencil { return _fsWritesStencil; }
- (uint32_t)gmMeshThreadsX { return _meshThreads[0]; }
- (uint32_t)gmMeshThreadsY { return _meshThreads[1]; }
- (uint32_t)gmMeshThreadsZ { return _meshThreads[2]; }
- (uint32_t)gmMaxOutputVertices { return _maxOutputVerts; }
- (uint32_t)gmMaxOutputPrimitives { return _maxOutputPrims; }
- (uint32_t)gmMeshLdsBytes { return _meshLdsBytes; }
- (uint32_t)gmMaxScratchBytesPerWave { return _maxScratchBytesPerWave; }
- (BOOL)gmNeedsScratchRing { return _needsScratchRing; }
- (gm::native::MeshOutputTopology)gmOutputTopology { return _topology; }
- (BOOL)gmHasObjectStage { return _hasObjectStage; }
- (const gm::native::NativeGfxDrawCall::TaskShaderState &)gmTaskShaderState { return _taskShaderState; }
- (BOOL)gmObjectUsesStageTable { return _objectUsesStageTable; }
- (void)gmWriteObjectInlineSamplers:(void *)table {
    if (!_objectInlineSamplers.empty()) {
        std::memcpy(static_cast<uint8_t *>(table) + kMeshInlineSamplerOffset,
                    _objectInlineSamplers.data(),
                    _objectInlineSamplers.size() * sizeof(_objectInlineSamplers.front()));
    }
}
- (uint32_t)gmObjectThreadsX { return _objectThreads[0]; }
- (uint32_t)gmObjectThreadsY { return _objectThreads[1]; }
- (uint32_t)gmObjectThreadsZ { return _objectThreads[2]; }
- (uint32_t)gmPayloadMemoryLength { return _payloadMemoryLength; }
- (uint32_t)gmObjectLdsBytes { return _objectLdsBytes; }

@end
