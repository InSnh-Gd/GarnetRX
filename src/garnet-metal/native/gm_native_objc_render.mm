/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render.mm - Pure-native Objective-C++
 * MTLRenderPipelineState (AIR -> NIR -> ACO GFX12 via gm_mesa_gfx_bridge.h)
 * and MTLRenderCommandEncoder (direct GFX12 PM4 via NativeGfxRunner).
 */
#import "gm_native_objc_render.h"
#import <objc/message.h>
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_dynlib.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_tile.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_vft.h"

#include "gm_air_metadata.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "gm_mtlb_parser.h"
#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_inline_sampler.h"
#include "gm_native_rt_accel_pure.h"
#include "gm_nir_meta_gfx.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace {

static constexpr uint64_t kStageTableAllocBytes = 8192ull;
static constexpr uint32_t kStBufVaBase = 0u;
static constexpr uint32_t kStBufLenBase = 512u;
static constexpr uint32_t kStTexBase = 1024u;
static constexpr uint32_t kStSampBase = 5120u;
static constexpr uint32_t kStVtxStrideBase = 5632u;

static NSInteger status_code(gm::native::mtl::MtlStatus st) {
    switch (st) {
    case gm::native::mtl::MtlStatus::Unsupported:
        return 1;
    case gm::native::mtl::MtlStatus::InvalidArgument:
    case gm::native::mtl::MtlStatus::OutOfBounds:
    case gm::native::mtl::MtlStatus::Overlap:
        return 5;
    default:
        return 4;
    }
}

/* Lock NativeMetal-AMD GmVertexFormat values against gm_native_mtl_gfx_state.cpp. */
static_assert(GM_VTX_FMT_INVALID == 0u,            "GM_VTX_FMT_INVALID");
static_assert(GM_VTX_FMT_FLOAT == 1u,              "GM_VTX_FMT_FLOAT");
static_assert(GM_VTX_FMT_FLOAT2 == 2u,             "GM_VTX_FMT_FLOAT2");
static_assert(GM_VTX_FMT_FLOAT3 == 3u,             "GM_VTX_FMT_FLOAT3");
static_assert(GM_VTX_FMT_FLOAT4 == 4u,             "GM_VTX_FMT_FLOAT4");
static_assert(GM_VTX_FMT_HALF2 == 5u,              "GM_VTX_FMT_HALF2");
static_assert(GM_VTX_FMT_HALF4 == 6u,              "GM_VTX_FMT_HALF4");
static_assert(GM_VTX_FMT_UCHAR4 == 7u,             "GM_VTX_FMT_UCHAR4");
static_assert(GM_VTX_FMT_UCHAR4_NORM == 8u,        "GM_VTX_FMT_UCHAR4_NORM");
static_assert(GM_VTX_FMT_CHAR4 == 9u,              "GM_VTX_FMT_CHAR4");
static_assert(GM_VTX_FMT_CHAR4_NORM == 10u,        "GM_VTX_FMT_CHAR4_NORM");
static_assert(GM_VTX_FMT_USHORT2 == 11u,           "GM_VTX_FMT_USHORT2");
static_assert(GM_VTX_FMT_USHORT2_NORM == 12u,      "GM_VTX_FMT_USHORT2_NORM");
static_assert(GM_VTX_FMT_USHORT4 == 13u,           "GM_VTX_FMT_USHORT4");
static_assert(GM_VTX_FMT_USHORT4_NORM == 14u,      "GM_VTX_FMT_USHORT4_NORM");
static_assert(GM_VTX_FMT_SHORT2 == 15u,            "GM_VTX_FMT_SHORT2");
static_assert(GM_VTX_FMT_SHORT2_NORM == 16u,       "GM_VTX_FMT_SHORT2_NORM");
static_assert(GM_VTX_FMT_SHORT4 == 17u,            "GM_VTX_FMT_SHORT4");
static_assert(GM_VTX_FMT_SHORT4_NORM == 18u,       "GM_VTX_FMT_SHORT4_NORM");
static_assert(GM_VTX_FMT_UINT == 19u,              "GM_VTX_FMT_UINT");
static_assert(GM_VTX_FMT_UINT2 == 20u,             "GM_VTX_FMT_UINT2");
static_assert(GM_VTX_FMT_UINT3 == 21u,             "GM_VTX_FMT_UINT3");
static_assert(GM_VTX_FMT_UINT4 == 22u,             "GM_VTX_FMT_UINT4");
static_assert(GM_VTX_FMT_INT == 23u,               "GM_VTX_FMT_INT");
static_assert(GM_VTX_FMT_INT2 == 24u,              "GM_VTX_FMT_INT2");
static_assert(GM_VTX_FMT_INT3 == 25u,              "GM_VTX_FMT_INT3");
static_assert(GM_VTX_FMT_INT4 == 26u,              "GM_VTX_FMT_INT4");
static_assert(GM_VTX_FMT_UINT1010102_NORM == 27u,  "GM_VTX_FMT_UINT1010102_NORM");
static_assert(GM_VTX_FMT_INT1010102_NORM == 28u,   "GM_VTX_FMT_INT1010102_NORM");
static_assert(GM_VTX_FMT_BGRA8_NORM == 29u,        "GM_VTX_FMT_BGRA8_NORM");
static_assert(GM_VTX_FMT_UCHAR2 == 30u);
static_assert(GM_VTX_FMT_UCHAR3 == 31u);
static_assert(GM_VTX_FMT_CHAR2 == 32u);
static_assert(GM_VTX_FMT_CHAR3 == 33u);
static_assert(GM_VTX_FMT_UCHAR2_NORM == 34u);
static_assert(GM_VTX_FMT_UCHAR3_NORM == 35u);
static_assert(GM_VTX_FMT_CHAR2_NORM == 36u);
static_assert(GM_VTX_FMT_CHAR3_NORM == 37u);
static_assert(GM_VTX_FMT_USHORT3 == 38u);
static_assert(GM_VTX_FMT_SHORT3 == 39u);
static_assert(GM_VTX_FMT_USHORT3_NORM == 40u);
static_assert(GM_VTX_FMT_SHORT3_NORM == 41u);
static_assert(GM_VTX_FMT_HALF3 == 42u);
static_assert(GM_VTX_FMT_UCHAR == 43u);
static_assert(GM_VTX_FMT_CHAR == 44u);
static_assert(GM_VTX_FMT_UCHAR_NORM == 45u);
static_assert(GM_VTX_FMT_CHAR_NORM == 46u);
static_assert(GM_VTX_FMT_USHORT == 47u);
static_assert(GM_VTX_FMT_SHORT == 48u);
static_assert(GM_VTX_FMT_USHORT_NORM == 49u);
static_assert(GM_VTX_FMT_SHORT_NORM == 50u);
static_assert(GM_VTX_FMT_HALF == 51u);
static_assert(GM_VTX_FMT_FLOATRG11B10 == 52u);
static_assert(GM_VTX_FMT_FLOATRGB9E5 == 53u);

static GmVertexFormat map_mtl_vertex_format(MTLVertexFormat fmt) {
    return static_cast<GmVertexFormat>(
        gm::native::mtl::mtl_vertex_format_to_gm_vtx_fmt(static_cast<uint32_t>(fmt)));
}

static nir_shader * _Nullable lower_air_func_to_nir(GarnetNativeFunction *fn,
                                                    const struct radeon_info *rad_info,
                                                    const struct nir_shader_compiler_options *nir_opts,
                                                    gm::air::GmAirNirOutput &out,
                                                    std::string &out_error,
                                                    const std::vector<std::string> *linked_fn_names = nullptr,
                                                    const std::vector<gm::native::NativeExternalLinkedTarget> *ext_targets = nullptr) {
    NSData *bc = [fn gmBitcodeData];
    NSString *entryName = [fn gmEntryName];
    if (!bc || bc.length == 0 || !entryName || entryName.length == 0) {
        out_error = "function missing AIR bitcode or entry name";
        return nullptr;
    }

    const uint8_t *rawBc = nullptr;
    size_t rawSize = 0u;
    if (!gm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                 static_cast<size_t>(bc.length),
                                 rawBc, rawSize, out_error)) {
        return nullptr;
    }

    auto mod = std::make_shared<gm::air::AirModule>();
    if (!gm::air::parse_air_bitcode(rawBc, rawSize, *mod, out_error) ||
        !gm::air::parse_air_metadata(*mod, out_error)) {
        return nullptr;
    }

    const std::string want(entryName.UTF8String);
    const std::string wantBase = gm::air::extract_itanium_base_name(want);
    const gm::air::AirEntryPointMeta *entry = nullptr;
    for (const auto &ep : mod->entries) {
        if (ep.func_name == want ||
            (!wantBase.empty() && gm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
            entry = &ep;
            break;
        }
    }
    if (!entry) {
        out_error = "AIR entry point not found: " + want;
        return nullptr;
    }

    gm::air::GmAirCompilerOptions compOpts;
    compOpts.nir_options = nir_opts;
    compOpts.max_shared_memory_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;
    compOpts.default_wave_size = 64u;
    compOpts.simdgroup_wave_size = 32u;

    gm::air::GmAirLoweringOptions lowOpts;
    /* Pure-native GFX12 compiles VS and FS separately with independent per-stage
     * Stage Binding Tables; keep desc_set = 0 so gm_mesa_aco_descriptors.cpp:201
     * matches gm_mesa_gfx_abi_io.cpp:42 and lowers inline buffer(0..4) SGPRs
     * instead of reading stage_table_va[slot] from zeroPageVA (NULL deref / GPU fault). */
    lowOpts.fs_desc_set_1 = false;
    /* Pure-native Stage Binding Table has no Tier-1 argbuf descriptor slots (256+);
     * treat struct-of-pointer arguments as Tier-2 64-bit GPU VA loads (BDA). */
    lowOpts.tier2_argbuf = true;
    if (linked_fn_names && !linked_fn_names->empty()) {
        lowOpts.rt_vft_use_remap_table = true;
        std::vector<gm::air::GmAirLinkedFunctionTarget> targets;
        targets.reserve(linked_fn_names->size());
        for (const auto &lname : *linked_fn_names) {
            gm::air::GmAirLinkedFunctionTarget t{};
            t.module = mod;
            t.entry_name = lname;
            targets.push_back(std::move(t));
        }
        for (uint32_t slot = 0u; slot < 31u; ++slot) {
            lowOpts.visible_function_tables[slot] = targets;
        }
    }
    if (ext_targets && !ext_targets->empty()) {
        for (const auto &ext : *ext_targets) {
            if (ext.bitcode.empty() || ext.entry_name.empty()) {
                out_error = "external linked target missing bitcode or entry name";
                return nullptr;
            }
            const uint8_t *extRaw = nullptr;
            size_t extSize = 0u;
            if (!gm::air::unwrap_bitcode(ext.bitcode.data(), ext.bitcode.size(),
                                         extRaw, extSize, out_error)) {
                return nullptr;
            }
            auto emod = std::make_shared<gm::air::AirModule>();
            if (!gm::air::parse_air_bitcode(extRaw, extSize, *emod, out_error) ||
                !gm::air::parse_air_metadata(*emod, out_error)) {
                return nullptr;
            }
            const std::string wantBase = gm::air::extract_itanium_base_name(ext.entry_name);
            std::string matchedEntry;
            for (const auto &ep : emod->entries) {
                if (ep.func_name == ext.entry_name ||
                    (!wantBase.empty() &&
                     gm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
                    matchedEntry = ep.func_name;
                    break;
                }
            }
            if (matchedEntry.empty()) {
                out_error = "external linked function not found in module: " + ext.entry_name;
                return nullptr;
            }
            gm::air::GmAirLinkedFunctionTarget t{};
            t.module = emod;
            t.entry_name = matchedEntry;
            lowOpts.linked_functions[ext.entry_name] = t;
            if (matchedEntry != ext.entry_name) {
                lowOpts.linked_functions[matchedEntry] = std::move(t);
            }
        }
    }

    out = gm::air::lower_air_to_nir(compOpts, *mod, *entry, lowOpts);
    if (out.status != gm::air::GM_AIR_OK || !out.nir) {
        out_error = "lower_air_to_nir failed: " + out.error_detail;
        return nullptr;
    }
    return out.nir;
}

struct StageBindSlot {
    GarnetNativeBuffer *buffer = nil;
    uint64_t baseVA = 0ull;
    uint64_t effectiveVA = 0ull;
    uint64_t length = 0ull;
    bool isTransient = false;
};

struct RecordedColorTarget {
    GarnetNativeTexture *texture = nil;
    NSUInteger level = 0;
    NSUInteger slice = 0;
    GarnetNativeTexture *resolveTexture = nil;
    NSUInteger resolveLevel = 0;
    NSUInteger resolveSlice = 0;
    bool needsResolve = false;
    MTLLoadAction loadAction = MTLLoadActionDontCare;
    MTLStoreAction storeAction = MTLStoreActionDontCare;
    MTLClearColor clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    bool enabled = false;
};

struct RecordedDraw {
    GarnetNativeRenderPipelineState *pipeline = nil;
    GarnetNativeMeshRenderPipelineState *meshPipeline = nil;
    gm::native::NativeGfxDrawCall call;
    gm_native_gfx_viewport_t viewport = {};
    bool hasViewport = false;
    gm_native_gfx_scissor_t scissor = {};
    bool hasScissor = false;
    gm_native_gfx_raster_state_t raster = {};
    bool hasRaster = false;
    gm_native_gfx_depth_stencil_state_t depthStencil = {};
    bool hasDepthStencil = false;
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool hasBlendConstants = false;

    uint64_t vsBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t vsBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    uint64_t fsBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t fsBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    uint64_t objBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t objBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> vsTextures;
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> fsTextures;
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> objTextures;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> vsSamplers;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> fsSamplers;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> objSamplers;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
};

static gm_native_gfx_depth_stencil_state_t default_depth_stencil_state() {
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    ds.front_stencil = {GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP,
                        GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP, 0xFFu, 0xFFu, 0u};
    ds.back_stencil = ds.front_stencil;
    ds.early_z_enable = true;
    return ds;
}

using InlineSamplers = std::vector<std::array<uint32_t, 4>>;
static constexpr size_t kInlineSamplerOffset = kStSampBase +
    (gm::air::kGmInlineSamplerSlotBase - gm::air::kGmSamplerSlotBase) * 16;
static_assert(kInlineSamplerOffset + 16 * 16 <= kStVtxStrideBase);

static bool compile_inline_samplers(const gm::native::NativeSurfaceContext &ctx,
                                    const gm::air::GmAirReflectionMeta &meta,
                                    InlineSamplers &out, std::string &err) {
    for (const auto &sampler : meta.inline_samplers) {
        gm::native::NativeSamplerDesc desc;
        if (sampler.desc_set != 0 || sampler.desc_slot != gm::air::kGmInlineSamplerSlotBase + out.size() ||
            out.size() >= 16 || !gm::native::decode_inline_sampler(sampler, desc)) {
            err = "invalid AIR inline sampler or slot";
            return false;
        }
        if (!ctx.build_sampler_descriptor(desc, out.emplace_back().data(), err)) return false;
    }
    return true;
}

static void populate_stage_table(uint8_t *cpu,
                                 uint64_t zeroPageVA,
                                 const uint64_t bufVAs[gm::native::mtl::kMaxBufferBindings],
                                 const uint32_t bufLens[gm::native::mtl::kMaxBufferBindings],
                                 const std::vector<std::pair<uint32_t, GarnetNativeTexture *>> &textures,
                                 const std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> &samplers) {
    std::memset(cpu, 0, static_cast<size_t>(kStageTableAllocBytes));
    auto *vaTbl = reinterpret_cast<uint64_t *>(cpu + kStBufVaBase);
    auto *lenTbl = reinterpret_cast<uint32_t *>(cpu + kStBufLenBase);
    for (uint32_t i = 0u; i < 32u; ++i) {
        if (i < gm::native::mtl::kMaxBufferBindings && bufVAs[i] != 0ull) {
            vaTbl[i] = bufVAs[i];
            lenTbl[i] = bufLens[i];
        } else {
            vaTbl[i] = zeroPageVA;
            lenTbl[i] = 0u;
        }
    }
    for (const auto &kv : textures) {
        if (kv.first < gm::native::mtl::kGfx12MaxTexBindings && kv.second) {
            uint32_t desc[8] = {};
            if ([kv.second gmBuildSqImgRsrc:desc error:nil]) {
                std::memcpy(cpu + kStTexBase + static_cast<size_t>(kv.first) * 32u, desc, sizeof(desc));
            }
        }
    }
    for (const auto &kv : samplers) {
        if (kv.first < gm::native::mtl::kGfx12MaxSamplerBindings && kv.second) {
            uint32_t desc[4] = {};
            [kv.second gmCopySqImgSamp:desc];
            std::memcpy(cpu + kStSampBase + static_cast<size_t>(kv.first) * 16u, desc, sizeof(desc));
        }
    }
    (void)kStVtxStrideBase;
}

static bool fill_cached_meta_pipeline(gm::native::mtl::GarnetDeviceCore &core,
                                      const GmGfxCompiledPipeline &compiled,
                                      gm::native::mtl::CachedMetaGfxPipeline &out,
                                      std::string &out_error) {
    out = {};
    if (!compiled.ok || compiled.vs.code.empty() || compiled.fs.code.empty()) {
        out_error = compiled.error.empty() ? "meta graphics shader compile failed" : compiled.error;
        return false;
    }
    if (!core.gfxRunner->upload_shader_isa(
            compiled.vs.code.data(), compiled.vs.code.size(), out.vs_code_va, out_error) ||
        !core.gfxRunner->upload_shader_isa(
            compiled.fs.code.data(), compiled.fs.code.size(), out.ps_code_va, out_error)) {
        return false;
    }

    gm::native::mtl::Gfx12StageRsrcInput vsRin;
    vsRin.num_vgprs = std::max<uint32_t>(compiled.vs.config.num_vgprs, 1u);
    vsRin.num_sgprs = compiled.vs.config.num_sgprs;
    vsRin.num_user_sgprs = compiled.vs.num_user_sgprs;
    vsRin.float_mode = compiled.vs.config.float_mode;
    vsRin.wave_size = compiled.vs.wave_size ? compiled.vs.wave_size : 64u;
    vsRin.lds_bytes = compiled.vs.config.lds_size;
    vsRin.scratch_bytes_per_wave = compiled.vs.config.scratch_bytes_per_wave;
    vsRin.is_pixel_shader = false;
    vsRin.has_attr_ring = (compiled.io_link.vs_out_count > 0u);
    vsRin.gs_vgpr_comp_cnt = 1u;
    vsRin.es_vgpr_comp_cnt = 1u;
    gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
    gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);
    out.vs_rsrc1 = vsRegs.rsrc1;
    out.vs_rsrc2 = vsRegs.rsrc2;
    out.vs_rsrc3 = vsRegs.rsrc3;
    out.vs_rsrc4 = vsRegs.rsrc4;
    out.vs_wave32 = (vsRin.wave_size == 32u);

    gm::native::mtl::Gfx12StageRsrcInput fsRin;
    fsRin.num_vgprs = std::max<uint32_t>(compiled.fs.config.num_vgprs, 1u);
    fsRin.num_sgprs = compiled.fs.config.num_sgprs;
    fsRin.num_user_sgprs = compiled.fs.num_user_sgprs;
    fsRin.float_mode = compiled.fs.config.float_mode;
    fsRin.wave_size = compiled.fs.wave_size ? compiled.fs.wave_size : 64u;
    fsRin.scratch_bytes_per_wave = compiled.fs.config.scratch_bytes_per_wave;
    fsRin.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    fsRin.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    fsRin.is_pixel_shader = true;
    fsRin.load_provoking_vtx = compiled.io_link.fs_uses_load_provoking_vtx;
    gm::native::mtl::Gfx12StageRsrcRegs fsRegs;
    gm::native::mtl::encode_gfx12_stage_rsrc(fsRin, fsRegs);
    out.ps_rsrc1 = fsRegs.rsrc1;
    out.ps_rsrc2 = fsRegs.rsrc2;
    out.ps_rsrc3 = fsRegs.rsrc3;
    out.ps_rsrc4 = fsRegs.rsrc4;
    out.ps_wave32 = (fsRin.wave_size == 32u);

    out.spi_gs_out_config_ps = compiled.io_link.spi_vs_out_config;
    out.spi_shader_pos_format = compiled.io_link.spi_shader_pos_format ? compiled.io_link.spi_shader_pos_format : 4u;
    out.spi_shader_z_format = compiled.io_link.spi_shader_z_format;
    out.spi_shader_col_format = compiled.io_link.spi_shader_col_format;
    out.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    out.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    out.spi_ps_in_control = compiled.io_link.spi_ps_in_control;
    out.num_ps_inputs = std::min<uint32_t>(compiled.io_link.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < out.num_ps_inputs; ++i) {
        out.spi_ps_input_cntl[i] = compiled.io_link.ps_input_map[i];
    }
    const uint32_t nggWg = compiled.io_link.ngg_max_workgroup_size ? compiled.io_link.ngg_max_workgroup_size : 128u;
    out.ge_cntl = (nggWg & 0x1FFu) | (256u << 9u);
    out.fs_uses_stage_table = compiled.fs.uses_stage_table;
    out.fs_inline_count = std::min<uint8_t>(compiled.fs.num_inline_buffers, 5u);
    for (uint8_t i = 0u; i < out.fs_inline_count; ++i) {
        out.fs_inline_slots[i] = compiled.fs.inline_buffer_slots[i];
    }
    out.valid = true;
    return true;
}

