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
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render_internal.h"
#import <objc/message.h>

#include "nm_air_metadata.h"
#include "nm_air_to_nir.h"
#include "nm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "nm_mtlb_parser.h"
#include "gm_native_inline_sampler.h"

#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/ac_gpu_info.h"
#include "util/ralloc.h"
#endif

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

using MeshInlineSamplers = std::vector<std::array<uint32_t, 4>>;
static constexpr uint32_t kMeshStSampBase = 5120u;
static constexpr uint32_t kMeshStVtxStrideBase = 5632u;
static constexpr size_t kMeshInlineSamplerOffset =
    kMeshStSampBase + (nm::air::kNmInlineSamplerSlotBase - nm::air::kNmSamplerSlotBase) * 16u;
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

uint32_t collect_meta_footnote10_flags(const nm::air::NmAirReflectionMeta &meta) {
    uint32_t flags = 0u;
    if (meta.rt_uses_vft || meta.rt_uses_indirect_vft) {
        flags |= gm::native::mesh::kMeshFn10VftMetadata;
    }
    if (meta.uses_rt || meta.ray_query_count > 0u ||
        meta.rt_uses_ift || meta.rt_uses_indirect_ift) {
        flags |= gm::native::mesh::kMeshFn10Raytracing;
    }
    for (const auto &b : meta.bindings) {
        if (b.kind == nm::air::NM_AIR_BIND_VISIBLE_FN_TABLE) {
            flags |= gm::native::mesh::kMeshFn10VftMetadata;
        } else if (b.kind == nm::air::NM_AIR_BIND_ACCEL_STRUCT ||
                   b.kind == nm::air::NM_AIR_BIND_INTERSECTION_FN_TABLE) {
            flags |= gm::native::mesh::kMeshFn10Raytracing;
        }
    }
    return flags;
}

bool compile_mesh_inline_samplers(const gm::native::NativeSurfaceContext &ctx,
                                  const nm::air::NmAirReflectionMeta &meta,
                                  MeshInlineSamplers &out,
                                  std::string &err) {
    out.clear();
    for (const auto &sampler : meta.inline_samplers) {
        gm::native::NativeSamplerDesc desc;
        if (sampler.desc_set != 0u ||
            sampler.desc_slot != nm::air::kNmInlineSamplerSlotBase + out.size() ||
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
    msRin.gs_vgpr_comp_cnt = 0u;
    msRin.es_vgpr_comp_cnt = 0u;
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
    outPso.spi_shader_idx_format = compiled.io_link.spi_shader_idx_format;
    outPso.spi_shader_pos_format =
        compiled.io_link.spi_shader_pos_format ? compiled.io_link.spi_shader_pos_format : 4u;
    outPso.spi_shader_z_format = compiled.io_link.spi_shader_z_format;
    outPso.spi_shader_col_format = compiled.io_link.spi_shader_col_format;
    outPso.db_shader_control = compiled.io_link.db_shader_control;
    outPso.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    outPso.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    outPso.spi_ps_in_control = compiled.io_link.spi_ps_in_control;
    outPso.pa_cl_vs_out_cntl = compiled.io_link.pa_cl_vs_out_cntl;
    outPso.raster_samples = sampleCount ? sampleCount : 1u;
    gm::native::mtl::set_shader_flags(outPso, compiled.io_link);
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
    uint32_t _maxVertexAmplificationCount;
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
    id _descriptor; /* Source of the variants; nil in a variant. */
    std::mutex _variantMutex;
    std::map<gm::native::mesh::MeshDrawSizes, GarnetNativeMeshRenderPipelineState *> _variants;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core) device:device descriptor:descriptor archive:nullptr error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                              archive:(nullable gm::native::mtl::MeshArchiveRequest *)archive
                                error:(NSError * _Nullable * _Nullable)error {
    self = [self initWithCore:std::move(core)
                       device:device
                   descriptor:descriptor
                        sizes:gm::native::mesh::MeshDrawSizes{}
                      archive:archive
                        error:error];
    if (self) _descriptor = [descriptor copy];
    return self;
}

- (nullable GarnetNativeMeshRenderPipelineState *)gmPipelineForMeshThreads:(MTLSize)meshThreads
                                                            objectThreads:(MTLSize)objectThreads
                                                   objectThreadgroupBytes:(const uint32_t *)objectThreadgroupBytes
                                                                    error:(NSError * _Nullable * _Nullable)error {
    const NSUInteger want[6] = {meshThreads.width, meshThreads.height, meshThreads.depth,
                                objectThreads.width, objectThreads.height, objectThreads.depth};
    gm::native::mesh::MeshDrawSizes sizes{};
    for (uint32_t i = 0u; i < (_hasObjectStage ? 6u : 3u); ++i) {
        sizes[i] = static_cast<uint32_t>(std::clamp<NSUInteger>(want[i], 1u, UINT16_MAX));
    }
    bool threadgroupMemory = false;
    if (_hasObjectStage) {
        for (uint32_t i = 0u; i < gm::native::mtl::kMaxBufferBindings; ++i) {
            sizes[6u + i] = objectThreadgroupBytes[i];
            threadgroupMemory |= objectThreadgroupBytes[i] != 0u;
        }
    }
    const uint64_t meshTotal = uint64_t(sizes[0]) * sizes[1] * sizes[2];
    const uint64_t objectTotal = uint64_t(sizes[3]) * sizes[4] * sizes[5];
    if (meshTotal > _maxThreadsPerMeshTG || (_hasObjectStage && objectTotal > _maxThreadsPerObjectTG)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"mesh draw threadgroup size exceeds the pipeline's maximum");
        }
        return nil;
    }
    if (!threadgroupMemory && std::equal(_meshThreads, _meshThreads + 3, sizes.begin()) &&
        (!_hasObjectStage || std::equal(_objectThreads, _objectThreads + 3, sizes.begin() + 3))) {
        return self;
    }
    std::lock_guard<std::mutex> lock(_variantMutex);
    auto it = _variants.find(sizes);
    if (it != _variants.end()) return it->second;
    GarnetNativeMeshRenderPipelineState *variant =
        [[GarnetNativeMeshRenderPipelineState alloc] initWithCore:_core
                                                           device:_device
                                                       descriptor:_descriptor
                                                            sizes:sizes
                                                          archive:nullptr
                                                            error:error];
    if (variant) _variants.emplace(sizes, variant);
    return variant;
}