static gm_native_gfx_pipeline_state_t meta_to_gfx_pso(const gm::native::mtl::CachedMetaGfxPipeline &m) {
    gm_native_gfx_pipeline_state_t p = {};
    p.gs_code_va = m.vs_code_va;
    p.gs_rsrc1 = m.vs_rsrc1;
    p.gs_rsrc2 = m.vs_rsrc2;
    p.gs_rsrc3 = m.vs_rsrc3;
    p.gs_rsrc4 = m.vs_rsrc4;
    p.gs_wave32 = m.vs_wave32;
    p.ps_code_va = m.ps_code_va;
    p.ps_rsrc1 = m.ps_rsrc1;
    p.ps_rsrc2 = m.ps_rsrc2;
    p.ps_rsrc3 = m.ps_rsrc3;
    p.ps_rsrc4 = m.ps_rsrc4;
    p.ps_wave32 = m.ps_wave32;
    p.spi_gs_out_config_ps = m.spi_gs_out_config_ps;
    p.spi_shader_idx_format = 1u;
    p.spi_shader_pos_format = m.spi_shader_pos_format;
    p.spi_shader_z_format = m.spi_shader_z_format;
    p.spi_shader_col_format = m.spi_shader_col_format;
    p.spi_ps_input_ena = m.spi_ps_input_ena;
    p.spi_ps_input_addr = m.spi_ps_input_addr;
    p.spi_ps_in_control = m.spi_ps_in_control;
    p.num_ps_inputs = m.num_ps_inputs;
    for (uint32_t i = 0u; i < m.num_ps_inputs; ++i) {
        p.spi_ps_input_cntl[i] = m.spi_ps_input_cntl[i];
    }
    p.vgt_gs_instance_cnt = (1u << 2u);
    p.ge_cntl = m.ge_cntl;
    p.ge_ngg_subgrp_cntl = 1u;
    p.ge_max_output_per_subgroup = 256u;
    return p;
}

static const gm::native::mtl::CachedMetaGfxPipeline *get_clear_meta_pipeline(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    uint8_t color_rt_mask,
    const std::array<GmColorAttachmentFormat, kGmGfx12MaxColorTargets> &color_fmts,
    bool clear_depth,
    std::string &out_error) {
    uint64_t key = static_cast<uint64_t>(color_rt_mask) | (clear_depth ? (1ull << 8) : 0ull);
    for (uint32_t i = 0u; i < kGmGfx12MaxColorTargets; ++i) {
        key |= (static_cast<uint64_t>(color_fmts[i]) & 0xFu) << (16u + i * 4u);
    }
    auto it = core.metaClearCache.find(key);
    if (it != core.metaClearCache.end()) {
        return &it->second;
    }
    GmMetaClearOptions opts;
    opts.color_rt_mask = color_rt_mask;
    opts.color_formats = color_fmts;
    opts.clear_depth = clear_depth;
    opts.flip_y_in_vs = false;
    opts.record_asm = false;
    opts.record_ir = false;
    GmGfxCompiledPipeline compiled = gm_meta_compile_color_depth_clear(family, opts);
    gm::native::mtl::CachedMetaGfxPipeline cached;
    if (!fill_cached_meta_pipeline(core, compiled, cached, out_error)) {
        return nullptr;
    }
    return &core.metaClearCache.emplace(key, cached).first->second;
}

static const gm::native::mtl::CachedMetaGfxPipeline *get_resolve_meta_pipeline(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    uint32_t sample_count,
    GmColorAttachmentFormat color_fmt,
    std::string &out_error) {
    const uint64_t key = static_cast<uint64_t>(sample_count) | (static_cast<uint64_t>(color_fmt) << 8);
    auto it = core.metaResolveCache.find(key);
    if (it != core.metaResolveCache.end()) {
        return &it->second;
    }
    GmMetaMsaaResolveOptions opts;
    opts.sample_count = sample_count;
    opts.resolve_op = GM_META_RESOLVE_AVERAGE;
    opts.color_format = color_fmt;
    opts.flip_y_in_vs = false;
    opts.record_asm = false;
    opts.record_ir = false;
    GmGfxCompiledPipeline compiled = gm_meta_compile_msaa_resolve(family, opts);
    gm::native::mtl::CachedMetaGfxPipeline cached;
    if (!fill_cached_meta_pipeline(core, compiled, cached, out_error)) {
        return nullptr;
    }
    return &core.metaResolveCache.emplace(key, cached).first->second;
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeRenderPipelineState
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRenderPipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm_native_gfx_pipeline_state_t _gfxPso;
    gm_native_gfx_pso_pm4_chunk_t _bakedPsoPm4;
    gm_native_gfx_blend_state_t _blends[gm::native::mtl::kGfx12MaxColorTargets];
    BOOL _hasFragment;
    InlineSamplers _vsInlineSamplers;
    InlineSamplers _fsInlineSamplers;
    BOOL _vsUsesStageTable;
    BOOL _fsUsesStageTable;
    uint8_t _vsInlineCount;
    uint8_t _vsInlineSlots[kGmGfx12MaxVsInlineBuffers];
    uint8_t _fsInlineCount;
    uint8_t _fsInlineSlots[kGmGfx12MaxFsInlineBuffers];
    uint32_t _vsNumVgprs;
    uint32_t _fsNumVgprs;
    uint32_t _vsLdsBytes;
    uint32_t _vsScratchBytesPerWave;
    uint32_t _fsScratchBytesPerWave;
    uint32_t _sampleCount;
    BOOL _alphaToCoverage;
    BOOL _alphaToOne;
    BOOL _fsUsesDiscard;
    BOOL _fsWritesDepth;
    BOOL _fsWritesStencil;
    std::vector<std::string> _vsLinkedNames;
    std::vector<std::string> _fsLinkedNames;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                   descriptor:descriptor
            outArchivePayload:nullptr
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                    outArchivePayload:(gm::native::ba::ArchiveRenderPayload * _Nullable)outPayload
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newRenderPipelineStateWithDescriptor requires MTLRenderPipelineDescriptor");
        }
        return nil;
    }

    MTLRenderPipelineDescriptor *rpd = static_cast<MTLRenderPipelineDescriptor *>(descriptor);
    id vsObj = rpd.vertexFunction;
    id fsObj = rpd.fragmentFunction;
    if (vsObj && ![vsObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"vertexFunction must be a GarnetNativeFunction");
        }
        return nil;
    }
    if (fsObj && ![fsObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"fragmentFunction must be a GarnetNativeFunction");
        }
        return nil;
    }

    gm::native::mtl::RenderPipelineDescInput in;
    in.has_vertex_function = (vsObj != nil);
    in.vertex_function_type = vsObj ? static_cast<uint64_t>([static_cast<GarnetNativeFunction *>(vsObj) functionType]) : 0ull;
    in.has_fragment_function = (fsObj != nil);
    in.fragment_function_type = fsObj ? static_cast<uint64_t>([static_cast<GarnetNativeFunction *>(fsObj) functionType]) : 0ull;
    in.sample_count = static_cast<uint32_t>(rpd.sampleCount);
    in.alpha_to_coverage = rpd.isAlphaToCoverageEnabled ? true : false;
    in.alpha_to_one = rpd.isAlphaToOneEnabled ? true : false;
    in.depth_format = static_cast<uint32_t>(rpd.depthAttachmentPixelFormat);
    in.stencil_format = static_cast<uint32_t>(rpd.stencilAttachmentPixelFormat);
    in.color_count = gm::native::mtl::kGfx12MaxColorTargets;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
        if (!ca) continue;
        in.colors[i].pixel_format = static_cast<uint32_t>(ca.pixelFormat);
        in.colors[i].blend_enable = ca.isBlendingEnabled ? true : false;
        in.colors[i].src_rgb = static_cast<uint64_t>(ca.sourceRGBBlendFactor);
        in.colors[i].dst_rgb = static_cast<uint64_t>(ca.destinationRGBBlendFactor);
        in.colors[i].op_rgb = static_cast<uint64_t>(ca.rgbBlendOperation);
        in.colors[i].src_alpha = static_cast<uint64_t>(ca.sourceAlphaBlendFactor);
        in.colors[i].dst_alpha = static_cast<uint64_t>(ca.destinationAlphaBlendFactor);
        in.colors[i].op_alpha = static_cast<uint64_t>(ca.alphaBlendOperation);
        in.colors[i].write_mask = static_cast<uint8_t>(ca.writeMask);
    }

    std::string err;
    const char *ampWhy = nullptr;
    if (!gm::native::native_vertex_amp_validate_pipeline(
            static_cast<uint64_t>(rpd.maxVertexAmplificationCount), &ampWhy)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:
                                 ampWhy ? ampWhy : "unsupported maxVertexAmplificationCount"]);
        }
        return nil;
    }
    const auto vst = gm::native::mtl::validate_render_pipeline_desc(in, _blends, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    /* Obtain live radeon_info from compute runner and initialize NativeGfxRunner lazily. */
    const struct radeon_info *radInfo = nullptr;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"device runner not initialized");
            }
            return nil;
        }
        radInfo = core->runner->radeon_info();
    }
    if (!radInfo) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"radeon_info unavailable");
        }
        return nil;
    }

    struct nir_shader_compiler_options nirOpts = {};
    ac_nir_set_options(&radInfo->compiler_info, false, &nirOpts);

    auto collectStageLinked = [&](GarnetNativeFunction *entryFn, id linkedObj,
                                  NSArray *preloadedLibs,
                                  std::vector<std::string> &outNames,
                                  std::vector<gm::native::NativeExternalLinkedTarget> &outExt,
                                  std::string &outErr) -> bool {
        outNames.clear();
        outExt.clear();
        if (linkedObj &&
            [linkedObj respondsToSelector:@selector(groups)] &&
            [(NSDictionary *)[linkedObj performSelector:@selector(groups)] count] > 0) {
            outErr = "UNSUPPORTED: groups in linkedFunctions";
            return false;
        }
        NSArray *binFns = (linkedObj && [linkedObj respondsToSelector:@selector(binaryFunctions)])
                              ? [linkedObj performSelector:@selector(binaryFunctions)]
                              : nil;
        if (preloadedLibs.count > 0 || binFns.count > 0) {
            if (!gm::native::dynlib::native_dynlib_ready(
                    gm::native::mtl::is_current_process_window_server(),
                    std::getenv("GARNET_NATIVE_DYNLIB"))) {
                outErr = "UNSUPPORTED: preloadedLibraries/binaryFunctions disabled (set GARNET_NATIVE_DYNLIB=1)";
                return false;
            }
            NSMutableArray<GarnetNativeDynamicLibrary *> *dynLibs = [NSMutableArray array];
            std::vector<const gm::native::dynlib::DynlibContainer *> containers;
            std::vector<std::string> allPreloadedSyms;
            for (id libObj in preloadedLibs) {
                if (![libObj isKindOfClass:[GarnetNativeDynamicLibrary class]] ||
                    [(GarnetNativeDynamicLibrary *)libObj device] != device) {
                    outErr = "preloadedLibraries must contain GarnetNativeDynamicLibrary on this device";
                    return false;
                }
                auto *dl = static_cast<GarnetNativeDynamicLibrary *>(libObj);
                [dynLibs addObject:dl];
                const auto &c = [dl gmContainer];
                containers.push_back(&c);
                allPreloadedSyms.insert(allPreloadedSyms.end(), c.symbols.begin(), c.symbols.end());
            }
            if (!containers.empty()) {
                std::vector<gm::native::dynlib::ResolvedDynlibSymbol> resolved;
                if (gm::native::dynlib::resolve_dynlib_symbols(
                        allPreloadedSyms, containers, resolved, outErr) !=
                    gm::native::dynlib::DynlibStatus::Ok) {
                    return false;
                }
            }
            std::unordered_set<std::string> addedSyms;
            for (id bfObj in binFns) {
                if (![bfObj isKindOfClass:[GarnetNativeFunction class]] ||
                    [(GarnetNativeFunction *)bfObj device] != device) {
                    outErr = "binaryFunctions must belong to this GarnetDevice";
                    return false;
                }
                auto *bf = static_cast<GarnetNativeFunction *>(bfObj);
                NSString *en = [bf gmEntryName];
                NSData *bc = [bf gmBitcodeData];
                if (!en || en.length == 0 || !bc || bc.length == 0) {
                    outErr = "binaryFunction missing AIR bitcode or entry name";
                    return false;
                }
                bool ok = (dynLibs.count == 0);
                for (GarnetNativeDynamicLibrary *dl in dynLibs) {
                    if ([dl gmExportsSymbol:en]) { ok = true; break; }
                }
                if (!ok) {
                    outErr = std::string("unresolved binaryFunction in preloadedLibraries: ") +
                             en.UTF8String;
                    return false;
                }
                const std::string symName(en.UTF8String);
                if (!addedSyms.insert(symName).second) {
                    continue;
                }
                gm::native::NativeExternalLinkedTarget et;
                const auto *bp = static_cast<const uint8_t *>(bc.bytes);
                et.bitcode.assign(bp, bp + bc.length);
                et.entry_name = symName;
                outExt.push_back(std::move(et));
            }
            for (GarnetNativeDynamicLibrary *dl in dynLibs) {
                const auto &c = [dl gmContainer];
                for (const auto &sym : c.symbols) {
                    if (!addedSyms.insert(sym).second) {
                        continue;
                    }
                    std::vector<uint8_t> bcVec;
                    std::string entryStr;
                    if (![dl gmResolveSymbol:[NSString stringWithUTF8String:sym.c_str()]
                                  outBitcode:bcVec
                                outEntryName:entryStr]) {
                        outErr = "failed to resolve symbol from dynamic library: " + sym;
                        return false;
                    }
                    gm::native::NativeExternalLinkedTarget et;
                    et.bitcode = std::move(bcVec);
                    et.entry_name = std::move(entryStr);
                    outExt.push_back(std::move(et));
                }
            }
        }
        if (!linkedObj) return true;
        std::vector<std::string> pubN, privN;
        NSData *entryBC = [entryFn gmBitcodeData];
        auto pushArr = [&](NSArray *arr, std::vector<std::string> &dst) -> bool {
            for (id fobj in arr) {
                if (![fobj isKindOfClass:[GarnetNativeFunction class]] ||
                    [(GarnetNativeFunction *)fobj device] != device) {
                    outErr = "linked function must belong to this GarnetDevice";
                    return false;
                }
                auto *lfn = static_cast<GarnetNativeFunction *>(fobj);
                NSData *lbc = [lfn gmBitcodeData];
                if (!entryBC || !lbc || ![lbc isEqualToData:entryBC]) {
                    outErr = "UNSUPPORTED: cross-library linkedFunctions require same MTLLibrary";
                    return false;
                }
                NSString *en = [lfn gmEntryName];
                if (!en || en.length == 0) {
                    outErr = "linked function missing entry name";
                    return false;
                }
                dst.emplace_back(en.UTF8String);
            }
            return true;
        };
        if ([linkedObj respondsToSelector:@selector(functions)] &&
            !pushArr([linkedObj performSelector:@selector(functions)], pubN)) return false;
        if ([linkedObj respondsToSelector:@selector(privateFunctions)] &&
            !pushArr([linkedObj performSelector:@selector(privateFunctions)], privN)) return false;
        if ((pubN.empty() && privN.empty())) return true;
        if (!gm::native::vft::native_vft_enabled(std::getenv("GARNET_NATIVE_VFT"))) {
            outErr = "UNSUPPORTED: linkedFunctions disabled (set GARNET_NATIVE_VFT=1)";
            return false;
        }
        return gm::native::vft::collect_linked_function_names(pubN, privN, outNames, outErr);
    };

    std::vector<gm::native::NativeExternalLinkedTarget> vsExtTargets, fsExtTargets;
    NSArray *vsPreloaded = [rpd respondsToSelector:@selector(vertexPreloadedLibraries)]
                               ? rpd.vertexPreloadedLibraries
                               : nil;
    NSArray *fsPreloaded = [rpd respondsToSelector:@selector(fragmentPreloadedLibraries)]
                               ? rpd.fragmentPreloadedLibraries
                               : nil;
    id vsLinked = [rpd respondsToSelector:@selector(vertexLinkedFunctions)]
                      ? rpd.vertexLinkedFunctions
                      : nil;
    id fsLinked = [rpd respondsToSelector:@selector(fragmentLinkedFunctions)]
                      ? rpd.fragmentLinkedFunctions
                      : nil;
    if ((vsLinked || vsPreloaded.count > 0) &&
        !collectStageLinked(static_cast<GarnetNativeFunction *>(vsObj),
                            vsLinked, vsPreloaded, _vsLinkedNames, vsExtTargets, err)) {
        if (error) *error = [GarnetNativeDynamicLibrary gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure)
                                                               detail:@(err.c_str())];
        return nil;
    }
    if (fsObj && (fsLinked || fsPreloaded.count > 0) &&
        !collectStageLinked(static_cast<GarnetNativeFunction *>(fsObj),
                            fsLinked, fsPreloaded, _fsLinkedNames, fsExtTargets, err)) {
        if (error) *error = [GarnetNativeDynamicLibrary gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure)
                                                               detail:@(err.c_str())];
        return nil;
    }

    gm::air::GmAirNirOutput vsNirOut, fsNirOut;
    nir_shader *vsNir = lower_air_func_to_nir(
        static_cast<GarnetNativeFunction *>(vsObj), radInfo, &nirOpts, vsNirOut, err,
        _vsLinkedNames.empty() ? nullptr : &_vsLinkedNames,
        vsExtTargets.empty() ? nullptr : &vsExtTargets);
    if (!vsNir) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"VS AIR->NIR failed: %s", err.c_str()]);
        }
        return nil;
    }

    nir_shader *fsNir = nullptr;
    if (fsObj) {
        fsNir = lower_air_func_to_nir(
            static_cast<GarnetNativeFunction *>(fsObj), radInfo, &nirOpts, fsNirOut, err,
            _fsLinkedNames.empty() ? nullptr : &_fsLinkedNames,
            fsExtTargets.empty() ? nullptr : &fsExtTargets);
        if (!fsNir) {
            ralloc_free(vsNir);
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"FS AIR->NIR failed: %s", err.c_str()]);
            }
            return nil;
        }
    }

    if (!compile_inline_samplers(core->surfaceCtx, vsNirOut.meta, _vsInlineSamplers, err) ||
        !compile_inline_samplers(core->surfaceCtx, fsNirOut.meta, _fsInlineSamplers, err)) {
        ralloc_free(vsNir);
        if (fsNir) ralloc_free(fsNir);
        if (error) *error = gm::native::mtl::make_native_objc_error(3, @(err.c_str()));
        return nil;
    }

    GmGfxCompileOptions copts;
    copts.family = radInfo->family;
    copts.raster_sample_count = in.sample_count;
    if (fsNir && in.sample_count > 1u) {
        nir_shader_gather_info(fsNir, nir_shader_get_entrypoint(fsNir));
        copts.sample_shading = fsNir->info.fs.uses_sample_shading ||
            BITSET_TEST(fsNir->info.system_values_read, SYSTEM_VALUE_SAMPLE_ID) ||
            BITSET_TEST(fsNir->info.system_values_read, SYSTEM_VALUE_SAMPLE_POS);
    }
    copts.alpha_to_coverage = in.alpha_to_coverage;
    copts.alpha_to_one = in.alpha_to_one;
    copts.flip_y_in_vs = false; /* Viewport handles Metal Y-flip */
    copts.enable_inline_buffer_sgprs = true;
    copts.record_asm = false;
    copts.record_ir = false;
    copts.vs_requires_simdgroup_32 = vsNirOut.meta.requires_simdgroup_32;
    copts.fs_requires_simdgroup_32 = fsObj ? fsNirOut.meta.requires_simdgroup_32 : false;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        copts.color_formats[i] = static_cast<GmColorAttachmentFormat>(
            gm::native::mtl::mtl_format_to_color_attachment_fmt(in.colors[i].pixel_format));
        copts.color_write_masks[i] = _blends[i].write_mask & 0xFu;
    }

    if (rpd.vertexDescriptor) {
        MTLVertexDescriptor *vd = rpd.vertexDescriptor;
        const uint32_t maxLayouts = std::min<uint32_t>(kGmGfx12MaxVertexBuffers, 31u);
        for (uint32_t i = 0u; i < maxLayouts; ++i) {
            MTLVertexBufferLayoutDescriptor *ld = vd.layouts[i];
            if (!ld || ld.stride == 0) continue;
            copts.vertex_descriptor.layouts[i].stride = static_cast<uint32_t>(ld.stride);
            copts.vertex_descriptor.layouts[i].step_rate = static_cast<uint32_t>(ld.stepRate);
            switch (ld.stepFunction) {
            case MTLVertexStepFunctionConstant:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_CONSTANT;
                break;
            case MTLVertexStepFunctionPerInstance:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_INSTANCE;
                break;
            default:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_VERTEX;
                break;
            }
        }
        const uint32_t maxAttribs = std::min<uint32_t>(kGmGfx12MaxVertexAttribs, 31u);
        for (uint32_t i = 0u; i < maxAttribs; ++i) {
            MTLVertexAttributeDescriptor *ad = vd.attributes[i];
            if (!ad || ad.format == MTLVertexFormatInvalid) continue;
            const GmVertexFormat gvf = map_mtl_vertex_format(ad.format);
            if (gvf == GM_VTX_FMT_INVALID) {
                ralloc_free(vsNir);
                if (fsNir) ralloc_free(fsNir);
                if (error) {
                    const uint32_t rawFmt = static_cast<uint32_t>(ad.format);
                    const auto *vt = gm::native::mtl::lookup_mtl_vertex_format(rawFmt);
                    const char *reason = vt
                        ? "not yet lowered in NativeMetal-AMD GmVertexFormat"
                        : "unknown/unsupported MTLVertexFormat";
                    *error = gm::native::mtl::make_native_objc_error(
                        1, [NSString stringWithFormat:
                                @"UNSUPPORTED: MTLVertexFormat=%lu (%s) at attribute %u: %s",
                                static_cast<unsigned long>(ad.format),
                                vt ? vt->name : "Unknown",
                                i, reason]);
                }
                return nil;
            }
            GmVertexAttribute attr;
            attr.attribute_index = i;
            attr.buffer_index = static_cast<uint32_t>(ad.bufferIndex);
            attr.offset = static_cast<uint32_t>(ad.offset);
            attr.format = gvf;
            copts.vertex_descriptor.attributes.push_back(attr);
        }
    }

    GmGfxCompiledPipeline compiled = gm_mesa_compile_graphics_gfx12(vsNir, fsNir, radInfo, copts);
    ralloc_free(vsNir);
    if (fsNir) {
        ralloc_free(fsNir);
    }
    if (!compiled.ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"GFX12 graphics compile failed: %s",
                                              compiled.error.c_str()]);
        }
        return nil;
    }

    /* Lazily init NativeGfxRunner and upload VS/FS ISA to executable VRAM heap. */
    uint64_t vsCodeVA = 0ull;
    uint64_t fsCodeVA = 0ull;
    {
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"NativeGfxRunner::init failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (!core->gfxRunner->upload_shader_isa(
                compiled.vs.code.data(), compiled.vs.code.size(), vsCodeVA, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"VS ISA upload failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (fsObj && compiled.fs.ok && !compiled.fs.code.empty()) {
            if (!core->gfxRunner->upload_shader_isa(
                    compiled.fs.code.data(), compiled.fs.code.size(), fsCodeVA, err)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"FS ISA upload failed: %s", err.c_str()]);
                }
                return nil;
            }
        }
    }

    gm::native::mtl::Gfx12StageRsrcInput vsRin;
    vsRin.num_vgprs = std::max<uint32_t>(compiled.vs.config.num_vgprs, 1u);
    vsRin.num_sgprs = compiled.vs.config.num_sgprs;
    vsRin.num_user_sgprs = compiled.vs.num_user_sgprs;
    vsRin.float_mode = compiled.vs.config.float_mode;
    vsRin.wave_size = compiled.vs.wave_size ? compiled.vs.wave_size : 64u;
    vsRin.lds_bytes = compiled.vs.config.lds_size;
    vsRin.scratch_bytes_per_wave = compiled.vs.config.scratch_bytes_per_wave;
    vsRin.is_pixel_shader = false;
    vsRin.has_attr_ring = (compiled.io_link.vs_out_count > 0u);
    vsRin.gs_vgpr_comp_cnt = 1u;
    vsRin.es_vgpr_comp_cnt = 1u;
    gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
    gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);

    gm::native::mtl::Gfx12StageRsrcRegs fsRegs = {};
    if (fsCodeVA != 0ull) {
        gm::native::mtl::Gfx12StageRsrcInput fsRin;
        fsRin.num_vgprs = std::max<uint32_t>(compiled.fs.config.num_vgprs, 1u);
        fsRin.num_sgprs = compiled.fs.config.num_sgprs;
        fsRin.num_user_sgprs = compiled.fs.num_user_sgprs;
        fsRin.float_mode = compiled.fs.config.float_mode;
        fsRin.wave_size = compiled.fs.wave_size ? compiled.fs.wave_size : 64u;
        fsRin.scratch_bytes_per_wave = compiled.fs.config.scratch_bytes_per_wave;
        fsRin.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
        fsRin.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
        fsRin.is_pixel_shader = true;
        fsRin.load_provoking_vtx = compiled.io_link.fs_uses_load_provoking_vtx;
        gm::native::mtl::encode_gfx12_stage_rsrc(fsRin, fsRegs);
    }

    _gfxPso = {};
    _gfxPso.gs_code_va = vsCodeVA;
    _gfxPso.gs_rsrc1 = vsRegs.rsrc1;
    _gfxPso.gs_rsrc2 = vsRegs.rsrc2;
    _gfxPso.gs_rsrc3 = vsRegs.rsrc3;
    _gfxPso.gs_rsrc4 = vsRegs.rsrc4;
    _gfxPso.gs_wave32 = (vsRin.wave_size == 32u);

    _gfxPso.ps_code_va = fsCodeVA;
    _gfxPso.ps_rsrc1 = fsRegs.rsrc1;
    _gfxPso.ps_rsrc2 = fsRegs.rsrc2;
    _gfxPso.ps_rsrc3 = fsRegs.rsrc3;
    _gfxPso.ps_rsrc4 = fsRegs.rsrc4;
    _gfxPso.ps_wave32 = (compiled.fs.wave_size == 32u);

    _gfxPso.spi_gs_out_config_ps = compiled.io_link.spi_vs_out_config;
    _gfxPso.spi_shader_idx_format = 1u; /* IDX0 = 1COMP (GFX12 NGG) */
    _gfxPso.spi_shader_pos_format = compiled.io_link.spi_shader_pos_format ? compiled.io_link.spi_shader_pos_format : 4u;
    _gfxPso.spi_shader_z_format = compiled.io_link.spi_shader_z_format;
    _gfxPso.spi_shader_col_format = compiled.io_link.spi_shader_col_format;
    _gfxPso.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    _gfxPso.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    _gfxPso.spi_ps_in_control = compiled.io_link.spi_ps_in_control;
    _gfxPso.pa_cl_vs_out_cntl = compiled.io_link.pa_cl_vs_out_cntl;
    _gfxPso.sample_shading = copts.sample_shading;
    _gfxPso.raster_samples = in.sample_count;
    _gfxPso.fs_uses_point_coord = compiled.io_link.fs_uses_point_coord;
    _gfxPso.vs_writes_point_size = compiled.io_link.vs_writes_point_size;
    _gfxPso.num_ps_inputs = std::min<uint32_t>(compiled.io_link.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < _gfxPso.num_ps_inputs; ++i) {
        _gfxPso.spi_ps_input_cntl[i] = compiled.io_link.ps_input_map[i];
    }
    _gfxPso.vgt_gs_instance_cnt = (1u << 2u);
    _gfxPso.vgt_primitiveid_en = compiled.io_link.vs_exports_prim_id ? 1u : 0u;
    const uint32_t nggWg = compiled.io_link.ngg_max_workgroup_size ? compiled.io_link.ngg_max_workgroup_size : 128u;
    _gfxPso.ge_cntl = (nggWg & 0x1FFu) | (256u << 9u);
    _gfxPso.ge_ngg_subgrp_cntl = 1u;
    _gfxPso.ge_max_output_per_subgroup = 256u;

    /* Pre-bake static GFX12 pipeline registers into a compact PM4 dword chunk (0xB8/0xBA/0xBE pairs). */
    gm_native_gfx_bake_pipeline_pm4(&_gfxPso, nullptr, gm_native_pm4_pairs_enabled(), &_bakedPsoPm4);

    _hasFragment = (fsCodeVA != 0ull);
    _vsUsesStageTable = compiled.vs.uses_stage_table ? YES : NO;
    _fsUsesStageTable = compiled.fs.uses_stage_table ? YES : NO;
    _vsInlineCount = compiled.vs.num_inline_buffers;
    for (uint8_t i = 0; i < kGmGfx12MaxVsInlineBuffers; ++i) {
        _vsInlineSlots[i] = compiled.vs.inline_buffer_slots[i];
    }
    _fsInlineCount = compiled.fs.num_inline_buffers;
    for (uint8_t i = 0; i < kGmGfx12MaxFsInlineBuffers; ++i) {
        _fsInlineSlots[i] = compiled.fs.inline_buffer_slots[i];
    }
    _vsNumVgprs = vsRin.num_vgprs;
    _fsNumVgprs = fsCodeVA ? std::max<uint32_t>(compiled.fs.config.num_vgprs, 1u) : 0u;
    _vsLdsBytes = vsRin.lds_bytes;
    _vsScratchBytesPerWave = vsRin.scratch_bytes_per_wave;
    _fsScratchBytesPerWave = fsCodeVA ? compiled.fs.config.scratch_bytes_per_wave : 0u;
    _sampleCount = in.sample_count;
    _alphaToCoverage = in.alpha_to_coverage ? YES : NO;
    _alphaToOne = in.alpha_to_one ? YES : NO;
    _fsUsesDiscard = compiled.io_link.fs_uses_discard ? YES : NO;
    _fsWritesDepth = compiled.io_link.fs_writes_depth ? YES : NO;
    _fsWritesStencil = compiled.io_link.fs_writes_stencil ? YES : NO;

    if (outPayload) {
        gm::native::ba::ArchiveRenderPayload p{};
        auto fillStage = [](const auto &st,
                            const InlineSamplers &smps,
                            gm::native::ba::ArchiveGfxStagePayload &dst) {
            dst.shader_config.num_sgprs = st.config.num_sgprs;
            dst.shader_config.num_vgprs = std::max<uint32_t>(st.config.num_vgprs, 1u);
            dst.shader_config.num_shared_vgprs = st.config.num_shared_vgprs;
            dst.shader_config.spilled_sgprs = st.config.spilled_sgprs;
            dst.shader_config.spilled_vgprs = st.config.spilled_vgprs;
            dst.shader_config.lds_size = st.config.lds_size;
            dst.shader_config.float_mode = st.config.float_mode;
            dst.shader_config.scratch_bytes_per_wave = st.config.scratch_bytes_per_wave;
            dst.shader_config.flags = st.config.wgp_mode ? 1u : 0u;
            dst.wave_size = st.wave_size ? st.wave_size : 64u;
            dst.num_user_sgprs = st.num_user_sgprs;
            dst.uses_stage_table = st.uses_stage_table ? 1u : 0u;
            dst.num_inline_buffers = std::min<uint8_t>(st.num_inline_buffers,
                                                       static_cast<uint8_t>(gm::native::ba::kMaxInlineBuffers));
            for (uint8_t i = 0u; i < dst.num_inline_buffers; ++i) {
                dst.inline_buffer_slots[i] = st.inline_buffer_slots[i];
            }
            dst.inline_samplers = smps;
            dst.code_dwords = st.code;
        };
        fillStage(compiled.vs, _vsInlineSamplers, p.vs);
        p.has_fragment = (fsCodeVA != 0ull) ? 1u : 0u;
        if (p.has_fragment) {
            fillStage(compiled.fs, _fsInlineSamplers, p.fs);
        }
        p.spi_vs_out_config = compiled.io_link.spi_vs_out_config;
        p.spi_shader_pos_format = _gfxPso.spi_shader_pos_format;
        p.spi_shader_z_format = _gfxPso.spi_shader_z_format;
        p.spi_shader_col_format = _gfxPso.spi_shader_col_format;
        p.spi_ps_input_ena = _gfxPso.spi_ps_input_ena;
        p.spi_ps_input_addr = _gfxPso.spi_ps_input_addr;
        p.spi_ps_in_control = _gfxPso.spi_ps_in_control;
        p.pa_cl_vs_out_cntl = _gfxPso.pa_cl_vs_out_cntl;
        p.ngg_max_workgroup_size = nggWg;
        p.vs_out_count = compiled.io_link.vs_out_count;
        p.num_ps_inputs = _gfxPso.num_ps_inputs;
        for (uint32_t i = 0u; i < p.num_ps_inputs; ++i) {
            p.ps_input_map[i] = _gfxPso.spi_ps_input_cntl[i];
        }
        p.io_flags =
            (compiled.io_link.vs_writes_point_size ? (1u << 0) : 0u) |
            (compiled.io_link.vs_exports_prim_id ? (1u << 1) : 0u) |
            (compiled.io_link.fs_uses_point_coord ? (1u << 2) : 0u) |
            (compiled.io_link.fs_uses_load_provoking_vtx ? (1u << 3) : 0u) |
            (compiled.io_link.fs_uses_discard ? (1u << 4) : 0u) |
            (compiled.io_link.fs_writes_depth ? (1u << 5) : 0u) |
            (compiled.io_link.fs_writes_stencil ? (1u << 6) : 0u) |
            (copts.sample_shading ? (1u << 7) : 0u) |
            (in.alpha_to_coverage ? (1u << 8) : 0u) |
            (in.alpha_to_one ? (1u << 9) : 0u);
        p.sample_count = in.sample_count;
        for (uint32_t i = 0u; i < gm::native::ba::kMaxColorTargets; ++i) {
            p.blends[i].blend_enable = _blends[i].blend_enable ? 1u : 0u;
            p.blends[i].write_mask = _blends[i].write_mask;
            p.blends[i].src_rgb = _blends[i].src_rgb;
            p.blends[i].dst_rgb = _blends[i].dst_rgb;
            p.blends[i].op_rgb = _blends[i].op_rgb;
            p.blends[i].src_alpha = _blends[i].src_alpha;
            p.blends[i].dst_alpha = _blends[i].dst_alpha;
            p.blends[i].op_alpha = _blends[i].op_alpha;
        }
        *outPayload = std::move(p);
    }

    _core = std::move(core);
    _device = device;
    _label = [rpd.label copy];
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                       archivePayload:(const gm::native::ba::ArchiveRenderPayload &)payload
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]] ||
        payload.vs.code_dwords.empty() ||
        (payload.has_fragment && payload.fs.code_dwords.empty())) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid render archive payload or descriptor");
        }
        return nil;
    }
    MTLRenderPipelineDescriptor *rpd = static_cast<MTLRenderPipelineDescriptor *>(descriptor);

    uint64_t vsCodeVA = 0ull;
    uint64_t fsCodeVA = 0ull;
    std::string err;
    {
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"NativeGfxRunner::init failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (!core->gfxRunner->upload_shader_isa(
                payload.vs.code_dwords.data(), payload.vs.code_dwords.size(), vsCodeVA, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"archive VS ISA upload failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (payload.has_fragment) {
            if (!core->gfxRunner->upload_shader_isa(
                    payload.fs.code_dwords.data(), payload.fs.code_dwords.size(), fsCodeVA, err)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"archive FS ISA upload failed: %s", err.c_str()]);
                }
                return nil;
            }
        }
    }

    gm::native::mtl::Gfx12StageRsrcInput vsRin;
    vsRin.num_vgprs = std::max<uint32_t>(payload.vs.shader_config.num_vgprs, 1u);
    vsRin.num_sgprs = payload.vs.shader_config.num_sgprs;
    vsRin.num_user_sgprs = payload.vs.num_user_sgprs;
    vsRin.float_mode = payload.vs.shader_config.float_mode;
    vsRin.wave_size = payload.vs.wave_size ? payload.vs.wave_size : 64u;
    vsRin.lds_bytes = payload.vs.shader_config.lds_size;
    vsRin.scratch_bytes_per_wave = payload.vs.shader_config.scratch_bytes_per_wave;
    vsRin.is_pixel_shader = false;
    vsRin.has_attr_ring = (payload.vs_out_count > 0u);
    vsRin.gs_vgpr_comp_cnt = 1u;
    vsRin.es_vgpr_comp_cnt = 1u;
    gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
    gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);

    gm::native::mtl::Gfx12StageRsrcRegs fsRegs = {};
    if (fsCodeVA != 0ull) {
        gm::native::mtl::Gfx12StageRsrcInput fsRin;
        fsRin.num_vgprs = std::max<uint32_t>(payload.fs.shader_config.num_vgprs, 1u);
        fsRin.num_sgprs = payload.fs.shader_config.num_sgprs;
        fsRin.num_user_sgprs = payload.fs.num_user_sgprs;
        fsRin.float_mode = payload.fs.shader_config.float_mode;
        fsRin.wave_size = payload.fs.wave_size ? payload.fs.wave_size : 64u;
        fsRin.scratch_bytes_per_wave = payload.fs.shader_config.scratch_bytes_per_wave;
        fsRin.spi_ps_input_ena = payload.spi_ps_input_ena;
        fsRin.spi_ps_input_addr = payload.spi_ps_input_addr;
        fsRin.is_pixel_shader = true;
        fsRin.load_provoking_vtx = (payload.io_flags & (1u << 3)) != 0u;
        gm::native::mtl::encode_gfx12_stage_rsrc(fsRin, fsRegs);
    }

    _gfxPso = {};
    _gfxPso.gs_code_va = vsCodeVA;
    _gfxPso.gs_rsrc1 = vsRegs.rsrc1;
    _gfxPso.gs_rsrc2 = vsRegs.rsrc2;
    _gfxPso.gs_rsrc3 = vsRegs.rsrc3;
    _gfxPso.gs_rsrc4 = vsRegs.rsrc4;
    _gfxPso.gs_wave32 = (vsRin.wave_size == 32u);
    _gfxPso.ps_code_va = fsCodeVA;
    _gfxPso.ps_rsrc1 = fsRegs.rsrc1;
    _gfxPso.ps_rsrc2 = fsRegs.rsrc2;
    _gfxPso.ps_rsrc3 = fsRegs.rsrc3;
    _gfxPso.ps_rsrc4 = fsRegs.rsrc4;
    _gfxPso.ps_wave32 = (payload.fs.wave_size == 32u);
    _gfxPso.spi_gs_out_config_ps = payload.spi_vs_out_config;
    _gfxPso.spi_shader_idx_format = 1u;
    _gfxPso.spi_shader_pos_format = payload.spi_shader_pos_format ? payload.spi_shader_pos_format : 4u;
    _gfxPso.spi_shader_z_format = payload.spi_shader_z_format;
    _gfxPso.spi_shader_col_format = payload.spi_shader_col_format;
    _gfxPso.spi_ps_input_ena = payload.spi_ps_input_ena;
    _gfxPso.spi_ps_input_addr = payload.spi_ps_input_addr;
    _gfxPso.spi_ps_in_control = payload.spi_ps_in_control;
    _gfxPso.pa_cl_vs_out_cntl = payload.pa_cl_vs_out_cntl;
    _gfxPso.sample_shading = (payload.io_flags & (1u << 7)) != 0u;
    _gfxPso.raster_samples = payload.sample_count;
    _gfxPso.fs_uses_point_coord = (payload.io_flags & (1u << 2)) != 0u;
    _gfxPso.vs_writes_point_size = (payload.io_flags & (1u << 0)) != 0u;
    _gfxPso.num_ps_inputs = std::min<uint32_t>(payload.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < _gfxPso.num_ps_inputs; ++i) {
        _gfxPso.spi_ps_input_cntl[i] = payload.ps_input_map[i];
    }
    _gfxPso.vgt_gs_instance_cnt = (1u << 2u);
    _gfxPso.vgt_primitiveid_en = (payload.io_flags & (1u << 1)) != 0u ? 1u : 0u;
    const uint32_t nggWg = payload.ngg_max_workgroup_size ? payload.ngg_max_workgroup_size : 128u;
    _gfxPso.ge_cntl = (nggWg & 0x1FFu) | (256u << 9u);
    _gfxPso.ge_ngg_subgrp_cntl = 1u;
    _gfxPso.ge_max_output_per_subgroup = 256u;
    gm_native_gfx_bake_pipeline_pm4(&_gfxPso, nullptr, gm_native_pm4_pairs_enabled(), &_bakedPsoPm4);

    for (uint32_t i = 0u; i < gm::native::ba::kMaxColorTargets; ++i) {
        _blends[i].blend_enable = payload.blends[i].blend_enable != 0u;
        _blends[i].write_mask = payload.blends[i].write_mask;
        _blends[i].src_rgb = static_cast<uint8_t>(payload.blends[i].src_rgb);
        _blends[i].dst_rgb = static_cast<uint8_t>(payload.blends[i].dst_rgb);
        _blends[i].op_rgb = static_cast<uint8_t>(payload.blends[i].op_rgb);
        _blends[i].src_alpha = static_cast<uint8_t>(payload.blends[i].src_alpha);
        _blends[i].dst_alpha = static_cast<uint8_t>(payload.blends[i].dst_alpha);
        _blends[i].op_alpha = static_cast<uint8_t>(payload.blends[i].op_alpha);
    }

    _hasFragment = (fsCodeVA != 0ull);
    _vsInlineSamplers = payload.vs.inline_samplers;
    _fsInlineSamplers = payload.fs.inline_samplers;
    _vsUsesStageTable = payload.vs.uses_stage_table ? YES : NO;
    _fsUsesStageTable = payload.fs.uses_stage_table ? YES : NO;
    _vsInlineCount = payload.vs.num_inline_buffers;
    for (uint8_t i = 0; i < kGmGfx12MaxVsInlineBuffers && i < gm::native::ba::kMaxInlineBuffers; ++i) {
        _vsInlineSlots[i] = payload.vs.inline_buffer_slots[i];
    }
    _fsInlineCount = payload.fs.num_inline_buffers;
    for (uint8_t i = 0; i < kGmGfx12MaxFsInlineBuffers && i < gm::native::ba::kMaxInlineBuffers; ++i) {
        _fsInlineSlots[i] = payload.fs.inline_buffer_slots[i];
    }
    _vsNumVgprs = vsRin.num_vgprs;
    _fsNumVgprs = fsCodeVA ? std::max<uint32_t>(payload.fs.shader_config.num_vgprs, 1u) : 0u;
    _vsLdsBytes = vsRin.lds_bytes;
    _vsScratchBytesPerWave = vsRin.scratch_bytes_per_wave;
    _fsScratchBytesPerWave = fsCodeVA ? payload.fs.shader_config.scratch_bytes_per_wave : 0u;
    _sampleCount = payload.sample_count;
    _alphaToCoverage = (payload.io_flags & (1u << 8)) != 0u ? YES : NO;
    _alphaToOne = (payload.io_flags & (1u << 9)) != 0u ? YES : NO;
    _fsUsesDiscard = (payload.io_flags & (1u << 4)) != 0u ? YES : NO;
    _fsWritesDepth = (payload.io_flags & (1u << 5)) != 0u ? YES : NO;
    _fsWritesStencil = (payload.io_flags & (1u << 6)) != 0u ? YES : NO;

    _core = std::move(core);
    _device = device;
    _label = [rpd.label copy];
    return self;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup { return 128; }