/* Zeros keep the functions' own defaults. */
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                sizes:(const gm::native::mesh::MeshDrawSizes &)sizes
                              archive:(nullable gm::native::mtl::MeshArchiveRequest *)archive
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
    _maxVertexAmplificationCount = 1u;
    if ([descriptor respondsToSelector:@selector(maxVertexAmplificationCount)]) {
        const NSUInteger requested = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(maxVertexAmplificationCount));
        const uint32_t device_max = gm::native::mtl::native_vertex_amp_max_count();
        if (requested > device_max) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithFormat:@"unsupported maxVertexAmplificationCount %llu (device max %u)",
                                                  static_cast<unsigned long long>(requested), device_max]);
            }
            return nil;
        }
        if (requested) _maxVertexAmplificationCount = static_cast<uint32_t>(requested);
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

    auto copyPsoToCache = [](const gm_native_gfx_pipeline_state_t &src,
                             gm::native::MeshCachePsoRegs &dst) {
        dst.gs_rsrc1 = src.gs_rsrc1; dst.gs_rsrc2 = src.gs_rsrc2;
        dst.gs_rsrc3 = src.gs_rsrc3; dst.gs_rsrc4 = src.gs_rsrc4;
        dst.ps_rsrc1 = src.ps_rsrc1; dst.ps_rsrc2 = src.ps_rsrc2;
        dst.ps_rsrc3 = src.ps_rsrc3; dst.ps_rsrc4 = src.ps_rsrc4;
        dst.gs_wave32 = src.gs_wave32 ? 1u : 0u;
        dst.ps_wave32 = src.ps_wave32 ? 1u : 0u;
        dst.spi_gs_out_config_ps = src.spi_gs_out_config_ps;
        dst.spi_shader_idx_format = src.spi_shader_idx_format;
        dst.spi_shader_pos_format = src.spi_shader_pos_format;
        dst.spi_shader_z_format = src.spi_shader_z_format;
        dst.spi_shader_col_format = src.spi_shader_col_format;
        dst.spi_ps_input_ena = src.spi_ps_input_ena;
        dst.spi_ps_input_addr = src.spi_ps_input_addr;
        dst.spi_ps_in_control = src.spi_ps_in_control;
        dst.pa_cl_vs_out_cntl = src.pa_cl_vs_out_cntl;
        dst.num_ps_inputs = std::min<uint32_t>(src.num_ps_inputs, 32u);
        for (uint32_t i = 0u; i < 32u; ++i) dst.spi_ps_input_cntl[i] = src.spi_ps_input_cntl[i];
        dst.vgt_gs_instance_cnt = src.vgt_gs_instance_cnt;
        dst.vgt_primitiveid_en = src.vgt_primitiveid_en;
        dst.ge_cntl = src.ge_cntl;
        dst.ge_ngg_subgrp_cntl = src.ge_ngg_subgrp_cntl;
        dst.ge_max_output_per_subgroup = src.ge_max_output_per_subgroup;
        dst.raster_samples = src.raster_samples;
        dst.sample_shading = src.sample_shading ? 1u : 0u;
        dst.fs_uses_point_coord = src.fs_uses_point_coord ? 1u : 0u;
        dst.vs_writes_point_size = src.vs_writes_point_size ? 1u : 0u;
        dst.geom_writes_memory = src.geom_writes_memory ? 1u : 0u;
        dst.ps_flags = gm_native_gfx_pack_ps_flags(&src);
    };
    auto copyCacheToPso = [](const gm::native::MeshCachePsoRegs &src,
                             uint64_t msVA,
                             uint64_t fsVA,
                             gm_native_gfx_pipeline_state_t &dst) {
        dst = {};
        dst.gs_code_va = msVA;
        dst.gs_rsrc1 = src.gs_rsrc1; dst.gs_rsrc2 = src.gs_rsrc2;
        dst.gs_rsrc3 = src.gs_rsrc3; dst.gs_rsrc4 = src.gs_rsrc4;
        dst.gs_wave32 = src.gs_wave32 != 0u;
        dst.ps_code_va = fsVA;
        dst.ps_rsrc1 = src.ps_rsrc1; dst.ps_rsrc2 = src.ps_rsrc2;
        dst.ps_rsrc3 = src.ps_rsrc3; dst.ps_rsrc4 = src.ps_rsrc4;
        dst.ps_wave32 = src.ps_wave32 != 0u;
        dst.spi_gs_out_config_ps = src.spi_gs_out_config_ps;
        dst.spi_shader_idx_format = src.spi_shader_idx_format;
        dst.spi_shader_pos_format = src.spi_shader_pos_format;
        dst.spi_shader_z_format = src.spi_shader_z_format;
        dst.spi_shader_col_format = src.spi_shader_col_format;
        dst.spi_ps_input_ena = src.spi_ps_input_ena;
        dst.spi_ps_input_addr = src.spi_ps_input_addr;
        dst.spi_ps_in_control = src.spi_ps_in_control;
        dst.pa_cl_vs_out_cntl = src.pa_cl_vs_out_cntl;
        dst.num_ps_inputs = std::min<uint32_t>(src.num_ps_inputs, 32u);
        for (uint32_t i = 0u; i < 32u; ++i) dst.spi_ps_input_cntl[i] = src.spi_ps_input_cntl[i];
        dst.vgt_gs_instance_cnt = src.vgt_gs_instance_cnt;
        dst.vgt_primitiveid_en = src.vgt_primitiveid_en;
        dst.ge_cntl = src.ge_cntl;
        dst.ge_ngg_subgrp_cntl = src.ge_ngg_subgrp_cntl;
        dst.ge_max_output_per_subgroup = src.ge_max_output_per_subgroup;
        dst.raster_samples = src.raster_samples;
        dst.sample_shading = src.sample_shading != 0u;
        dst.fs_uses_point_coord = src.fs_uses_point_coord != 0u;
        dst.vs_writes_point_size = src.vs_writes_point_size != 0u;
        dst.geom_writes_memory = src.geom_writes_memory != 0u;
        gm_native_gfx_unpack_ps_flags(&dst, src.ps_flags);
    };

    const bool isWs = gm::native::mtl::is_current_process_window_server();
    const bool canSaveDiskCache =
        gm::native::native_disk_cache_ready(isWs, std::getenv("GARNET_NATIVE_DISK_CACHE"));
    gm::native::ba::ArchiveEnv cacheEnv{};
    gm::native::Sha256Digest meshCacheKey{};
    bool haveMeshCacheKey = false;
    gm::native::render_detail::StageLinks objLinks, meshLinks, fragLinks;
    auto collectLinks = [&](GarnetNativeFunction *fn, SEL sel, gm::native::render_detail::StageLinks &out) {
        id linked = [descriptor respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(descriptor, sel) : nil;
        return !fn || !linked ||
               gm::native::render_detail::collect_stage_links(device, fn, linked, nil, out, err);
    };
    if (!collectLinks(gObj, @selector(objectLinkedFunctions), objLinks) ||
        !collectLinks(gMesh, @selector(meshLinkedFunctions), meshLinks) ||
        !collectLinks(gFrag, @selector(fragmentLinkedFunctions), fragLinks)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @(err.c_str()));
        return nil;
    }
    std::string meshEntryStr;
    /* The cache key does not describe linked functions. */
    if (gMesh && objLinks.names.empty() && meshLinks.names.empty() && fragLinks.names.empty()) {
        NSString *mEntry = [gMesh gmEntryName];
        if (mEntry && mEntry.UTF8String) meshEntryStr = mEntry.UTF8String;
    }
    if (!meshEntryStr.empty() &&
        [GarnetNativeBinaryArchive gmArchiveEnvForCore:_core outEnv:cacheEnv error:nil]) {
        gm::native::MeshPipelineCacheKeyInput mkey{};
        mkey.gfx_level = cacheEnv.gfx_level;
        mkey.compiler_info_digest = cacheEnv.compiler_info_digest;
        mkey.mesa_commit = cacheEnv.mesa_commit;
        mkey.garnet_abi_version = cacheEnv.garnet_abi_version;
        auto fillFcs = [](GarnetNativeFunction *fn, std::vector<gm::native::FunctionConstantEntry> &out) {
            const auto &fcs = [fn gmFuncConstants];
            out.reserve(fcs.size());
            for (const auto &b : fcs) {
                gm::native::FunctionConstantEntry fe;
                fe.index = b.index;
                fe.type = b.type;
                const size_t n = std::min<size_t>(b.size, sizeof(b.data));
                fe.data.assign(b.data, b.data + n);
                out.push_back(std::move(fe));
            }
        };
        if (gObj) {
            NSData *obc = [gObj gmBitcodeData];
            NSString *oentry = [gObj gmEntryName];
            mkey.has_object = true;
            mkey.obj_bitcode = static_cast<const uint8_t *>(obc.bytes);
            mkey.obj_bitcode_size = static_cast<size_t>(obc.length);
            mkey.obj_entry_name = (oentry && oentry.UTF8String) ? oentry.UTF8String : "";
            fillFcs(gObj, mkey.obj_func_constants);
        }
        NSData *mbc = [gMesh gmBitcodeData];
        mkey.mesh_bitcode = static_cast<const uint8_t *>(mbc.bytes);
        mkey.mesh_bitcode_size = static_cast<size_t>(mbc.length);
        mkey.mesh_entry_name = meshEntryStr;
        fillFcs(gMesh, mkey.mesh_func_constants);
        if (gFrag) {
            NSData *fbc = [gFrag gmBitcodeData];
            NSString *fentry = [gFrag gmEntryName];
            mkey.has_fs = true;
            mkey.fs_bitcode = static_cast<const uint8_t *>(fbc.bytes);
            mkey.fs_bitcode_size = static_cast<size_t>(fbc.length);
            mkey.fs_entry_name = (fentry && fentry.UTF8String) ? fentry.UTF8String : "";
            fillFcs(gFrag, mkey.fs_func_constants);
        }
        mkey.sample_count = sampleCount;
        mkey.alpha_to_coverage = (_alphaToCoverage != NO);
        mkey.alpha_to_one = (_alphaToOne != NO);
        mkey.depth_format = rpdIn.depth_format;
        mkey.stencil_format = rpdIn.stencil_format;
        mkey.payload_memory_length = objIn.payload_memory_length;
        mkey.max_total_threads_per_object_tg = objIn.max_threads_per_object_tg;
        mkey.max_total_threads_per_mesh_tg = objIn.max_threads_per_mesh_tg;
        mkey.max_object_output_groups = static_cast<uint32_t>(objIn.max_total_threadgroups_per_mesh_grid);
        std::copy(sizes.begin(), sizes.end(), mkey.draw_sizes);
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            mkey.colors[i].pixel_format = rpdIn.colors[i].pixel_format;
            mkey.colors[i].blend_enable = _blends[i].blend_enable ? 1u : 0u;
            mkey.colors[i].write_mask = _blends[i].write_mask;
            mkey.colors[i].src_rgb = _blends[i].src_rgb;
            mkey.colors[i].dst_rgb = _blends[i].dst_rgb;
            mkey.colors[i].op_rgb = _blends[i].op_rgb;
            mkey.colors[i].src_alpha = _blends[i].src_alpha;
            mkey.colors[i].dst_alpha = _blends[i].dst_alpha;
            mkey.colors[i].op_alpha = _blends[i].op_alpha;
        }
        meshCacheKey = gm::native::compute_mesh_pipeline_cache_key(mkey);
        haveMeshCacheKey = true;

        auto tryRestoreMeshCache = [&](const uint8_t *bytes, size_t len) -> bool {
            gm::native::MeshPipelineCachePayload cp{};
            if (!gm::native::decode_mesh_cache_payload(bytes, len, cp)) {
                return false;
            }
            /* Validate dispatch plan from payload before uploading ISA or mutating self. */
            gm::native::MeshDispatchPlanRequest preq{};
            preq.has_object_stage = (cp.has_object != 0u);
            preq.object_threads[0] = cp.task.threads[0];
            preq.object_threads[1] = cp.task.threads[1];
            preq.object_threads[2] = cp.task.threads[2];
            preq.payload_bytes = cp.task.payload_memory_length;
            preq.mesh_threads[0] = cp.mesh_threads[0];
            preq.mesh_threads[1] = cp.mesh_threads[1];
            preq.mesh_threads[2] = cp.mesh_threads[2];
            preq.grid_dims[0] = 1u; preq.grid_dims[1] = 1u; preq.grid_dims[2] = 1u;
            preq.max_output_vertices = cp.max_output_verts;
            preq.max_output_primitives = cp.max_output_prims;
            preq.mesh_lds_bytes = cp.mesh_lds_bytes;
            preq.topology = static_cast<gm::native::MeshOutputTopology>(cp.topology);
            preq.mesh_wave32 = true;
            preq.mesh_requires_scratch_ring = (cp.needs_scratch_ring != 0u);
            gm::native::MeshDispatchPlan tmpPlan{};
            std::string perr;
            if (gm::native::plan_mesh_dispatch(&prof, preq, tmpPlan, &perr) !=
                gm::native::MeshTessStatus::Ok) {
                return false;
            }
            uint64_t taskVA = 0ull, ms0VA = 0ull, fs0VA = 0ull, ms1VA = 0ull, fs1VA = 0ull;
            std::string uerr;
            {
                std::lock_guard<std::mutex> gfxLock(_core->gfxMutex);
                if (cp.has_object &&
                    !_core->gfxRunner->upload_shader_isa(
                        cp.task.code_dwords.data(), cp.task.code_dwords.size(), taskVA, uerr)) {
                    return false;
                }
                if (!_core->gfxRunner->upload_shader_isa(
                        cp.pass0.mesh_code_dwords.data(), cp.pass0.mesh_code_dwords.size(), ms0VA, uerr)) {
                    return false;
                }
                if (cp.has_fragment &&
                    !_core->gfxRunner->upload_shader_isa(
                        cp.pass0.fs_code_dwords.data(), cp.pass0.fs_code_dwords.size(), fs0VA, uerr)) {
                    return false;
                }
                if (cp.has_pass1) {
                    if (!_core->gfxRunner->upload_shader_isa(
                            cp.pass1.mesh_code_dwords.data(), cp.pass1.mesh_code_dwords.size(), ms1VA, uerr)) {
                        return false;
                    }
                    if (cp.has_fragment &&
                        !_core->gfxRunner->upload_shader_isa(
                            cp.pass1.fs_code_dwords.data(), cp.pass1.fs_code_dwords.size(), fs1VA, uerr)) {
                        return false;
                    }
                }
            }
            copyCacheToPso(cp.pass0, ms0VA, fs0VA, _gfxPso);
            if (cp.has_pass1) {
                copyCacheToPso(cp.pass1, ms1VA, fs1VA, _pass1GfxPso);
                _hasPass1 = YES;
            }
            _hasObjectStage = cp.has_object ? YES : NO;
            if (cp.has_object) {
                _taskShaderState.code_va = taskVA;
                _taskShaderState.rsrc1 = cp.task.rsrc1;
                _taskShaderState.rsrc2 = cp.task.rsrc2;
                _taskShaderState.rsrc3 = cp.task.rsrc3;
                _taskShaderState.scratch_bytes_per_wave = cp.task.scratch_bytes_per_wave;
                _taskShaderState.threads_x = cp.task.threads[0];
                _taskShaderState.threads_y = cp.task.threads[1];
                _taskShaderState.threads_z = cp.task.threads[2];
                _taskShaderState.wave32 = (cp.task.wave32 != 0u);
                _objectThreads[0] = cp.task.threads[0];
                _objectThreads[1] = cp.task.threads[1];
                _objectThreads[2] = cp.task.threads[2];
                _objectUsesStageTable = cp.task.uses_stage_table ? YES : NO;
                _payloadMemoryLength = cp.task.payload_memory_length;
                _objectLdsBytes = cp.task.object_lds_bytes;
                _maxThreadsPerObjectTG = cp.task.max_threads_per_object_tg;
                _objectExecWidth = cp.task.object_exec_width;
                _objectInlineSamplers = cp.task.inline_samplers;
            }
            _hasFragment = cp.has_fragment ? YES : NO;
            _meshUsesStageTable = cp.mesh_uses_stage_table ? YES : NO;
            _fsUsesStageTable = cp.fs_uses_stage_table ? YES : NO;
            _fsInlineCount = std::min<uint8_t>(cp.fs_inline_count, 8u);
            std::memcpy(_fsInlineSlots, cp.fs_inline_slots, 8u);
            _alphaToCoverage = cp.alpha_to_coverage ? YES : NO;
            _alphaToOne = cp.alpha_to_one ? YES : NO;
            _fsUsesDiscard = cp.fs_uses_discard ? YES : NO;
            _fsWritesDepth = cp.fs_writes_depth ? YES : NO;
            _fsWritesStencil = cp.fs_writes_stencil ? YES : NO;
            _needsScratchRing = cp.needs_scratch_ring ? YES : NO;
            _meshThreads[0] = cp.mesh_threads[0];
            _meshThreads[1] = cp.mesh_threads[1];
            _meshThreads[2] = cp.mesh_threads[2];
            _maxOutputVerts = cp.max_output_verts;
            _maxOutputPrims = cp.max_output_prims;
            _meshLdsBytes = cp.mesh_lds_bytes;
            _maxScratchBytesPerWave = cp.max_scratch_bytes_per_wave;
            _maxThreadsPerMeshTG = cp.max_threads_per_mesh_tg;
            _meshExecWidth = cp.mesh_exec_width;
            _topology = static_cast<gm::native::MeshOutputTopology>(cp.topology);
            _meshInlineSamplers = cp.mesh_inline_samplers;
            _fsInlineSamplers = cp.fs_inline_samplers;
            _basePlan = tmpPlan;
            return true;
        };

        /* A hit is used as it is; `capture` keeps the bytes for the archive being filled. */
        auto restore = [&](const uint8_t *bytes, size_t len) -> bool {
            if (!tryRestoreMeshCache(bytes, len)) return false;
            if (archive && archive->capture) archive->payload.assign(bytes, bytes + len);
            return true;
        };
        if (archive) archive->key = meshCacheKey;
        if ([descriptor respondsToSelector:@selector(binaryArchives)]) {
            NSArray *arches = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(binaryArchives));
            for (id object in arches) {
                if (![object isKindOfClass:GarnetNativeBinaryArchive.class]) continue;
                std::vector<uint8_t> bytes;
                if ([(GarnetNativeBinaryArchive *)object gmLookupMeshPayloadForKey:meshCacheKey
                                                                        outPayload:bytes] &&
                    restore(bytes.data(), bytes.size()))
                    return self;
            }
        }
        if (archive && archive->failOnMiss) {
            if (error) *error = gm::native::mtl::make_native_objc_error(
                5, @"MTLPipelineOptionFailOnBinaryArchiveMiss: mesh pipeline not found in binaryArchives");
            return nil;
        }

        gm::native::Nmairpk1FunctionRecord packRec{};
        if (gm::native::mtl::lookup_shader_pack_entry(
                _core, meshEntryStr, meshCacheKey, gm::native::Nmairpk1Stage::Mesh, packRec) &&
            !packRec.meta_bytes.empty() &&
            restore(packRec.meta_bytes.data(), packRec.meta_bytes.size())) {
            return self;
        }
        if (canSaveDiskCache) {
            gm::native::IsaCacheEntry cachedEntry{};
            gm::native::CacheStatus gst = gm::native::CacheStatus::Miss;
            {
                std::lock_guard<std::mutex> dcLock(_core->diskCacheMutex);
                if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(*_core, isWs)) {
                    gst = dc->get(meshCacheKey, cachedEntry, /*invalidate_legacy=*/true);
                }
            }
            if (gst == gm::native::CacheStatus::Ok &&
                restore(cachedEntry.reflection_bytes.data(), cachedEntry.reflection_bytes.size())) {
                return self;
            }
        }
        {
            gm::native::IsaCacheEntry prewarmEntry{};
            if (gm::native::mtl::lookup_prewarm_pso_entry(_core, meshCacheKey, prewarmEntry) &&
                restore(prewarmEntry.reflection_bytes.data(), prewarmEntry.reflection_bytes.size())) {
                return self;
            }
        }
    }
    if (archive && !haveMeshCacheKey && (archive->failOnMiss || archive->capture)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(
            5, @"mesh pipelines with linked functions cannot be held in a binary archive");
        return nil;
    }
    const bool buildPayload = haveMeshCacheKey && (canSaveDiskCache || (archive && archive->capture));
    std::vector<uint32_t> cacheTaskCode, cacheMesh1Code, cacheFs1Code;

    auto lowerStage = [&](GarnetNativeFunction *fn, uint32_t passIndex, bool allowSplit,
                          nm::air::NmAirNirOutput &outNir, std::string &outErr) -> bool {
        nm::air::NmAirLoweringOptions lopts;
        lopts.allow_mesh_prim_split = allowSplit;
        lopts.mesh_prim_pass_index = passIndex;
        if (fn == gMesh) {
            std::copy_n(sizes.begin(), 3, lopts.local_size_override);
        } else if (fn == gObj) {
            std::copy_n(sizes.begin() + 3, 3, lopts.local_size_override);
            std::copy(sizes.begin() + 6, sizes.end(), lopts.threadgroup_bytes);
        } else if (fn == gFrag) {
            lopts.raster_sample_count = sampleCount;
        }
        const auto &links = fn == gMesh ? meshLinks : fn == gObj ? objLinks : fragLinks;
        return gm::native::render_detail::lower_air_func_to_nir(fn, &nirOpts, links, lopts, 32u,
                                                                outNir, outErr) != nullptr;
    };

    nm::air::NmAirNirOutput objNir{};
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

    nm::air::NmAirNirOutput meshNir0{};
    if (!lowerStage(gMesh, 0u, true, meshNir0, err)) {
        if (objNir.nir) ralloc_free(objNir.nir);
        if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
        return nil;
    }
    const uint32_t splitPasses = std::max<uint32_t>(1u, meshNir0.meta.mesh_prim_split_passes);

    /* Lower pass 1 before finalizing total primitive count so 300-prim shaders don't inflate to 512. */
    nm::air::NmAirNirOutput meshNir1{};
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

    nm::air::NmAirNirOutput fragNir0{};
    if (gFrag) {
        if (!lowerStage(gFrag, 0u, false, fragNir0, err)) {
            if (objNir.nir) ralloc_free(objNir.nir);
            ralloc_free(meshNir0.nir);
            if (meshNir1.nir) ralloc_free(meshNir1.nir);
            if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
            return nil;
        }
    }

    if (!nm::air::link_fragment_inputs_by_name(meshNir0.meta, fragNir0)) {
        if (objNir.nir) ralloc_free(objNir.nir);
        ralloc_free(meshNir0.nir);
        if (meshNir1.nir) ralloc_free(meshNir1.nir);
        ralloc_free(fragNir0.nir);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"mesh and fragment functions use more than 32 varyings");
        }
        return nil;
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
    if (!gm::native::mesh::validate_mesh_object_pipeline_desc(objIn, verr) ||
        (gFrag && !gm::native::render_detail::color_inputs_bindable(
                      fragNir0.meta.fb_fetch_mask, [descriptor performSelector:@selector(colorAttachments)],
                      verr))) {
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
        topts.rt_opts.allow_multi_level = objNir.meta.rt_uses_multi_level;
        topts.rt_opts.max_mlas_levels =
            objNir.meta.rt_uses_multi_level ? objNir.meta.rt_mlas_levels : 1u;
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
        trin.wgp_mode = tcomp.config.wgp_mode;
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
        if (buildPayload) {
            cacheTaskCode = std::move(tcomp.code);
        }
    }

    GmMeshCompileOptions mopts;
    mopts.family = radInfo->family;
    mopts.has_task_shader = (_hasObjectStage == YES);
    mopts.raster_sample_count = sampleCount;
    mopts.alpha_to_coverage = (_alphaToCoverage == YES);
    mopts.alpha_to_one = (_alphaToOne == YES);
    if (fragNir0.nir && sampleCount > 1u) {
        nir_shader_gather_info(fragNir0.nir, nir_shader_get_entrypoint(fragNir0.nir));
        mopts.sample_shading = fragNir0.nir->info.fs.uses_sample_shading ||
            BITSET_TEST(fragNir0.nir->info.system_values_read, SYSTEM_VALUE_SAMPLE_ID) ||
            BITSET_TEST(fragNir0.nir->info.system_values_read, SYSTEM_VALUE_SAMPLE_POS);
    }
    mopts.ms_wave32 = true;
    mopts.fs_wave32 = true;
    const bool anyMeshRtMlas = meshNir0.meta.rt_uses_multi_level ||
                               (fragNir0.nir && fragNir0.meta.rt_uses_multi_level);
    const uint32_t maxMeshRtMlas = std::max(
        meshNir0.meta.rt_mlas_levels, fragNir0.nir ? fragNir0.meta.rt_mlas_levels : 1u);
    mopts.rt_opts.allow_multi_level = anyMeshRtMlas;
    mopts.rt_opts.max_mlas_levels = anyMeshRtMlas ? maxMeshRtMlas : 1u;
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
    _gfxPso.sample_shading = mopts.sample_shading;
    _gfxPso.ps_color_fetch_mask = static_cast<uint8_t>(gFrag ? fragNir0.meta.fb_fetch_mask : 0u);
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
        nm::air::NmAirNirOutput fragNir1{};
        if (gFrag) {
            if (!lowerStage(gFrag, 0u, false, fragNir1, err)) {
                ralloc_free(meshNir1.nir);
                if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
                return nil;
            }
        }
        /* Same names as pass 0, which already linked. */
        (void)nm::air::link_fragment_inputs_by_name(meshNir1.meta, fragNir1);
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
        _pass1GfxPso.sample_shading = mopts.sample_shading;
        _maxScratchBytesPerWave = std::max(
            _maxScratchBytesPerWave,
            std::max(comp1.mesh.config.scratch_bytes_per_wave,
                     comp1.fs.config.scratch_bytes_per_wave));
        _needsScratchRing = _needsScratchRing || comp1.needs_scratch_ring;
        _hasPass1 = YES;
        if (buildPayload) {
            cacheMesh1Code = std::move(comp1.mesh.code);
            cacheFs1Code = std::move(comp1.fs.code);
        }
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
    if (buildPayload && !comp0.mesh.code.empty()) {
        gm::native::MeshPipelineCachePayload cp{};
        cp.has_object = _hasObjectStage ? 1u : 0u;
        cp.has_fragment = _hasFragment ? 1u : 0u;
        cp.has_pass1 = _hasPass1 ? 1u : 0u;
        cp.mesh_uses_stage_table = _meshUsesStageTable ? 1u : 0u;
        cp.fs_uses_stage_table = _fsUsesStageTable ? 1u : 0u;
        cp.fs_inline_count = _fsInlineCount;
        std::memcpy(cp.fs_inline_slots, _fsInlineSlots, 8u);
        cp.alpha_to_coverage = _alphaToCoverage ? 1u : 0u;
        cp.alpha_to_one = _alphaToOne ? 1u : 0u;
        cp.fs_uses_discard = _fsUsesDiscard ? 1u : 0u;
        cp.fs_writes_depth = _fsWritesDepth ? 1u : 0u;
        cp.fs_writes_stencil = _fsWritesStencil ? 1u : 0u;
        cp.needs_scratch_ring = _needsScratchRing ? 1u : 0u;
        cp.sample_count = sampleCount;
        cp.topology = static_cast<uint32_t>(_topology);
        cp.mesh_threads[0] = _meshThreads[0];
        cp.mesh_threads[1] = _meshThreads[1];
        cp.mesh_threads[2] = _meshThreads[2];
        cp.max_output_verts = _maxOutputVerts;
        cp.max_output_prims = _maxOutputPrims;
        cp.mesh_lds_bytes = _meshLdsBytes;
        cp.max_scratch_bytes_per_wave = _maxScratchBytesPerWave;
        cp.max_threads_per_mesh_tg = _maxThreadsPerMeshTG;
        cp.mesh_exec_width = _meshExecWidth;
        cp.mesh_inline_samplers = _meshInlineSamplers;
        cp.fs_inline_samplers = _fsInlineSamplers;
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            cp.blends[i].pixel_format = rpdIn.colors[i].pixel_format;
            cp.blends[i].blend_enable = _blends[i].blend_enable ? 1u : 0u;
            cp.blends[i].write_mask = _blends[i].write_mask;
            cp.blends[i].src_rgb = _blends[i].src_rgb;
            cp.blends[i].dst_rgb = _blends[i].dst_rgb;
            cp.blends[i].op_rgb = _blends[i].op_rgb;
            cp.blends[i].src_alpha = _blends[i].src_alpha;
            cp.blends[i].dst_alpha = _blends[i].dst_alpha;
            cp.blends[i].op_alpha = _blends[i].op_alpha;
        }
        if (_hasObjectStage) {
            cp.task.rsrc1 = _taskShaderState.rsrc1;
            cp.task.rsrc2 = _taskShaderState.rsrc2;
            cp.task.rsrc3 = _taskShaderState.rsrc3;
            cp.task.scratch_bytes_per_wave = _taskShaderState.scratch_bytes_per_wave;
            cp.task.threads[0] = _objectThreads[0];
            cp.task.threads[1] = _objectThreads[1];
            cp.task.threads[2] = _objectThreads[2];
            cp.task.wave32 = _taskShaderState.wave32 ? 1u : 0u;
            cp.task.uses_stage_table = _objectUsesStageTable ? 1u : 0u;
            cp.task.payload_memory_length = _payloadMemoryLength;
            cp.task.object_lds_bytes = _objectLdsBytes;
            cp.task.max_threads_per_object_tg = _maxThreadsPerObjectTG;
            cp.task.object_exec_width = _objectExecWidth;
            cp.task.inline_samplers = _objectInlineSamplers;
            cp.task.code_dwords = std::move(cacheTaskCode);
        }
        copyPsoToCache(_gfxPso, cp.pass0);
        cp.pass0.mesh_code_dwords = std::move(comp0.mesh.code);
        cp.pass0.fs_code_dwords = std::move(comp0.fs.code);
        if (_hasPass1) {
            copyPsoToCache(_pass1GfxPso, cp.pass1);
            cp.pass1.mesh_code_dwords = std::move(cacheMesh1Code);
            cp.pass1.fs_code_dwords = std::move(cacheFs1Code);
        }
        gm::native::IsaCacheEntry newEntry{};
        newEntry.key = meshCacheKey;
        newEntry.gfx_level = cacheEnv.gfx_level;
        newEntry.garnet_abi_version = cacheEnv.garnet_abi_version;
        newEntry.shader_config.num_vgprs = std::max<uint32_t>(comp0.mesh.config.num_vgprs, 1u);
        newEntry.shader_config.num_sgprs = comp0.mesh.config.num_sgprs;
        newEntry.shader_config.wave_size = 32u;
        gm::native::encode_mesh_cache_payload(cp, newEntry.reflection_bytes);
        if (archive && archive->capture) archive->payload = newEntry.reflection_bytes;
        if (canSaveDiskCache) {
            std::lock_guard<std::mutex> dcLock(_core->diskCacheMutex);
            if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(*_core, isWs)) {
                (void)dc->put(newEntry, nullptr);
            }
        }
        gm::native::mtl::store_prewarm_pso_entry(_core, newEntry);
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
- (uint32_t)gmMaxVertexAmplificationCount { return _maxVertexAmplificationCount ? _maxVertexAmplificationCount : 1u; }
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