- (NSUInteger)threadExecutionWidth { return _gfxPso.ps_wave32 ? 32 : 64; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState { return _gfxPso; }
- (const gm_native_gfx_pso_pm4_chunk_t &)gmBakedPipelinePm4 { return _bakedPsoPm4; }
- (const gm_native_gfx_blend_state_t &)gmBlendForAttachment:(NSUInteger)index {
    static const gm_native_gfx_blend_state_t kDefault = {false, 1, 0, 0, 1, 0, 0, 0xFu};
    return (index < gm::native::mtl::kGfx12MaxColorTargets) ? _blends[index] : kDefault;
}
- (BOOL)gmHasFragmentStage { return _hasFragment; }
- (void)gmWriteInlineSamplers:(void *)table fragment:(BOOL)fragment {
    const auto &samplers = fragment ? _fsInlineSamplers : _vsInlineSamplers;
    if (!samplers.empty())
        std::memcpy(static_cast<uint8_t *>(table) + kInlineSamplerOffset,
                    samplers.data(), samplers.size() * sizeof(samplers.front()));
}

- (BOOL)gmVsUsesStageTable { return _vsUsesStageTable; }
- (BOOL)gmFsUsesStageTable { return _fsUsesStageTable; }
- (uint8_t)gmVsInlineCount { return _vsInlineCount; }
- (uint8_t)gmVsInlineSlot:(uint8_t)i { return (i < kGmGfx12MaxVsInlineBuffers) ? _vsInlineSlots[i] : 0xFFu; }
- (uint8_t)gmFsInlineCount { return _fsInlineCount; }
- (uint8_t)gmFsInlineSlot:(uint8_t)i { return (i < kGmGfx12MaxFsInlineBuffers) ? _fsInlineSlots[i] : 0xFFu; }
- (uint32_t)gmVsNumVgprs { return _vsNumVgprs; }
- (uint32_t)gmFsNumVgprs { return _fsNumVgprs; }
- (uint32_t)gmVsLdsBytes { return _vsLdsBytes; }
- (uint32_t)gmMaxScratchBytesPerWave {
    return std::max(_vsScratchBytesPerWave, _fsScratchBytesPerWave);
}
- (uint32_t)gmSampleCount { return _sampleCount; }
- (BOOL)gmAlphaToCoverage { return _alphaToCoverage; }
- (BOOL)gmAlphaToOne { return _alphaToOne; }
- (BOOL)gmFsUsesDiscard { return _fsUsesDiscard; }
- (BOOL)gmFsWritesDepth { return _fsWritesDepth; }
- (nullable id)functionHandleWithFunction:(id)function stage:(MTLRenderStages)stage {
    if (![function isKindOfClass:[GarnetNativeFunction class]]) {
        return nil;
    }
    if (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment) {
        return nil;
    }
    const bool isFrag = (stage == MTLRenderStageFragment);
    const auto &names = isFrag ? _fsLinkedNames : _vsLinkedNames;
    const void *ownerToken = static_cast<const void *>(isFrag ? &_fsLinkedNames : &_vsLinkedNames);
    auto *fn = static_cast<GarnetNativeFunction *>(function);
    NSString *wantEntry = [fn gmEntryName];
    if (!wantEntry || wantEntry.length == 0) {
        return nil;
    }
    const std::string want(wantEntry.UTF8String);
    for (uint32_t i = 0u; i < static_cast<uint32_t>(names.size()); ++i) {
        if (names[i] == want) {
            return [[GarnetNativeFunctionHandle alloc] initWithDevice:_device
                                                                 name:fn.name ?: wantEntry
                                                         functionType:fn.functionType
                                                          targetIndex:i
                                                           ownerToken:ownerToken];
        }
    }
    return nil;
}
- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage {
    if (!descriptor || ![descriptor respondsToSelector:@selector(functionCount)]) {
        return nil;
    }
    if (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment) {
        return nil;
    }
    const bool isFrag = (stage == MTLRenderStageFragment);
    const auto &names = isFrag ? _fsLinkedNames : _vsLinkedNames;
    const void *ownerToken = static_cast<const void *>(isFrag ? &_fsLinkedNames : &_vsLinkedNames);
    const NSUInteger cnt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
        descriptor, @selector(functionCount));
    return [[GarnetNativeVisibleFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:cnt
         targetCount:static_cast<uint32_t>(names.size())
          ownerToken:ownerToken
               error:nil];
}
- (BOOL)gmFsWritesStencil { return _fsWritesStencil; }

@end

/* -------------------------------------------------------------------------
 * GarnetNativeRenderCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRenderCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    uint32_t _targetW;
    uint32_t _targetH;
    uint32_t _targetSamples;
    std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> _colors;
    GarnetNativeTexture *_depthTex;
    MTLLoadAction _depthLoad;
    MTLStoreAction _depthStore;
    double _clearDepth;
    GarnetNativeTexture *_stencilTex;
    MTLLoadAction _stencilLoad;
    MTLStoreAction _stencilStore;
    uint32_t _clearStencil;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> _pendingUpdateFences;

    GarnetNativeRenderPipelineState *_pipeline;
    GarnetNativeMeshRenderPipelineState *_meshPipeline;
    GarnetNativeTileEncoderState *_tileState;
    gm_native_gfx_viewport_t _viewport;
    gm_native_gfx_scissor_t _scissor;
    gm_native_gfx_raster_state_t _raster;
    gm_native_gfx_depth_stencil_state_t _depthStencil;
    float _blendConst[4];
    bool _hasBlendConst;

    StageBindSlot _vsBuffers[gm::native::mtl::kMaxBufferBindings];
    StageBindSlot _fsBuffers[gm::native::mtl::kMaxBufferBindings];
    StageBindSlot _objBuffers[gm::native::mtl::kMaxBufferBindings];
    uint32_t _objTgMemBytes[gm::native::mtl::kMaxBufferBindings];
    GarnetNativeTexture *_vsTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeTexture *_fsTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeTexture *_objTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeSamplerState *_vsSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];
    GarnetNativeSamplerState *_fsSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];
    GarnetNativeSamplerState *_objSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];

    std::vector<RecordedDraw> _draws;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    BOOL _ended;
}

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device
                                    descriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!cmdBuf || !descriptor || ![descriptor isKindOfClass:[MTLRenderPassDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"renderCommandEncoderWithDescriptor requires MTLRenderPassDescriptor");
        }
        return nil;
    }

    MTLRenderPassDescriptor *rpd = static_cast<MTLRenderPassDescriptor *>(descriptor);
    gm::native::mtl::RenderPassTargetCheck check;
    check.color_count = gm::native::mtl::kGfx12MaxColorTargets;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
        if (!ca || !ca.texture) continue;
        if (![ca.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"colorAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(ca.texture);
        _colors[i].texture = tex;
        _colors[i].level = ca.level;
        _colors[i].slice = ca.slice;
        _colors[i].loadAction = ca.loadAction;
        _colors[i].storeAction = ca.storeAction;
        _colors[i].clearColor = ca.clearColor;
        _colors[i].enabled = true;

        gm::native::mtl::MsaaResolveValidationInput rvi;
        rvi.color_enabled = true;
        rvi.store_action = static_cast<uint64_t>(ca.storeAction);
        rvi.src_w = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.width >> ca.level));
        rvi.src_h = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.height >> ca.level));
        rvi.src_samples = static_cast<uint32_t>(tex.sampleCount);
        rvi.src_format = static_cast<uint32_t>(tex.pixelFormat);
        if (ca.resolveTexture) {
            if (![ca.resolveTexture isKindOfClass:[GarnetNativeTexture class]]) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        5, @"resolveTexture must be a GarnetNativeTexture");
                }
                return nil;
            }
            GarnetNativeTexture *rt = static_cast<GarnetNativeTexture *>(ca.resolveTexture);
            _colors[i].resolveTexture = rt;
            _colors[i].resolveLevel = ca.resolveLevel;
            _colors[i].resolveSlice = ca.resolveSlice;
            rvi.has_resolve = true;
            rvi.dst_w = static_cast<uint32_t>(std::max<NSUInteger>(1, rt.width >> ca.resolveLevel));
            rvi.dst_h = static_cast<uint32_t>(std::max<NSUInteger>(1, rt.height >> ca.resolveLevel));
            rvi.dst_samples = static_cast<uint32_t>(rt.sampleCount);
            rvi.dst_format = static_cast<uint32_t>(rt.pixelFormat);
            rvi.dst_mip_level = static_cast<uint32_t>(ca.resolveLevel);
            rvi.dst_mip_count = static_cast<uint32_t>(rt.mipmapLevelCount);
            rvi.dst_slice = static_cast<uint32_t>(ca.resolveSlice);
            rvi.dst_slices = static_cast<uint32_t>(rt.arrayLength * (rt.textureType == MTLTextureTypeCube || rt.textureType == MTLTextureTypeCubeArray ? 6 : 1));
        }
        bool needsResolve = false;
        std::string rerr;
        const auto rst = gm::native::mtl::validate_msaa_resolve_attachment(rvi, needsResolve, rerr);
        if (rst != gm::native::mtl::MtlStatus::Ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    status_code(rst), [NSString stringWithUTF8String:rerr.c_str()]);
            }
            return nil;
        }
        _colors[i].needsResolve = needsResolve;

        check.color_enabled[i] = true;
        check.color_w[i] = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.width >> ca.level));
        check.color_h[i] = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.height >> ca.level));
        check.color_samples[i] = static_cast<uint32_t>(tex.sampleCount);
        check.color_load_action[i] = static_cast<uint64_t>(ca.loadAction);
        check.color_store_action[i] = static_cast<uint64_t>(ca.storeAction);
    }

    if (rpd.depthAttachment && rpd.depthAttachment.texture) {
        if (![rpd.depthAttachment.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"depthAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *dt = static_cast<GarnetNativeTexture *>(rpd.depthAttachment.texture);
        _depthTex = dt;
        _depthLoad = rpd.depthAttachment.loadAction;
        _depthStore = rpd.depthAttachment.storeAction;
        _clearDepth = rpd.depthAttachment.clearDepth;
        check.has_depth = true;
        check.depth_w = static_cast<uint32_t>(dt.width);
        check.depth_h = static_cast<uint32_t>(dt.height);
        check.depth_samples = static_cast<uint32_t>(dt.sampleCount);
    }
    if (rpd.stencilAttachment.texture) {
        _clearStencil = rpd.stencilAttachment.clearStencil;
        _stencilLoad = rpd.stencilAttachment.loadAction;
        _stencilStore = rpd.stencilAttachment.storeAction;
        if (![rpd.stencilAttachment.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"stencilAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *stTex = static_cast<GarnetNativeTexture *>(rpd.stencilAttachment.texture);
        if (_depthTex && _depthTex != stTex) {
            if (error) *error = gm::native::mtl::make_native_objc_error(
                5, @"separate depth and stencil targets are unsupported");
            return nil;
        }
        _stencilTex = stTex;
        if (!check.has_depth) {
            check.has_depth = true;
            check.depth_w = static_cast<uint32_t>(stTex.width);
            check.depth_h = static_cast<uint32_t>(stTex.height);
            check.depth_samples = static_cast<uint32_t>(stTex.sampleCount);
        }
    }

    std::string err;
    const auto st = gm::native::mtl::validate_render_pass_targets(
        check, _targetW, _targetH, _targetSamples, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(st), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            rpd, device, startSamples, endSamples, error)) {
        return nil;
    }

    _cmdBuf = cmdBuf;
    _core = [cmdBuf gmCore];
    _device = device;
    _viewport = {0.0f, 0.0f, static_cast<float>(_targetW), static_cast<float>(_targetH), 0.0f, 1.0f, true};
    _scissor = {0u, 0u, _targetW, _targetH};
    _raster = gm_native_gfx_default_metal_raster_state();
    _depthStencil = default_depth_stencil_state();
    _hasBlendConst = false;
    _endSampleTimestamps = std::move(endSamples);
    _ended = NO;
    for (const auto &s : startSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }
    return self;
}

- (void)setRenderPipelineState:(id)pipelineState {
    if (_ended) return;
    if ([pipelineState isKindOfClass:[GarnetNativeTileRenderPipelineState class]]) {
        _pipeline = nil;
        _meshPipeline = nil;
        if (!_tileState) {
            _tileState = [[GarnetNativeTileEncoderState alloc] initWithCommandBuffer:_cmdBuf device:_device];
        }
        [_tileState setTilePipelineState:static_cast<GarnetNativeTileRenderPipelineState *>(pipelineState)];
        return;
    }
    if ([pipelineState isKindOfClass:[GarnetNativeMeshRenderPipelineState class]]) {
        _pipeline = nil;
        if (_tileState) [_tileState setTilePipelineState:nil];
        _meshPipeline = static_cast<GarnetNativeMeshRenderPipelineState *>(pipelineState);
        return;
    }
    if (!pipelineState || ![pipelineState isKindOfClass:[GarnetNativeRenderPipelineState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setRenderPipelineState requires GarnetNativeRenderPipelineState, GarnetNativeMeshRenderPipelineState, or GarnetNativeTileRenderPipelineState")];
        return;
    }
    _meshPipeline = nil;
    if (_tileState) [_tileState setTilePipelineState:nil];
    _pipeline = static_cast<GarnetNativeRenderPipelineState *>(pipelineState);
}

- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(const MTLVertexAmplificationViewMapping * _Nullable)viewMappings {
    if (_ended) return;
    static_assert(sizeof(MTLVertexAmplificationViewMapping) == sizeof(rdna4amp_mapping),
                  "MTLVertexAmplificationViewMapping layout must match rdna4amp_mapping");
    rdna4amp_mapping mapped = {};
    const rdna4amp_mapping *mp = nullptr;
    if (viewMappings && count == 1u) {
        mapped.viewport_offset = viewMappings[0].viewportArrayIndexOffset;
        mapped.layer_offset = viewMappings[0].renderTargetArrayIndexOffset;
        mp = &mapped;
    }
    const char *why = nullptr;
    if (!gm::native::native_vertex_amp_validate_draw(static_cast<uint64_t>(count), mp, &why)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:
                             why ? why : "unsupported vertex amplification count or mapping"])];
        return;
    }
}

- (void)setViewport:(MTLViewport)viewport {
    if (_ended) return;
    gm::native::mtl::ViewportInput in{
        viewport.originX, viewport.originY, viewport.width, viewport.height,
        viewport.znear, viewport.zfar
    };
    gm_native_gfx_viewport_t vp;
    std::string err;
    const auto st = gm::native::mtl::validate_viewport(in, true, vp, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _viewport = vp;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (_ended || !viewports || count == 0) return;
    [self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)rect {
    if (_ended) return;
    gm_native_gfx_scissor_t sc;
    std::string err;
    const auto st = gm::native::mtl::validate_scissor_rect(
        rect.x, rect.y, rect.width, rect.height, _targetW, _targetH, sc, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _scissor = sc;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (_ended || !rects || count == 0) return;
    [self setScissorRect:rects[0]];
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (_ended) return;
    _raster.cull_mode = static_cast<gm_native_cull_mode_t>(cullMode);
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding {
    if (_ended) return;
    _raster.front_face = static_cast<gm_native_winding_t>(frontFacingWinding);
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode {
    if (_ended) return;
    _raster.fill_mode = static_cast<gm_native_fill_mode_t>(fillMode);
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    if (_ended) return;
    _raster.depth_clip_mode = static_cast<gm_native_depth_clip_mode_t>(depthClipMode);
}

- (void)setDepthStencilState:(nullable id)depthStencilState {
    if (_ended) return;
    if (!depthStencilState) {
        _depthStencil = default_depth_stencil_state();
        return;
    }
    if (![depthStencilState isKindOfClass:[GarnetNativeDepthStencilState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setDepthStencilState requires GarnetNativeDepthStencilState")];
        return;
    }
    _depthStencil = [static_cast<GarnetNativeDepthStencilState *>(depthStencilState) gmState];
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    if (_ended) return;
    _depthStencil.front_stencil.ref_value = static_cast<uint8_t>(frontReferenceValue & 0xFFu);
    _depthStencil.back_stencil.ref_value = static_cast<uint8_t>(backReferenceValue & 0xFFu);
}

- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha {
    if (_ended) return;
    _blendConst[0] = red;
    _blendConst[1] = green;
    _blendConst[2] = blue;
    _blendConst[3] = alpha;
    _hasBlendConst = true;
}

- (BOOL)gmValidStageBufferIndex:(NSUInteger)index {
    if (index < gm::native::mtl::kMaxBufferBindings) return YES;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, @"render buffer binding index out of range")];
    return NO;
}

- (void)gmSetStageBuffer:(StageBindSlot *)table
                  buffer:(nullable id)buffer
                  offset:(NSUInteger)offset
                   index:(NSUInteger)index {
    if (_ended) return;
    if (buffer && ![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBuffer requires GarnetNativeBuffer or nil")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    uint64_t effVA = 0ull;
    std::string err;
    if (![self gmValidStageBufferIndex:index]) return;
    const auto st = gm::native::mtl::validate_buffer_binding(
        static_cast<uint32_t>(index), gbuf == nil,
        gbuf ? [gbuf gmBaseGpuVA] : 0ull,
        gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull,
        static_cast<uint64_t>(offset), effVA, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    table[index].buffer = gbuf;
    table[index].baseVA = gbuf ? [gbuf gmBaseGpuVA] : 0ull;
    table[index].effectiveVA = effVA;
    table[index].length = gbuf ? (static_cast<uint64_t>(gbuf.length) - offset) : 0ull;
    table[index].isTransient = false;
}

- (void)gmSetStageBytes:(StageBindSlot *)table
                  bytes:(const void *)bytes
                 length:(NSUInteger)length
                  index:(NSUInteger)index {
    if (_ended) return;
    std::string err;
    if (![self gmValidStageBufferIndex:index]) return;
    const auto st = gm::native::mtl::validate_set_bytes(
        static_cast<uint32_t>(index), bytes != nullptr, static_cast<uint64_t>(length), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    uint64_t va = 0ull;
    NSError *allocErr = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes length:length outGpuVA:va error:&allocErr]) {
        [_cmdBuf gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
            4, @"render setBytes transient alloc failed")];
        return;
    }
    table[index].buffer = nil;
    table[index].baseVA = va;
    table[index].effectiveVA = va;
    table[index].length = length;
    table[index].isTransient = true;
}

- (void)setVertexBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_vsBuffers buffer:buffer offset:offset index:index];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended && [self gmValidStageBufferIndex:index] && _vsBuffers[index].buffer) {
        [self setVertexBuffer:_vsBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_vsBuffers bytes:bytes length:length index:index];
}
- (void)setVertexTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexTexture index exceeds 127")];
        return;
    }
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexTexture requires GarnetNativeTexture or nil")];
        return;
    }
    _vsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setVertexSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexSamplerState index exceeds 15")];
        return;
    }
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVertexSamplerState requires GarnetNativeSamplerState or nil")];
        return;
    }
    _vsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)setFragmentBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_fsBuffers buffer:buffer offset:offset index:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended && [self gmValidStageBufferIndex:index] && _fsBuffers[index].buffer) {
        [self setFragmentBuffer:_fsBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_fsBuffers bytes:bytes length:length index:index];
}
- (void)setFragmentTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentTexture index exceeds 127")];
        return;
    }
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentTexture requires GarnetNativeTexture or nil")];
        return;
    }
    _fsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setFragmentSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentSamplerState index exceeds 15")];
        return;
    }
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setFragmentSamplerState requires GarnetNativeSamplerState or nil")];
        return;
    }
    _fsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)gmSetStageVft:(StageBindSlot *)table
                table:(nullable id)vftObj
                index:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    if (vftObj != nil &&
        (![vftObj isKindOfClass:[GarnetNativeVisibleFunctionTable class]] ||
         [(GarnetNativeVisibleFunctionTable *)vftObj device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table or device")];
        return;
    }
    auto *vft = static_cast<GarnetNativeVisibleFunctionTable *>(vftObj);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            vft ? [vft gmBaseGpuVA] : 0ull,
            vft ? [vft gmByteSize] : 0ull,
            static_cast<uint32_t>(index),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table VA, size, or slot")];
        return;
    }
    auto &slot = table[index];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.length = outLen;
    slot.isTransient = false;
    if (vft) {
        [_cmdBuf gmRetainInFlight:vft];
    }
}
- (void)setVertexVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageVft:_vsBuffers table:table index:bufferIndex];
}
- (void)setVertexVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                       withBufferRange:(NSRange)range {
    if (_ended || !tables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexVisibleFunctionTable:tables[i] atBufferIndex:(range.location + i)];
    }
}
- (void)setFragmentVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageVft:_fsBuffers table:table index:bufferIndex];
}
- (void)setFragmentVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                         withBufferRange:(NSRange)range {
    if (_ended || !tables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentVisibleFunctionTable:tables[i] atBufferIndex:(range.location + i)];
    }
}

- (void)gmSetStageAccel:(StageBindSlot *)table
                  accel:(nullable id)accelerationStructure
                  index:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    if (accelerationStructure != nil &&
        (![accelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
         [(GarnetNativeAccelerationStructure *)accelerationStructure device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure or device")];
        return;
    }
    auto *as = static_cast<GarnetNativeAccelerationStructure *>(accelerationStructure);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::rt::native_rt_bind_accel_slot(
            as ? [as gmBaseGpuVA] : 0ull,
            as ? static_cast<uint64_t>(as.size) : 0ull,
            static_cast<uint32_t>(index),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure address, size, or slot")];
        return;
    }
    auto &slot = table[index];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.length = outLen;
    slot.isTransient = false;
    if (as) {
        [_cmdBuf gmRetainInFlight:as];
    }
}
- (void)setVertexAccelerationStructure:(nullable id)accelerationStructure
                         atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageAccel:_vsBuffers accel:accelerationStructure index:bufferIndex];
}
- (void)setFragmentAccelerationStructure:(nullable id)accelerationStructure
                           atBufferIndex:(NSUInteger)bufferIndex {
    [self gmSetStageAccel:_fsBuffers accel:accelerationStructure index:bufferIndex];
}

- (void)useResource:(nullable id)resource usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (usage == 0u || (usage & ~(MTLResourceUsageRead | MTLResourceUsageWrite)) != 0u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid useResource usage")];
        return;
    }
    if (!resource) return;
    bool ok = false;
    if ([resource isKindOfClass:[GarnetNativeBuffer class]]) {
        ok = [(GarnetNativeBuffer *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeTexture class]]) {
        ok = [(GarnetNativeTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeSparseTexture class]]) {
        ok = [(GarnetNativeSparseTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        ok = [(GarnetNativeAccelerationStructure *)resource device] == _device;
    }
    if (!ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResource requires a compatible device resource")];
        return;
    }
    [_cmdBuf gmRetainInFlight:resource];
}
- (void)useResources:(const id _Nullable __unsafe_unretained * _Nullable)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (count > 0u && !resources) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResources NULL array")];
        return;
    }
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useResource:resources[i] usage:usage];
    }
}

/* Object stage bindings for paired ACE+GFX task/mesh gang pipelines. */
- (void)setObjectBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_objBuffers buffer:buffer offset:offset index:index];
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended && [self gmValidStageBufferIndex:index] && _objBuffers[index].buffer) {
        [self setObjectBuffer:_objBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setObjectBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
                 offsets:(const NSUInteger * _Nullable)offsets
               withRange:(NSRange)range {
    if (_ended || !buffers || !offsets) return;
    if (range.location > gm::native::mtl::kMaxBufferBindings ||
        range.length > gm::native::mtl::kMaxBufferBindings - range.location) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectBuffers range out of bounds")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setObjectBuffer:buffers[i] offset:offsets[i] atIndex:(range.location + i)];
    }
}
- (void)setObjectBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_objBuffers bytes:bytes length:length index:index];
}
- (void)setObjectTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectTexture index exceeds 127")];
        return;
    }
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectTexture requires GarnetNativeTexture or nil")];
        return;
    }
    _objTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setObjectTextures:(const id _Nullable __unsafe_unretained * _Nullable)textures
                withRange:(NSRange)range {
    if (_ended || !textures) return;
    if (range.location > gm::native::mtl::kGfx12MaxTexBindings ||
        range.length > gm::native::mtl::kGfx12MaxTexBindings - range.location) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectTextures range out of bounds")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setObjectTexture:textures[i] atIndex:(range.location + i)];
    }
}
- (void)setObjectSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectSamplerState index exceeds 15")];
        return;
    }
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectSamplerState requires GarnetNativeSamplerState or nil")];
        return;
    }
    _objSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}
- (void)setObjectSamplerStates:(const id _Nullable __unsafe_unretained * _Nullable)samplers
                     withRange:(NSRange)range {
    if (_ended || !samplers) return;
    if (range.location > gm::native::mtl::kGfx12MaxSamplerBindings ||
        range.length > gm::native::mtl::kGfx12MaxSamplerBindings - range.location) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setObjectSamplerStates range out of bounds")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setObjectSamplerState:samplers[i] atIndex:(range.location + i)];
    }
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) return;
    if (![self gmValidStageBufferIndex:index]) return;
    /* shortcut: validates 32 KiB Metal limit; object shaders currently use compile-time fixed LDS. */
    uint32_t otherSum = 0u;
    for (NSUInteger i = 0; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        if (i != index) otherSum += _objTgMemBytes[i];
    }
    std::string err;
    if (length > UINT32_MAX ||
        !gm::native::mesh::validate_object_tg_mem_length(
            otherSum, static_cast<uint32_t>(length), err)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, err.empty() ? @"object threadgroup memory exceeds 32 KiB"
                           : [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _objTgMemBytes[index] = static_cast<uint32_t>(length);
}
- (void)setObjectVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_object_footnote10_binding(true, false, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setObjectIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_object_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setObjectAccelerationStructure:(nullable id)as atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !as) return;
    std::string err;
    (void)gm::native::mesh::validate_object_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}

/* Mesh stage bindings share the GFX GS stage table slot (SPI_SHADER_USER_DATA_GS_0). */
- (void)setMeshBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setVertexBufferOffset:offset atIndex:index];
}
- (void)setMeshBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
               offsets:(const NSUInteger * _Nullable)offsets
             withRange:(NSRange)range {
    if (_ended || !buffers || !offsets) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setMeshBuffer:buffers[i] offset:offsets[i] atIndex:(range.location + i)];
    }
}
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self setVertexBytes:bytes length:length atIndex:index];
}
- (void)setMeshTexture:(nullable id)texture atIndex:(NSUInteger)index {
    [self setVertexTexture:texture atIndex:index];
}
- (void)setMeshTextures:(const id _Nullable __unsafe_unretained * _Nullable)textures
              withRange:(NSRange)range {
    if (_ended || !textures) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setMeshTexture:textures[i] atIndex:(range.location + i)];
    }
}
- (void)setMeshSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    [self setVertexSamplerState:sampler atIndex:index];
}
- (void)setMeshSamplerStates:(const id _Nullable __unsafe_unretained * _Nullable)samplers
                   withRange:(NSRange)range {
    if (_ended || !samplers) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setMeshSamplerState:samplers[i] atIndex:(range.location + i)];
    }
}
- (void)setMeshVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_mesh_footnote10_binding(true, false, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setMeshIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !table) return;
    std::string err;
    (void)gm::native::mesh::validate_mesh_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}
- (void)setMeshAccelerationStructure:(nullable id)as atBufferIndex:(NSUInteger)bufferIndex {
    (void)bufferIndex;
    if (_ended || !as) return;
    std::string err;
    (void)gm::native::mesh::validate_mesh_footnote10_binding(false, true, err);
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, [NSString stringWithUTF8String:err.c_str()])];
}

- (void)drawMeshThreads:(MTLSize)threadsPerGrid
threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended) return;
    if (!_meshPipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreads requires a GarnetNativeMeshRenderPipelineState")];
        return;
    }
    const BOOL hasObj = [_meshPipeline gmHasObjectStage];
    const MTLSize tg = hasObj ? threadsPerObjectThreadgroup : threadsPerMeshThreadgroup;
    uint32_t groups[3] = {};
    if (threadsPerGrid.width > UINT32_MAX || threadsPerGrid.height > UINT32_MAX ||
        threadsPerGrid.depth > UINT32_MAX || tg.width > UINT32_MAX ||
        tg.height > UINT32_MAX || tg.depth > UINT32_MAX ||
        !gm::native::mesh::compute_mesh_threads_grid(
            static_cast<uint32_t>(threadsPerGrid.width),
            static_cast<uint32_t>(threadsPerGrid.height),
            static_cast<uint32_t>(threadsPerGrid.depth),
            static_cast<uint32_t>(tg.width),
            static_cast<uint32_t>(tg.height),
            static_cast<uint32_t>(tg.depth),
            groups)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreads grid or threadgroup dimensions out of bounds")];
        return;
    }
    [self drawMeshThreadgroups:MTLSizeMake(groups[0], groups[1], groups[2])
   threadsPerObjectThreadgroup:threadsPerObjectThreadgroup
     threadsPerMeshThreadgroup:threadsPerMeshThreadgroup];
}

- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid
 threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended) return;
    if (!_meshPipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreadgroups requires a GarnetNativeMeshRenderPipelineState")];
        return;
    }
    if (threadgroupsPerGrid.width == 0 || threadgroupsPerGrid.height == 0 || threadgroupsPerGrid.depth == 0) {
        return;
    }
    auto core = [_cmdBuf gmCore];
    if (!core || !core->gfxRunner) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            2, @"GFX runner unavailable for mesh draw")];
        return;
    }
    const BOOL hasObj = [_meshPipeline gmHasObjectStage];
    gm::native::MeshDispatchPlanRequest req{};
    req.has_object_stage = (hasObj == YES);
    if (hasObj) {
        req.object_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.width, 1));
        req.object_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.height, 1));
        req.object_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.depth, 1));
        req.payload_bytes = [_meshPipeline gmPayloadMemoryLength];
    }
    req.mesh_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.width, 1));
    req.mesh_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.height, 1));
    req.mesh_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.depth, 1));
    req.grid_dims[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
    req.grid_dims[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
    req.grid_dims[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    req.max_output_vertices = [_meshPipeline gmMaxOutputVertices];
    req.max_output_primitives = [_meshPipeline gmMaxOutputPrimitives];
    req.mesh_lds_bytes = [_meshPipeline gmMeshLdsBytes];
    req.topology = [_meshPipeline gmOutputTopology];
    req.mesh_wave32 = true;
    req.mesh_requires_scratch_ring = ([_meshPipeline gmNeedsScratchRing] == YES);

    gm::native::MeshDispatchPlan plan{};
    std::string perr;
    if (gm::native::plan_mesh_dispatch(&core->gfxRunner->gpu_profile(), req, plan, &perr) !=
        gm::native::MeshTessStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:perr.c_str()])];
        return;
    }
    RecordedDraw d;
    [self gmSnapshotDraw:d];
    d.call.kind = gm::native::NativeGfxDrawKind::MeshDirect;
    d.call.has_mesh_plan = true;
    d.call.mesh_plan = plan;
    if (hasObj) {
        d.call.has_task_shader = true;
        d.call.task_shader = [_meshPipeline gmTaskShaderState];
        d.call.task_grid_dims[0] = req.grid_dims[0];
        d.call.task_grid_dims[1] = req.grid_dims[1];
        d.call.task_grid_dims[2] = req.grid_dims[2];
    }
    if ([_meshPipeline gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.mesh_pass1_pipeline = [_meshPipeline gmPass1GfxPipelineState];
    }
    _draws.push_back(std::move(d));
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                   threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
                     threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    if (_ended) return;
    if (!_meshPipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawMeshThreadgroupsWithIndirectBuffer requires a GarnetNativeMeshRenderPipelineState")];
        return;
    }
    if (!indirectBuffer || ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        [(GarnetNativeBuffer *)indirectBuffer device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid indirect buffer for mesh draw")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(indirectBuffer);
    std::string verr;
    if (!gm::native::mesh::validate_mesh_indirect_draw_args(
            static_cast<uint64_t>(gbuf.length),
            static_cast<uint64_t>(indirectBufferOffset),
            verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    auto core = [_cmdBuf gmCore];
    if (!core || !core->gfxRunner) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            2, @"GFX runner unavailable for indirect mesh draw")];
        return;
    }
    const BOOL hasObj = [_meshPipeline gmHasObjectStage];
    gm::native::MeshDispatchPlanRequest req{};
    req.has_object_stage = (hasObj == YES);
    if (hasObj) {
        req.object_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.width, 1));
        req.object_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.height, 1));
        req.object_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerObjectThreadgroup.depth, 1));
        req.payload_bytes = [_meshPipeline gmPayloadMemoryLength];
    }
    req.mesh_threads[0] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.width, 1));
    req.mesh_threads[1] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.height, 1));
    req.mesh_threads[2] = static_cast<uint32_t>(std::max<NSUInteger>(threadsPerMeshThreadgroup.depth, 1));
    req.grid_dims[0] = 1u; req.grid_dims[1] = 1u; req.grid_dims[2] = 1u;
    req.max_output_vertices = [_meshPipeline gmMaxOutputVertices];
    req.max_output_primitives = [_meshPipeline gmMaxOutputPrimitives];
    req.mesh_lds_bytes = [_meshPipeline gmMeshLdsBytes];
    req.topology = [_meshPipeline gmOutputTopology];
    req.mesh_wave32 = true;
    req.mesh_requires_scratch_ring = ([_meshPipeline gmNeedsScratchRing] == YES);

    gm::native::MeshDispatchPlan plan{};
    if (gm::native::plan_mesh_dispatch(&core->gfxRunner->gpu_profile(), req, plan, &verr) !=
        gm::native::MeshTessStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    uint64_t indVA = 0ull;
    uint32_t indDataOff = 0u;
    if (!gm::native::mesh::resolve_mesh_indirect_address(
            [gbuf gmBaseGpuVA], static_cast<uint64_t>(indirectBufferOffset), indVA, indDataOff)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"indirect mesh buffer address/offset overflow or misalignment")];
        return;
    }
    RecordedDraw d;
    [self gmSnapshotDraw:d];
    d.call.kind = gm::native::NativeGfxDrawKind::MeshIndirect;
    d.call.has_mesh_plan = true;
    d.call.mesh_plan = plan;
    d.call.mesh_indirect_desc = {};
    d.call.mesh_indirect_desc.indirect_buffer_va = indVA;
    d.call.mesh_indirect_desc.data_offset = indDataOff;
    d.call.mesh_indirect_desc.draw_count = 1u;
    d.call.mesh_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
    /* Keep XYZ_DIM disabled so indirect dispatch never overwrites ac.num_work_groups (ud[4:5])
     * or ac.draw_id (ud[6]) in the GFX12 NGG mesh user-SGPR layout. */
    d.call.mesh_indirect_desc.xyz_dim_user_sgpr = 0u;
    d.call.mesh_indirect_desc.disable_xyz_dim = true;
    if (hasObj) {
        d.call.has_task_shader = true;
        d.call.task_shader = [_meshPipeline gmTaskShaderState];
        d.call.task_indirect_desc = {};
        d.call.task_indirect_desc.indirect_data_va = indVA;
        d.call.task_indirect_desc.draw_count = 1u;
        d.call.task_indirect_desc.stride_bytes = gm::native::mesh::kMeshIndirectArgsMinBytes;
        d.call.task_indirect_desc.ring_entry_user_sgpr = gm::native::mesh::kTaskUserSgprRingEntry;
        d.call.task_indirect_desc.draw_id_user_sgpr = gm::native::mesh::kTaskUserSgprDrawId;
        d.call.task_indirect_desc.draw_id_enable = true;
        d.call.task_indirect_desc.xyz_dim_enable = false;
    }
    d.retainedBuffers.push_back(gbuf);
    if ([_meshPipeline gmHasPass1Pipeline]) {
        d.call.has_mesh_pass1_pipeline = true;
        d.call.mesh_pass1_pipeline = [_meshPipeline gmPass1GfxPipelineState];
    }
    _draws.push_back(std::move(d));
}

- (void)gmSnapshotDraw:(RecordedDraw &)d {
    d.pipeline = _pipeline;
    d.meshPipeline = _meshPipeline;
    d.viewport = _viewport;
    d.hasViewport = true;
    d.scissor = _scissor;
    d.hasScissor = true;
    d.raster = _raster;
    if (_pipeline) {
        const auto &ps = [_pipeline gmGfxPipelineState];
        d.raster.linked_vs_out_cntl = ps.pa_cl_vs_out_cntl;
        d.raster.point_sprite_enable = ps.fs_uses_point_coord;
        d.raster.vs_writes_point_size = ps.vs_writes_point_size;
    } else if (_meshPipeline) {
        const auto &ps = [_meshPipeline gmGfxPipelineState];
        d.raster.linked_vs_out_cntl = ps.pa_cl_vs_out_cntl;
        d.raster.point_sprite_enable = false;
        d.raster.vs_writes_point_size = false;
    }
    d.hasRaster = true;
    d.depthStencil = _depthStencil;
    if (_meshPipeline) {
        d.depthStencil.ps_uses_discard = [_meshPipeline gmFsUsesDiscard] ? true : false;
        d.depthStencil.ps_exports_depth = [_meshPipeline gmFsWritesDepth] ? true : false;
        d.depthStencil.ps_exports_stencil = [_meshPipeline gmFsWritesStencil] ? true : false;
        d.depthStencil.alpha_to_coverage = [_meshPipeline gmAlphaToCoverage] ? true : false;
        d.depthStencil.alpha_to_one = [_meshPipeline gmAlphaToOne] ? true : false;
    } else {
        d.depthStencil.ps_uses_discard = [_pipeline gmFsUsesDiscard] ? true : false;
        d.depthStencil.ps_exports_depth = [_pipeline gmFsWritesDepth] ? true : false;
        d.depthStencil.ps_exports_stencil = [_pipeline gmFsWritesStencil] ? true : false;
        d.depthStencil.alpha_to_coverage = [_pipeline gmAlphaToCoverage] ? true : false;
        d.depthStencil.alpha_to_one = [_pipeline gmAlphaToOne] ? true : false;
    }
    d.hasDepthStencil = true;
    if (_hasBlendConst) {
        std::memcpy(d.blendConstants, _blendConst, sizeof(_blendConst));
        d.hasBlendConstants = true;
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        d.vsBufVAs[i] = _vsBuffers[i].effectiveVA;
        d.vsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_vsBuffers[i].length, UINT32_MAX));
        if (_vsBuffers[i].buffer) d.retainedBuffers.push_back(_vsBuffers[i].buffer);
        d.fsBufVAs[i] = _fsBuffers[i].effectiveVA;
        d.fsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_fsBuffers[i].length, UINT32_MAX));
        if (_fsBuffers[i].buffer) d.retainedBuffers.push_back(_fsBuffers[i].buffer);
        if (_meshPipeline && [_meshPipeline gmHasObjectStage]) {
            d.objBufVAs[i] = _objBuffers[i].effectiveVA;
            d.objBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_objBuffers[i].length, UINT32_MAX));
            if (_objBuffers[i].buffer) d.retainedBuffers.push_back(_objBuffers[i].buffer);
        }
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
        if (_vsTextures[i]) d.vsTextures.emplace_back(i, _vsTextures[i]);
        if (_fsTextures[i]) d.fsTextures.emplace_back(i, _fsTextures[i]);
        if (_meshPipeline && [_meshPipeline gmHasObjectStage] && _objTextures[i]) {
            d.objTextures.emplace_back(i, _objTextures[i]);
        }
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
        if (_vsSamplers[i]) d.vsSamplers.emplace_back(i, _vsSamplers[i]);
        if (_fsSamplers[i]) d.fsSamplers.emplace_back(i, _fsSamplers[i]);
        if (_meshPipeline && [_meshPipeline gmHasObjectStage] && _objSamplers[i]) {
            d.objSamplers.emplace_back(i, _objSamplers[i]);
        }
    }
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:1
            baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:instanceCount
            baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawPrimitives called without render pipeline state")];
        return;
    }
    uint32_t primGfx12 = 0u;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_auto(
        static_cast<uint64_t>(primitiveType), vertexStart, vertexCount,
        instanceCount, baseInstance, primGfx12, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (vertexCount == 0 || instanceCount == 0) return;

    RecordedDraw d;
    d.call.kind = gm::native::NativeGfxDrawKind::Auto;
    d.call.prim_type = primGfx12;
    d.call.vertex_count = static_cast<uint32_t>(vertexCount);
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(vertexStart);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    [self gmSnapshotDraw:d];
    _draws.push_back(std::move(d));
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:1
                     baseVertex:0
                   baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount
                     baseVertex:0
                   baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawIndexedPrimitives called without render pipeline state")];
        return;
    }
    if (!indexBuffer || ![indexBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPrimitives requires valid GarnetNativeBuffer indexBuffer")];
        return;
    }
    GarnetNativeBuffer *ib = static_cast<GarnetNativeBuffer *>(indexBuffer);
    uint32_t primGfx12 = 0u, idxGfx12 = 0u, maxIdx = 0u;
    uint64_t effIdxVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_indexed(
        static_cast<uint64_t>(primitiveType), indexCount, static_cast<uint64_t>(indexType),
        [ib gmBaseGpuVA], static_cast<uint64_t>(ib.length), indexBufferOffset, instanceCount,
        primGfx12, idxGfx12, effIdxVA, maxIdx, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (indexCount == 0 || instanceCount == 0) return;

    RecordedDraw d;
    d.call.kind = gm::native::NativeGfxDrawKind::Indexed;
    d.call.prim_type = primGfx12;
    d.call.index_count = static_cast<uint32_t>(indexCount);
    d.call.index_type = idxGfx12;
    d.call.index_va = effIdxVA;
    d.call.max_index_count = maxIdx;
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(baseVertex);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    d.retainedBuffers.push_back(ib);
    [self gmSnapshotDraw:d];
    _draws.push_back(std::move(d));
}

- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"updateFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmReserveNextGeneration];
    _pendingUpdateFences.emplace_back(gf, gen);
}

- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"waitForFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmPendingGeneration];
    if (gen > 0ull) {
        [_cmdBuf gmAppendWaitFence:gf generation:gen];
    }
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer withRange:(NSRange)range {
    (void)range;
    if (_ended) return;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, @"render encoder cannot execute a compute indirect command buffer (or render ICB unsupported)")];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer
                 indirectBuffer:(id)indirectBuffer
             indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    (void)indirectCommandBuffer;
    (void)indirectBuffer;
    (void)indirectBufferOffset;
    if (_ended) return;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        5, @"render encoder cannot execute a compute indirect command buffer (or render ICB unsupported)")];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;

    auto core = _core;
    auto colors = _colors;
    auto depthTex = _depthTex;
    auto depthLoad = _depthLoad;
    const double clearDepth = _clearDepth;
    auto stencilTex = _stencilTex;
    auto stencilLoad = _stencilLoad;
    const uint32_t clearStencil = _clearStencil;
    const uint32_t targetW = _targetW;
    const uint32_t targetH = _targetH;
    const uint32_t targetSamples = _targetSamples;
    auto draws = std::move(_draws);
    auto updateFences = std::move(_pendingUpdateFences);
    auto endSamples = std::move(_endSampleTimestamps);

    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        /* 1. Determine GPU clears needed (tiled/MSAA color targets, depth, stencil)
         *    and run fast CPU clears for 1x linear color targets. */
        uint8_t gpuClearColorMask = 0u;
        std::array<GmColorAttachmentFormat, kGmGfx12MaxColorTargets> clearColorFmts = {};
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            const auto &ct = colors[i];
            if (!ct.enabled || !ct.texture) continue;
            clearColorFmts[i] = static_cast<GmColorAttachmentFormat>(
                gm::native::mtl::mtl_format_to_color_attachment_fmt(
                    static_cast<uint32_t>(ct.texture.pixelFormat)));
            if (ct.loadAction == MTLLoadActionClear) {
                void *cpu = [ct.texture gmCpuPointer];
                if (cpu && [ct.texture gmIsLinear] && targetSamples == 1u) {
                    const auto &ll = [ct.texture gmLinearLayout];
                    if (ct.level >= ll.mips.size()) {
                        return gm::native::mtl::make_native_objc_error(5, @"color attachment mip level out of bounds");
                    }
                    uint8_t px[16] = {};
                    uint32_t bpe = 0u;
                    if (!gm::native::mtl::encode_clear_color_pixel(
                            static_cast<uint32_t>(ct.texture.pixelFormat),
                            ct.clearColor.red, ct.clearColor.green,
                            ct.clearColor.blue, ct.clearColor.alpha, px, bpe)) {
                        return gm::native::mtl::make_native_objc_error(
                            1, [NSString stringWithFormat:
                                    @"UNSUPPORTED: clear color pixel format encoding (MTLPixelFormat=%lu)",
                                    static_cast<unsigned long>(ct.texture.pixelFormat)]);
                    }
                    gm::native::mtl::clear_linear_surface_cpu(
                        cpu, ll.mips[ct.level], static_cast<uint32_t>(ct.slice),
                        ll.slice_stride_bytes, px, bpe);
                } else {
                    gpuClearColorMask |= static_cast<uint8_t>(1u << i);
                }
            }
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);

        GarnetNativeTexture *effDepthTex = depthTex ? depthTex : stencilTex;
        const bool needGpuDepthClear = (depthTex != nil && depthLoad == MTLLoadActionClear);
        const bool needGpuStencilClear =
            (stencilTex != nil && stencilLoad == MTLLoadActionClear &&
             (effDepthTex.pixelFormat == MTLPixelFormatStencil8 ||
              effDepthTex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
              effDepthTex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8));
        bool anyResolve = false;
        for (const auto &ct : colors) {
            if (ct.enabled && ct.needsResolve && ct.texture && ct.resolveTexture) {
                anyResolve = true;
                break;
            }
        }

        if (draws.empty() && gpuClearColorMask == 0u && !needGpuDepthClear &&
            !needGpuStencilClear && !anyResolve) {
            for (const auto &ct : colors) {
                if (ct.enabled && ct.texture && [ct.texture gmHasIoSurface]) {
                    [ct.texture gmSyncToIoSurfaceWithError:nil];
                }
            }
            return nil;
        }

        /* Grab GFX12 family & chip_rev under runnerMutex before taking gfxMutex,
         * and initialize GFX12 HiZ surface (0xFFFF0000u) via SDMA7 when dirty. */
        enum radeon_family gfxFamily = CHIP_GFX1200;
        bool isChipRev0 = false;
        const bool envHizEnabled = gm_native_hiz_enabled();
        bool hizInitAllowed = false;
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (core->runner && core->runner->radeon_info()) {
                const auto *ri = core->runner->radeon_info();
                gfxFamily = ri->family;
                isChipRev0 = (ri->gfx_level == GFX12 && ri->chip_rev == 0u);
            }
            hizInitAllowed = envHizEnabled && !isChipRev0 && effDepthTex != nil &&
                             [effDepthTex gmHasHiZ] &&
                             effDepthTex.pixelFormat != MTLPixelFormatStencil8;
            if (hizInitAllowed && [effDepthTex gmHiZNeedsInit]) {
                const auto &dsl = [effDepthTex gmSurfaceLayout];
                const uint64_t hizVA = [effDepthTex gmHiZGpuVA];
                if (core->runner && dsl.hiz_size > 0u && hizVA != 0ull) {
                    const auto fres = core->runner->run_sdma_const_fills(
                        {{hizVA, dsl.hiz_size, GM_NATIVE_GFX12_HIZ_INITIAL_VALUE}});
                    if (!fres.ok) {
                        return gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"GFX12 HiZ SDMA clear failed: %s",
                                                          fres.error.c_str()]);
                    }
                    [effDepthTex gmSetHiZValid:YES];
                }
            } else if (!hizInitAllowed && effDepthTex != nil &&
                       (needGpuDepthClear || !draws.empty())) {
                [effDepthTex gmInvalidateHiZ];
            }
        }

        /* 2. Ensure NativeGfxRunner is live. */
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        std::string err;
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            return gm::native::mtl::make_native_objc_error(
                2, [NSString stringWithFormat:@"NativeGfxRunner init failed: %s", err.c_str()]);
        }

        auto buildColorTarget = [&](const RecordedColorTarget &ct, const gm_native_gfx_blend_state_t &blend) {
            gm_native_gfx_color_target_t rt = {};
            if (!ct.enabled || !ct.texture) return rt;
            const auto &sl = [ct.texture gmSurfaceLayout];
            rt.enabled = true;
            rt.gpu_va = [ct.texture gmBaseGpuVA];
            rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(ct.texture.pixelFormat));
            rt.width = targetW;
            rt.height = targetH;
            rt.depth = 1u;
            rt.mip_level = static_cast<uint32_t>(ct.level);
            rt.max_mip = static_cast<uint32_t>(ct.texture.mipmapLevelCount > 0 ? ct.texture.mipmapLevelCount - 1 : 0);
            rt.slice_start = static_cast<uint32_t>(ct.slice);
            rt.slice_max = static_cast<uint32_t>(ct.slice);
            rt.sample_count = targetSamples;
            rt.swizzle_mode = sl.valid ? sl.swizzle_mode : ([ct.texture gmIsLinear] ? 0u : 3u);
            if ([ct.texture gmIsLinear]) {
                const auto &ll = [ct.texture gmLinearLayout];
                const auto &td = [ct.texture gmValidatedDesc];
                if (ct.level < ll.mips.size() && td.bpe > 0u &&
                    ll.mips[ct.level].pitch_bytes >= static_cast<uint64_t>(rt.width) * td.bpe) {
                    rt.linear_pitch_pixels = ll.mips[ct.level].pitch_bytes / td.bpe;
                }
            }
            rt.tile_swizzle = sl.valid ? sl.tile_swizzle : 0u;
            rt.dcc_enable = (![ct.texture gmIsLinear] && sl.valid && sl.gfx12_dcc_enabled);
            rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
            rt.dcc_max_compressed_block_size = sl.dcc_max_compressed_block_size;
            rt.blend = blend;
            return rt;
        };

        auto buildDepthTarget = [&](GarnetNativeTexture *dt) {
            gm_native_gfx_depth_target_t zt = {};
            if (!dt) return zt;
            const auto dfmt = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(dt.pixelFormat));
            if (dfmt == GM_NATIVE_FMT_INVALID) return zt;
            const auto &sl = [dt gmSurfaceLayout];
            zt.format = dfmt;
            if (dfmt == GM_NATIVE_FMT_STENCIL8) {
                zt.z_gpu_va = 0ull;
                zt.stencil_gpu_va = [dt gmBaseGpuVA];
            } else {
                zt.z_gpu_va = [dt gmBaseGpuVA];
                if (dfmt == GM_NATIVE_FMT_DEPTH32F_S8) {
                    zt.stencil_gpu_va = [dt gmBaseGpuVA] + sl.stencil_offset;
                }
            }
            zt.width = targetW;
            zt.height = targetH;
            zt.sample_count = targetSamples;
            zt.z_swizzle_mode = sl.valid ? sl.swizzle_mode : 3u;
            zt.s_swizzle_mode = (sl.valid && sl.has_stencil) ? sl.stencil_swizzle_mode : zt.z_swizzle_mode;
            const bool useHiZ = hizInitAllowed && sl.valid && sl.has_hiz &&
                                [dt gmHasHiZ] && ([dt gmHiZMetadataVA] != 0ull) &&
                                (dfmt != GM_NATIVE_FMT_STENCIL8);
            zt.hiz_enabled = useHiZ;
            if (useHiZ) {
                zt.hiz_gpu_va = [dt gmHiZGpuVA];
                zt.hiz_metadata_va = [dt gmHiZMetadataVA];
                zt.hiz_width_in_tiles = sl.hiz_width_in_tiles;
                zt.hiz_height_in_tiles = sl.hiz_height_in_tiles;
                zt.hiz_swizzle_mode = sl.hiz_swizzle_mode;
            }
            /* GFX12 HiZ is a separate surface from Z; keep inline Z/S compress disabled
             * so depth-sampling textures read clean uncompressed Z values directly. */
            zt.z_compress_disable = true;
            zt.s_compress_disable = true;
            return zt;
        };

        const uint64_t zeroPageVA = core->gfxRunner->zero_page_va();

        /* 2a. GPU meta clear for Private/tiled/MSAA color and/or depth attachments. */
        if (gpuClearColorMask != 0u || needGpuDepthClear) {
            const auto *clearMeta = get_clear_meta_pipeline(
                *core, gfxFamily, gpuClearColorMask, clearColorFmts, needGpuDepthClear, err);
            if (!clearMeta || !clearMeta->valid) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"meta clear compile failed: %s", err.c_str()]);
            }

            float clearParams[36] = {}; /* 8 * float4 + float clear_depth + pad */
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if ((gpuClearColorMask & (1u << i)) == 0u) continue;
                clearParams[i * 4u + 0u] = static_cast<float>(colors[i].clearColor.red);
                clearParams[i * 4u + 1u] = static_cast<float>(colors[i].clearColor.green);
                clearParams[i * 4u + 2u] = static_cast<float>(colors[i].clearColor.blue);
                clearParams[i * 4u + 3u] = static_cast<float>(colors[i].clearColor.alpha);
            }
            clearParams[32u] = static_cast<float>(clearDepth);

            gm::native::NativeBo paramBo = {};
            if (!core->gfxRunner->alloc_buffer(256ull, gm::native::StorageMode::Shared, paramBo, err) ||
                !paramBo.cpu) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"meta clear param alloc failed: %s", err.c_str()]);
            }
            std::memcpy(paramBo.cpu, clearParams, sizeof(clearParams));

            gm::native::NativeBo clearStBo = {};
            uint64_t clearStVA = zeroPageVA;
            if (clearMeta->fs_uses_stage_table) {
                if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, clearStBo, err) ||
                    !clearStBo.cpu) {
                    core->gfxRunner->free_buffer(paramBo);
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"meta clear stage table alloc failed: %s", err.c_str()]);
                }
                uint64_t bvas[gm::native::mtl::kMaxBufferBindings] = {};
                uint32_t blens[gm::native::mtl::kMaxBufferBindings] = {};
                bvas[0] = paramBo.gpu_va;
                blens[0] = sizeof(clearParams);
                populate_stage_table(static_cast<uint8_t *>(clearStBo.cpu), zeroPageVA,
                                     bvas, blens, {}, {});
                clearStVA = clearStBo.gpu_va;
            }

            gm::native::NativeGfxRenderPassSpec cspec;
            cspec.screen_scissor = {0u, 0u, targetW, targetH};
            cspec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            cspec.initial_scissor = {0u, 0u, targetW, targetH};
            cspec.initial_raster = gm_native_gfx_default_metal_raster_state();
            cspec.initial_depth_stencil = default_depth_stencil_state();
            cspec.initial_depth_stencil.depth_test_enable = needGpuDepthClear;
            cspec.initial_depth_stencil.depth_write_enable = needGpuDepthClear;
            cspec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
            cspec.initial_depth_stencil.ps_exports_depth = needGpuDepthClear;
            cspec.initial_depth_stencil.early_z_enable = false;
            cspec.initial_pipeline = meta_to_gfx_pso(*clearMeta);
            cspec.emit_preamble = true;
            cspec.emit_host_end_barrier = true;

            cspec.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
            const gm_native_gfx_blend_state_t opaqueBlend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if ((gpuClearColorMask & (1u << i)) != 0u) {
                    cspec.color_targets[i] = buildColorTarget(colors[i], opaqueBlend);
                }
            }
            if (needGpuDepthClear && effDepthTex) {
                cspec.has_depth_target = true;
                cspec.depth_target = buildDepthTarget(effDepthTex);
                cspec.depth_target.hiz_is_meta_op = cspec.depth_target.hiz_enabled;
            }

            gm::native::NativeGfxDrawCall cdraw;
            cdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            cdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            cdraw.vertex_count = 3u;
            cdraw.instance_count = 1u;
            cdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
            cdraw.ps_user_data = {static_cast<uint32_t>(clearStVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(clearStVA >> 32), 0u, 0u};
            for (uint8_t k = 0u; k < clearMeta->fs_inline_count; ++k) {
                const uint64_t va = (clearMeta->fs_inline_slots[k] == 0u) ? paramBo.gpu_va : zeroPageVA;
                cdraw.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                cdraw.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
            }
            cspec.draws.push_back(std::move(cdraw));

            __atomic_thread_fence(__ATOMIC_RELEASE);
            const auto cres = core->gfxRunner->run_render_pass(cspec);
            core->gfxRunner->free_buffer(paramBo);
            if (clearStBo.gpu_va != 0ull) core->gfxRunner->free_buffer(clearStBo);
            if (!cres.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"GFX12 meta clear failed: %s", cres.error.c_str()]);
            }
        }

        /* 2b. GPU stencil clear via fullscreen triangle with PS_INVOKE_DIS and STENCIL_REPLACE. */
        if (needGpuStencilClear && effDepthTex) {
            GmGfxCompiledPipeline fsTri = gm_meta_compile_fullscreen_tri_vs(gfxFamily, false, {false, false, false});
            uint64_t vsClearVA = 0ull;
            if (!fsTri.ok || fsTri.vs.code.empty() ||
                !core->gfxRunner->upload_shader_isa(fsTri.vs.code.data(), fsTri.vs.code.size(), vsClearVA, err)) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"stencil clear VS compile/upload failed: %s", err.c_str()]);
            }
            gm::native::mtl::Gfx12StageRsrcInput vsRin;
            vsRin.num_vgprs = std::max<uint32_t>(fsTri.vs.config.num_vgprs, 1u);
            vsRin.num_sgprs = fsTri.vs.config.num_sgprs;
            vsRin.num_user_sgprs = fsTri.vs.num_user_sgprs;
            vsRin.float_mode = fsTri.vs.config.float_mode;
            vsRin.wave_size = fsTri.vs.wave_size ? fsTri.vs.wave_size : 64u;
            vsRin.is_pixel_shader = false;
            vsRin.has_attr_ring = false;
            gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
            gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);

            gm::native::NativeGfxRenderPassSpec sspec;
            sspec.screen_scissor = {0u, 0u, targetW, targetH};
            sspec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            sspec.initial_scissor = {0u, 0u, targetW, targetH};
            sspec.initial_raster = gm_native_gfx_default_metal_raster_state();
            sspec.initial_depth_stencil = default_depth_stencil_state();
            sspec.initial_depth_stencil.depth_test_enable = false;
            sspec.initial_depth_stencil.depth_write_enable = false;
            sspec.initial_depth_stencil.stencil_enable = true;
            sspec.initial_depth_stencil.front_stencil = {
                GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP,
                GM_NATIVE_STENCIL_REPLACE, 0xFFu, 0xFFu, static_cast<uint8_t>(clearStencil & 0xFFu)};
            sspec.initial_depth_stencil.back_stencil = sspec.initial_depth_stencil.front_stencil;
            sspec.initial_pipeline.gs_code_va = vsClearVA;
            sspec.initial_pipeline.gs_rsrc1 = vsRegs.rsrc1;
            sspec.initial_pipeline.gs_rsrc2 = vsRegs.rsrc2;
            sspec.initial_pipeline.gs_rsrc3 = vsRegs.rsrc3;
            sspec.initial_pipeline.gs_rsrc4 = vsRegs.rsrc4;
            sspec.initial_pipeline.gs_wave32 = (vsRin.wave_size == 32u);
            sspec.initial_pipeline.ps_code_va = 0ull; /* depth/stencil-only */
            sspec.initial_pipeline.spi_shader_idx_format = 1u;
            sspec.initial_pipeline.spi_shader_pos_format = 4u;
            sspec.initial_pipeline.vgt_gs_instance_cnt = (1u << 2u);
            sspec.initial_pipeline.ge_cntl = (128u & 0x1FFu) | (256u << 9u);
            sspec.initial_pipeline.ge_ngg_subgrp_cntl = 1u;
            sspec.initial_pipeline.ge_max_output_per_subgroup = 256u;
            sspec.has_depth_target = true;
            sspec.depth_target = buildDepthTarget(effDepthTex);
            sspec.emit_preamble = true;
            sspec.emit_host_end_barrier = true;

            gm::native::NativeGfxDrawCall sdraw;
            sdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            sdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            sdraw.vertex_count = 3u;
            sdraw.instance_count = 1u;
            sdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
            sspec.draws.push_back(std::move(sdraw));

            const auto sres = core->gfxRunner->run_render_pass(sspec);
            if (!sres.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"GFX12 stencil clear failed: %s", sres.error.c_str()]);
            }
        }

        /* 3. Execute main draw pass (supports color+depth and depth-only draws). */
        if (!draws.empty()) {
            gm::native::NativeGfxRenderPassSpec spec;
            spec.screen_scissor = {0u, 0u, targetW, targetH};
            spec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
            spec.initial_scissor = {0u, 0u, targetW, targetH};
            spec.initial_raster = gm_native_gfx_default_metal_raster_state();
            spec.initial_depth_stencil = default_depth_stencil_state();
            spec.emit_preamble = true;
            spec.emit_host_end_barrier = true;

            if (draws[0].meshPipeline) {
                spec.initial_pipeline = [draws[0].meshPipeline gmGfxPipelineState];
                spec.initial_baked_pso_pm4 = nullptr;
            } else {
                GarnetNativeRenderPipelineState *firstPso = draws[0].pipeline;
                spec.initial_pipeline = [firstPso gmGfxPipelineState];
                spec.initial_baked_pso_pm4 = &[firstPso gmBakedPipelinePm4];
            }

            spec.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
            bool anyEnabledColor = false;
            for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
                if (colors[i].enabled && colors[i].texture) {
                    const auto blend = draws[0].meshPipeline
                                           ? [draws[0].meshPipeline gmBlendForAttachment:i]
                                           : [draws[0].pipeline gmBlendForAttachment:i];
                    spec.color_targets[i] = buildColorTarget(colors[i], blend);
                    anyEnabledColor = true;
                }
            }
            if (effDepthTex) {
                const auto zt = buildDepthTarget(effDepthTex);
                if (zt.format != GM_NATIVE_FMT_INVALID) {
                    spec.has_depth_target = true;
                    spec.depth_target = zt;
                }
            }

            for (size_t di = 0; di < draws.size(); ++di) {
                const BOOL hasFrag = draws[di].meshPipeline
                                         ? [draws[di].meshPipeline gmHasFragmentStage]
                                         : [draws[di].pipeline gmHasFragmentStage];
                if (anyEnabledColor && !hasFrag) {
                    return gm::native::mtl::make_native_objc_error(
                        5, @"depth-only pipeline (nil fragmentFunction) cannot draw to enabled color attachments");
                }
                if (draws[di].pipeline) {
                    spec.required_scratch_bytes_per_wave = std::max(
                        spec.required_scratch_bytes_per_wave,
                        [draws[di].pipeline gmMaxScratchBytesPerWave]);
                } else if (draws[di].meshPipeline) {
                    spec.required_scratch_bytes_per_wave = std::max(
                        spec.required_scratch_bytes_per_wave,
                        [draws[di].meshPipeline gmMaxScratchBytesPerWave]);
                }
            }

            std::vector<gm::native::NativeBo> tempStageTables;
            auto cleanupTables = [&]() {
                for (auto &bo : tempStageTables) {
                    core->gfxRunner->free_buffer(bo);
                }
            };

            for (size_t di = 0; di < draws.size(); ++di) {
                const auto &rd = draws[di];

                gm::native::NativeGfxDrawCall call = rd.call;
                call.viewport = rd.viewport;
                call.has_viewport = rd.hasViewport;
                call.scissor = rd.scissor;
                call.has_scissor = rd.hasScissor;
                call.raster = rd.raster;
                call.has_raster = rd.hasRaster;
                call.depth_stencil = rd.depthStencil;
                call.has_depth_stencil = rd.hasDepthStencil;
                call.has_blend_constants = rd.hasBlendConstants;
                if (rd.hasBlendConstants) {
                    std::memcpy(call.blend_constants, rd.blendConstants, sizeof(rd.blendConstants));
                }
                if (di > 0) {
                    call.has_pipeline = true;
                    if (rd.meshPipeline) {
                        call.pipeline = [rd.meshPipeline gmGfxPipelineState];
                        call.baked_pso_pm4 = nullptr;
                    } else {
                        call.pipeline = [rd.pipeline gmGfxPipelineState];
                        call.baked_pso_pm4 = &[rd.pipeline gmBakedPipelinePm4];
                    }
                }

                /* Optional Object/Task stage user SGPRs (s[0:1] stage table, s[2:3] tier2 heap,
                 * s[4:5] task_ring_offsets = ring_offsets_bo + 16, s[6:7] num_work_groups VA,
                 * s[8] task_ring_entry HW-written, s[9] draw_id). */
                if (call.has_task_shader && rd.meshPipeline) {
                    if (!core->gfxRunner->ensure_task_rings(
                            [rd.meshPipeline gmPayloadMemoryLength], err)) {
                        cleanupTables();
                        return gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"task ring alloc failed: %s", err.c_str()]);
                    }
                    uint64_t objStVA = zeroPageVA;
                    if ([rd.meshPipeline gmObjectUsesStageTable]) {
                        gm::native::NativeBo oStBo = {};
                        if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, oStBo, err) ||
                            !oStBo.cpu) {
                            cleanupTables();
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"Object stage table alloc failed: %s", err.c_str()]);
                        }
                        populate_stage_table(static_cast<uint8_t *>(oStBo.cpu), zeroPageVA,
                                             rd.objBufVAs, rd.objBufLens, rd.objTextures, rd.objSamplers);
                        [rd.meshPipeline gmWriteObjectInlineSamplers:oStBo.cpu];
                        objStVA = oStBo.gpu_va;
                        tempStageTables.push_back(oStBo);
                    }
                    uint64_t nwgVA = zeroPageVA;
                    if (call.kind == gm::native::NativeGfxDrawKind::MeshDirect) {
                        gm::native::NativeBo nwgBo = {};
                        if (!core->gfxRunner->alloc_buffer(16ull, gm::native::StorageMode::Shared, nwgBo, err) ||
                            !nwgBo.cpu) {
                            cleanupTables();
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"Object num_work_groups alloc failed: %s", err.c_str()]);
                        }
                        const uint32_t dims[4] = {
                            call.task_grid_dims[0], call.task_grid_dims[1], call.task_grid_dims[2], 0u
                        };
                        std::memcpy(nwgBo.cpu, dims, sizeof(dims));
                        nwgVA = nwgBo.gpu_va;
                        tempStageTables.push_back(nwgBo);
                    } else if (call.kind == gm::native::NativeGfxDrawKind::MeshIndirect) {
                        nwgVA = call.task_indirect_desc.indirect_data_va;
                    }
                    const uint64_t taskRingOffVA = core->gfxRunner->task_ring_offsets_va();
                    call.task_user_data = {
                        static_cast<uint32_t>(objStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(objStVA >> 32),
                        0u, 0u,
                        static_cast<uint32_t>(taskRingOffVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(taskRingOffVA >> 32),
                        static_cast<uint32_t>(nwgVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(nwgVA >> 32),
                        0u,
                        static_cast<uint32_t>(di),
                    };
                }

                /* VS or Mesh user SGPRs (at SPI_SHADER_USER_DATA_GS_0). */
                uint64_t vsStVA = zeroPageVA;
                const BOOL usesGsSt = rd.meshPipeline
                                          ? [rd.meshPipeline gmMeshUsesStageTable]
                                          : [rd.pipeline gmVsUsesStageTable];
                if (usesGsSt) {
                    gm::native::NativeBo stBo = {};
                    if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, stBo, err) ||
                        !stBo.cpu) {
                        cleanupTables();
                        return gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"VS/Mesh stage table alloc failed: %s", err.c_str()]);
                    }
                    populate_stage_table(static_cast<uint8_t *>(stBo.cpu), zeroPageVA,
                                         rd.vsBufVAs, rd.vsBufLens, rd.vsTextures, rd.vsSamplers);
                    if (rd.meshPipeline) {
                        [rd.meshPipeline gmWriteInlineSamplers:stBo.cpu fragment:NO];
                    } else if (rd.pipeline) {
                        [rd.pipeline gmWriteInlineSamplers:stBo.cpu fragment:NO];
                    }
                    vsStVA = stBo.gpu_va;
                    tempStageTables.push_back(stBo);
                }
                call.gs_user_start = 0u;
                if (rd.meshPipeline) {
                    /* Exact GFX12 NGG mesh ABI (gm_mesa_gfx_mesh_tess.cpp:346-364):
                     * ud[0:1] stage_table_va, ud[2:3] tier2_heap_va, ud[4:5] num_work_groups,
                     * ud[6] draw_id, ud[7] task_ring_entry, ud[8] ngg_state. */
                    call.gs_user_data = {
                        static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(vsStVA >> 32),
                        0u, 0u,
                        0u, 0u,
                        static_cast<uint32_t>(di),
                        0u,
                        0u,
                    };
                } else {
                    call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull));
                    call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA >> 32));
                    call.gs_user_data.push_back(0u);
                    call.gs_user_data.push_back(0u);
                    call.gs_user_data.push_back(static_cast<uint32_t>(call.base_vertex));
                    call.gs_user_data.push_back(call.base_instance);
                    call.gs_user_data.push_back(static_cast<uint32_t>(di));
                    call.gs_user_data.push_back(0u);
                    const uint8_t vsInCnt = [rd.pipeline gmVsInlineCount];
                    for (uint8_t k = 0; k < vsInCnt; ++k) {
                        const uint8_t slot = [rd.pipeline gmVsInlineSlot:k];
                        const uint64_t va = (slot < gm::native::mtl::kMaxBufferBindings && rd.vsBufVAs[slot])
                                                ? rd.vsBufVAs[slot]
                                                : zeroPageVA;
                        call.gs_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                        call.gs_user_data.push_back(static_cast<uint32_t>(va >> 32));
                    }
                }

                /* FS user SGPRs (skip for depth-only draws with no PS). */
                const BOOL hasFs = rd.meshPipeline
                                       ? [rd.meshPipeline gmHasFragmentStage]
                                       : [rd.pipeline gmHasFragmentStage];
                if (hasFs) {
                    uint64_t fsStVA = zeroPageVA;
                    const BOOL fsUsesSt = rd.meshPipeline
                                              ? [rd.meshPipeline gmFsUsesStageTable]
                                              : [rd.pipeline gmFsUsesStageTable];
                    if (fsUsesSt) {
                        gm::native::NativeBo stBo = {};
                        if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, stBo, err) ||
                            !stBo.cpu) {
                            cleanupTables();
                            return gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"FS stage table alloc failed: %s", err.c_str()]);
                        }
                        populate_stage_table(static_cast<uint8_t *>(stBo.cpu), zeroPageVA,
                                             rd.fsBufVAs, rd.fsBufLens, rd.fsTextures, rd.fsSamplers);
                        if (rd.meshPipeline) {
                            [rd.meshPipeline gmWriteInlineSamplers:stBo.cpu fragment:YES];
                        } else if (rd.pipeline) {
                            [rd.pipeline gmWriteInlineSamplers:stBo.cpu fragment:YES];
                        }
                        fsStVA = stBo.gpu_va;
                        tempStageTables.push_back(stBo);
                    }
                    call.ps_user_start = 0u;
                    call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA & 0xFFFFFFFFull));
                    call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA >> 32));
                    call.ps_user_data.push_back(0u);
                    call.ps_user_data.push_back(0u);
                    const uint8_t fsInCnt = rd.meshPipeline
                                                ? [rd.meshPipeline gmFsInlineCount]
                                                : [rd.pipeline gmFsInlineCount];
                    for (uint8_t k = 0; k < fsInCnt; ++k) {
                        const uint8_t slot = rd.meshPipeline
                                                 ? [rd.meshPipeline gmFsInlineSlot:k]
                                                 : [rd.pipeline gmFsInlineSlot:k];
                        const uint64_t va = (slot < gm::native::mtl::kMaxBufferBindings && rd.fsBufVAs[slot])
                                                ? rd.fsBufVAs[slot]
                                                : zeroPageVA;
                        call.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                        call.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
                    }
                }

                spec.draws.push_back(std::move(call));
            }

            __atomic_thread_fence(__ATOMIC_RELEASE);
            const gm::native::NativeGfxSubmitResult res = core->gfxRunner->run_render_pass(spec);
            cleanupTables();
            if (!res.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"GFX12 render pass failed: %s", res.error.c_str()]);
            }
        }

        /* 4. Real MSAA resolve passes (2x/4x/8x -> 1x resolveTexture via GFX12 txf_ms meta shader). */
        if (anyResolve) {
            for (const auto &ct : colors) {
                if (!ct.enabled || !ct.needsResolve || !ct.texture || !ct.resolveTexture) continue;
                const auto cfmt = static_cast<GmColorAttachmentFormat>(
                    gm::native::mtl::mtl_format_to_color_attachment_fmt(
                        static_cast<uint32_t>(ct.resolveTexture.pixelFormat)));
                const auto *resMeta = get_resolve_meta_pipeline(
                    *core, gfxFamily, targetSamples, cfmt, err);
                if (!resMeta || !resMeta->valid) {
                    return gm::native::mtl::make_native_objc_error(
                        3, [NSString stringWithFormat:@"MSAA resolve compile failed: %s", err.c_str()]);
                }

                gm::native::NativeBo rStBo = {};
                if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, rStBo, err) ||
                    !rStBo.cpu) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"MSAA resolve stage table alloc failed: %s", err.c_str()]);
                }
                uint64_t bvas[gm::native::mtl::kMaxBufferBindings] = {};
                uint32_t blens[gm::native::mtl::kMaxBufferBindings] = {};
                populate_stage_table(static_cast<uint8_t *>(rStBo.cpu), zeroPageVA,
                                     bvas, blens, {{0u, ct.texture}}, {});

                const auto &rsl = [ct.resolveTexture gmSurfaceLayout];
                gm::native::NativeGfxRenderPassSpec rspec;
                rspec.screen_scissor = {0u, 0u, targetW, targetH};
                rspec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
                rspec.initial_scissor = {0u, 0u, targetW, targetH};
                rspec.initial_raster = gm_native_gfx_default_metal_raster_state();
                rspec.initial_depth_stencil = default_depth_stencil_state();
                rspec.initial_pipeline = meta_to_gfx_pso(*resMeta);
                rspec.emit_preamble = true;
                rspec.emit_host_end_barrier = true;

                rspec.color_targets.resize(1);
                auto &rt = rspec.color_targets[0];
                rt.enabled = true;
                rt.gpu_va = [ct.resolveTexture gmBaseGpuVA];
                rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                    static_cast<uint32_t>(ct.resolveTexture.pixelFormat));
                rt.width = targetW;
                rt.height = targetH;
                rt.depth = 1u;
                rt.mip_level = static_cast<uint32_t>(ct.resolveLevel);
                rt.max_mip = static_cast<uint32_t>(ct.resolveTexture.mipmapLevelCount > 0 ? ct.resolveTexture.mipmapLevelCount - 1 : 0);
                rt.slice_start = static_cast<uint32_t>(ct.resolveSlice);
                rt.slice_max = static_cast<uint32_t>(ct.resolveSlice);
                rt.sample_count = 1u;
                rt.swizzle_mode = rsl.valid ? rsl.swizzle_mode : ([ct.resolveTexture gmIsLinear] ? 0u : 3u);
                rt.tile_swizzle = rsl.valid ? rsl.tile_swizzle : 0u;
                rt.dcc_enable = (![ct.resolveTexture gmIsLinear] && rsl.valid && rsl.gfx12_dcc_enabled);
                rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
                rt.dcc_max_compressed_block_size = rsl.dcc_max_compressed_block_size;
                rt.blend = {false, 1, 0, 0, 1, 0, 0, 0xFu};

                gm::native::NativeGfxDrawCall rdraw;
                rdraw.kind = gm::native::NativeGfxDrawKind::Auto;
                rdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
                rdraw.vertex_count = 3u;
                rdraw.instance_count = 1u;
                rdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(zeroPageVA >> 32), 0u, 0u, 0u, 0u, 0u, 0u};
                rdraw.ps_user_data = {static_cast<uint32_t>(rStBo.gpu_va & 0xFFFFFFFFull),
                                      static_cast<uint32_t>(rStBo.gpu_va >> 32), 0u, 0u};
                rspec.draws.push_back(std::move(rdraw));

                __atomic_thread_fence(__ATOMIC_RELEASE);
                const auto rres = core->gfxRunner->run_render_pass(rspec);
                core->gfxRunner->free_buffer(rStBo);
                if (!rres.ok) {
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"GFX12 MSAA resolve failed: %s", rres.error.c_str()]);
                }
            }
        }

        /* 5. Sync IOSurface-backed render targets and resolve targets back to host. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (const auto &ct : colors) {
            if (ct.enabled && ct.texture && [ct.texture gmHasIoSurface]) {
                [ct.texture gmSyncToIoSurfaceWithError:nil];
            }
            if (ct.enabled && ct.needsResolve && ct.resolveTexture && [ct.resolveTexture gmHasIoSurface]) {
                [ct.resolveTexture gmSyncToIoSurfaceWithError:nil];
            }
        }
        return nil;
    }];

    for (const auto &s : endSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }

    for (const auto &uf : updateFences) {
        [_cmdBuf gmAppendSignalFence:uf.first generation:uf.second];
    }

    [_cmdBuf gmEndActiveEncoder:self];
}

- (GarnetNativeTileEncoderState *)gmEnsureTileState {
    if (!_tileState) {
        _tileState = [[GarnetNativeTileEncoderState alloc] initWithCommandBuffer:_cmdBuf device:_device];
    }
    return _tileState;
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (!_ended) [[self gmEnsureTileState] setImageblockWidth:width height:height];
}
- (void)setTileBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBuffer:buffer offset:offset atIndex:index];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBytes:bytes length:length atIndex:index];
}
- (void)setTileTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileTexture:texture atIndex:index];
}
- (void)setTileSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileSamplerState:sampler atIndex:index];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    if (!_ended) [[self gmEnsureTileState] dispatchThreadsPerTile:threadsPerTile];
}
- (GarnetNativeCommandBuffer *)gmCommandBuffer { return _cmdBuf; }
- (BOOL)gmIsEnded { return _ended; }

@end
