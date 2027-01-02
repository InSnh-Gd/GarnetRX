/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render.mm - Pure-native Objective-C++
 * MTLRenderPipelineState (AIR -> NIR -> ACO GFX12 via gm_mesa_gfx_bridge.h)
 * and shared render stage-table / meta-pipeline helpers.
 *
 * GarnetNativeRenderCommandEncoder lives in gm_native_objc_render_encoder.mm.
 */
#import "gm_native_objc_render_internal.h"
#import <objc/message.h>
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_dynlib.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_tess.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_vft.h"

#include "nm_air_metadata.h"
#include "nm_air_to_nir.h"
#include "nm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "nm_mtlb_parser.h"
#include "gm_native_air_link.h"
#include "gm_native_dynlib_pure.h"
#include "gm_native_inline_sampler.h"
#include "gm_native_ngg_cull.h"
#include "gm_nir_meta_gfx.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace gm::native::render_detail {

NSInteger status_code(gm::native::mtl::MtlStatus st) {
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
    out.db_shader_control = compiled.io_link.db_shader_control;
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

void populate_stage_table(uint8_t *cpu,
                                 uint64_t zeroPageVA,
                                 uint64_t logVA,
                                 const uint64_t bufVAs[gm::native::mtl::kMaxBufferBindings],
                                 const uint32_t bufLens[gm::native::mtl::kMaxBufferBindings],
                                 const std::pair<uint32_t, GarnetNativeTexture *> * _Nullable textures,
                                 size_t texCount,
                                 const std::pair<uint32_t, GarnetNativeSamplerState *> * _Nullable samplers,
                                 size_t sampCount,
                                 uint32_t * _Nullable texDirty,
                                 const std::pair<uint32_t, GarnetNativeTexture *> * _Nullable texOverrides,
                                 size_t texOverrideCount) {
    /* Most of the table is unused. After its first use only clear what a stage may have written:
     * the texture blocks a previous table filled and the small regions below. The buffer slots are
     * rewritten in full. */
    constexpr uint32_t kTexBlock = (kStSampBase - kStTexBase) / 32u;
    constexpr uint32_t kBufVaEnd = kStBufVaBase + 32u * sizeof(uint64_t);
    constexpr uint32_t kBufLenEnd = kStBufLenBase + 32u * sizeof(uint32_t);
    constexpr uint32_t kStrideEnd = kStVtxStrideBase + 32u * sizeof(uint32_t);
    uint32_t written = 0u;
    if (texDirty && *texDirty != UINT32_MAX) {
        const auto clear = [cpu](uint32_t begin, uint32_t end) { std::memset(cpu + begin, 0, end - begin); };
        clear(kBufVaEnd, kStBufLenBase);
        clear(kBufLenEnd, kStTexBase);
        for (uint32_t left = *texDirty; left != 0u; left &= left - 1u) {
            const uint32_t block = kStTexBase + static_cast<uint32_t>(__builtin_ctz(left)) * kTexBlock;
            clear(block, block + kTexBlock);
        }
        clear(kStSampBase, kStrideEnd);
        clear(nm::air::kNmStageTableSamplePositionsBase, nm::air::kNmStageTableSamplePositionsBase + 64u);
        clear(nm::air::kNmStageTableColorFetchBase,
              nm::air::kNmStageTableColorFetchBase + gm::native::mtl::kGfx12MaxColorTargets * 32u);
    } else {
        std::memset(cpu, 0, static_cast<size_t>(kStageTableAllocBytes));
    }
    std::memcpy(cpu + nm::air::kNmStageTableLogBase, &logVA, sizeof(logVA));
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
    if (textures) {
        for (size_t idx = 0u; idx < texCount; ++idx) {
            const auto &kv = textures[idx];
            if (kv.first < gm::native::mtl::kGfx12MaxTexBindings && kv.second) {
                uint32_t desc[8] = {};
                if ([kv.second gmBuildSqImgRsrc:desc error:nil]) {
                    std::memcpy(cpu + kStTexBase + static_cast<size_t>(kv.first) * 32u, desc, sizeof(desc));
                    written |= 1u << (kv.first * 32u / kTexBlock);
                }
            }
        }
    }
    if (texOverrides) {
        for (size_t idx = 0u; idx < texOverrideCount; ++idx) {
            const auto &kv = texOverrides[idx];
            if (kv.first < gm::native::mtl::kGfx12MaxTexBindings && kv.second) {
                uint32_t desc[8] = {};
                if ([kv.second gmBuildSqImgRsrc:desc error:nil]) {
                    std::memcpy(cpu + kStTexBase + static_cast<size_t>(kv.first) * 32u, desc, sizeof(desc));
                    written |= 1u << (kv.first * 32u / kTexBlock);
                }
            }
        }
    }
    if (samplers) {
        for (size_t idx = 0u; idx < sampCount; ++idx) {
            const auto &kv = samplers[idx];
            if (kv.first < gm::native::mtl::kGfx12MaxSamplerBindings && kv.second) {
                uint32_t desc[4] = {};
                [kv.second gmCopySqImgSamp:desc];
                std::memcpy(cpu + kStSampBase + static_cast<size_t>(kv.first) * 16u, desc, sizeof(desc));
            }
        }
    }
    if (texDirty) *texDirty = written;
}

gm_native_gfx_pipeline_state_t meta_to_gfx_pso(const gm::native::mtl::CachedMetaGfxPipeline &m,
                                               uint32_t raster_samples) {
    gm_native_gfx_pipeline_state_t p = {};
    p.raster_samples = raster_samples ? raster_samples : 1u;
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
    p.db_shader_control = m.db_shader_control;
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

const gm::native::mtl::CachedMetaGfxPipeline * _Nullable get_clear_meta_pipeline(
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

const gm::native::mtl::CachedMetaGfxPipeline * _Nullable get_resolve_meta_pipeline(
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

const gm::native::mtl::CachedMetaGfxPipeline * _Nullable get_stencil_clear_vs_pipeline(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    std::string &out_error) {
    if (core.metaStencilClearVs.valid) {
        return &core.metaStencilClearVs;
    }
    GmGfxCompiledPipeline fsTri = gm_meta_compile_fullscreen_tri_vs(family, false, {false, false, false});
    if (!fsTri.ok || fsTri.vs.code.empty()) {
        out_error = fsTri.error.empty() ? "stencil clear VS compile failed" : fsTri.error;
        return nullptr;
    }
    uint64_t vsClearVA = 0ull;
    if (!core.gfxRunner->upload_shader_isa(
            fsTri.vs.code.data(), fsTri.vs.code.size(), vsClearVA, out_error)) {
        return nullptr;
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

    gm::native::mtl::CachedMetaGfxPipeline cached;
    cached.vs_code_va = vsClearVA;
    cached.vs_rsrc1 = vsRegs.rsrc1;
    cached.vs_rsrc2 = vsRegs.rsrc2;
    cached.vs_rsrc3 = vsRegs.rsrc3;
    cached.vs_rsrc4 = vsRegs.rsrc4;
    cached.vs_wave32 = (vsRin.wave_size == 32u);
    cached.spi_shader_pos_format = 4u;
    cached.ge_cntl = (128u & 0x1FFu) | (256u << 9u);
    cached.valid = true;
    core.metaStencilClearVs = cached;
    return &core.metaStencilClearVs;
}

const gm::native::NativeCompiledKernel * _Nullable get_occlusion_resolve_kernel(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    uint32_t rb_count,
    bool boolean_mode,
    std::string &out_error) {
    if (rb_count == 0u || rb_count > 32u) {
        out_error = "occlusion resolve rb_count must be in [1, 32]";
        return nullptr;
    }
    if (!core.runner || !core.runner->is_initialized()) {
        out_error = "compute runner unavailable for occlusion resolve kernel";
        return nullptr;
    }
    if (core.metaOcclusionResolveRbCount != rb_count) {
        core.metaOcclusionResolveCountingReady = false;
        core.metaOcclusionResolveBooleanReady = false;
        core.metaOcclusionResolveRbCount = rb_count;
    }
    auto &ready = boolean_mode ? core.metaOcclusionResolveBooleanReady
                               : core.metaOcclusionResolveCountingReady;
    auto &cached = boolean_mode ? core.metaOcclusionResolveBoolean
                                : core.metaOcclusionResolveCounting;
    if (ready) {
        return &cached;
    }
    GmOcclusionResolveOptions opts;
    opts.rb_count = rb_count;
    opts.boolean_mode = boolean_mode;
    opts.record_asm = false;
    opts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_nir_meta_occlusion_resolve_gfx12(family, opts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = compiled.error.empty() ? "gm_nir_meta_occlusion_resolve_gfx12 failed" : compiled.error;
        return nullptr;
    }
    gm::native::NativeShaderUploadDesc udesc;
    udesc.name = boolean_mode ? "gm_meta_occlusion_resolve_bool" : "gm_meta_occlusion_resolve_count";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.spilled_vgprs = compiled.config.spilled_vgprs;
    udesc.spilled_sgprs = compiled.config.spilled_sgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    udesc.inline_buffer_mask = compiled.inline_buffer_mask;
    udesc.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    udesc.uses_grid_tiles = compiled.uses_grid_tiles;
    if (!core.runner->upload_compiled_shader(udesc, cached, out_error)) {
        return nullptr;
    }
    ready = true;
    return &cached;
}

static gm::native::MrtWritableTexMask writable_tex_mask_from_entry(
    const nm::air::AirEntryPointMeta &entry) {
    gm::native::MrtWritableTexMask mask{};
    for (const auto &arg : entry.inputs) {
        if (arg.unused || arg.kind != nm::air::AirArgKind::Texture) continue;
        /* AIR access: 1=read, 2=write, 3=read_write. */
        if (arg.access != 2u && arg.access != 3u) continue;
        if (arg.has_location_index &&
            arg.location_index_global_val_id == UINT32_MAX &&
            arg.array_length_global_val_id == UINT32_MAX) {
            mask.mark_range_writable(arg.location_index,
                                     arg.array_length ? arg.array_length : 1u);
        } else {
            mask.mark_all_writable();
        }
    }
    return mask;
}

static gm::native::MrtWritableTexMask extract_writable_tex_mask_for_fn(
    GarnetNativeFunction * _Nullable fn) {
    gm::native::MrtWritableTexMask mask{};
    if (!fn) return mask;
    NSData *bc = [fn gmBitcodeData];
    NSString *entryName = [fn gmEntryName];
    if (!bc || bc.length == 0 || !entryName || entryName.length == 0) return mask;
    const uint8_t *rawBc = nullptr;
    size_t rawSize = 0u;
    std::string airErr;
    if (!nm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                 static_cast<size_t>(bc.length),
                                 rawBc, rawSize, airErr)) {
        return mask;
    }
    nm::air::AirModule mod;
    if (!nm::air::parse_air_bitcode(rawBc, rawSize, mod, airErr) ||
        !nm::air::parse_air_metadata(mod, airErr)) {
        return mask;
    }
    const std::string want(entryName.UTF8String);
    const std::string wantBase = nm::air::extract_itanium_base_name(want);
    for (const auto &ep : mod.entries) {
        if (ep.func_name == want ||
            (!wantBase.empty() && nm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
            return writable_tex_mask_from_entry(ep);
        }
    }
    return mask;
}

nir_shader * _Nullable lower_air_func_to_nir(GarnetNativeFunction *fn,
                                             const struct nir_shader_compiler_options *nir_opts,
                                             const StageLinks &links,
                                             nm::air::NmAirLoweringOptions lowOpts,
                                             uint32_t default_wave_size,
                                             nm::air::NmAirNirOutput &out,
                                             std::string &out_error,
                                             gm::native::MrtWritableTexMask * _Nullable out_writable_tex_mask) {
    NSData *bc = [fn gmBitcodeData];
    NSString *entryName = [fn gmEntryName];
    if (!bc || bc.length == 0 || !entryName || entryName.length == 0) {
        out_error = "function missing AIR bitcode or entry name";
        return nullptr;
    }

    const uint8_t *rawBc = nullptr;
    size_t rawSize = 0u;
    if (!nm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                 static_cast<size_t>(bc.length),
                                 rawBc, rawSize, out_error)) {
        return nullptr;
    }

    auto mod = std::make_shared<nm::air::AirModule>();
    if (!nm::air::parse_air_bitcode(rawBc, rawSize, *mod, out_error) ||
        !nm::air::parse_air_metadata(*mod, out_error)) {
        return nullptr;
    }

    const std::string want(entryName.UTF8String);
    const std::string wantBase = nm::air::extract_itanium_base_name(want);
    const nm::air::AirEntryPointMeta *entry = nullptr;
    for (const auto &ep : mod->entries) {
        if (ep.func_name == want ||
            (!wantBase.empty() && nm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
            entry = &ep;
            break;
        }
    }
    if (!entry) {
        out_error = "AIR entry point not found: " + want;
        return nullptr;
    }
    if (out_writable_tex_mask) {
        *out_writable_tex_mask = writable_tex_mask_from_entry(*entry);
    }

    nm::air::NmAirCompilerOptions compOpts =
        gm_mesa_make_amd_air_compiler_options(nir_opts);
    compOpts.max_shared_memory_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;
    compOpts.default_wave_size = default_wave_size;

    /* Pure-native GFX12 compiles VS and FS separately with independent per-stage
     * Stage Binding Tables; keep desc_set = 0 so gm_mesa_aco_descriptors.cpp:201
     * matches gm_mesa_gfx_abi_io.cpp:42 and lowers inline buffer(0..4) SGPRs
     * instead of reading stage_table_va[slot] from zeroPageVA (NULL deref / GPU fault). */
    lowOpts.fs_desc_set_1 = false;
    /* Pure-native Stage Binding Table has no Tier-1 argbuf descriptor slots (256+);
     * treat struct-of-pointer arguments as Tier-2 64-bit GPU VA loads (BDA). */
    lowOpts.tier2_argbuf = true;
    lowOpts.rt_ift_use_remap_table = true;
    lowOpts.rt_allow_multi_level = true;
    lowOpts.rt_max_instancing_levels = 4u;
    lowOpts.func_constants = gm::native::lowering_constants([fn gmFuncConstants]);
    if (!gm::native::link_air_functions(mod, &links.names, &links.external, &links.groups, lowOpts, out_error)) {
        return nullptr;
    }

    out = nm::air::lower_air_to_nir(compOpts, *mod, *entry, lowOpts);
    if (out.status != nm::air::NM_AIR_OK || !out.nir) {
        out_error = "lower_air_to_nir failed: " + out.error_detail;
        return nullptr;
    }
    if (out.meta.rt_mlas_levels > 4u) {
        ralloc_free(out.nir);
        out.nir = nullptr;
        out_error = "RT multi-level instancing depth exceeds GFX12 limit (4)";
        return nullptr;
    }
    return out.nir;
}

bool collect_stage_links(GarnetDevice *device, GarnetNativeFunction *entryFn, id _Nullable linkedObj,
                         NSArray * _Nullable preloadedLibs, StageLinks &out, std::string &outErr) {
    out = {};
    NSArray *binFns = (linkedObj && [linkedObj respondsToSelector:@selector(binaryFunctions)])
                          ? [linkedObj performSelector:@selector(binaryFunctions)]
                          : nil;
    std::unordered_set<std::string> addedExtSyms, binarySyms;
    if (preloadedLibs.count > 0 || binFns.count > 0) {
        if (!gm::native::dynlib::native_dynlib_ready(
                gm::native::mtl::is_current_process_window_server(),
                std::getenv("GARNET_NATIVE_DYNLIB"))) {
            outErr = "UNSUPPORTED: preloadedLibraries/binaryFunctions unavailable here (GARNET_NATIVE_DYNLIB=0 disables them)";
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
            binarySyms.insert(en.UTF8String); /* linked below, with the functions that have handles */
        }
        for (GarnetNativeDynamicLibrary *dl in dynLibs) {
            const auto &c = [dl gmContainer];
            for (const auto &sym : c.symbols) {
                if (binarySyms.count(sym) || !addedExtSyms.insert(sym).second) {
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
                out.external.push_back(std::move(et));
            }
        }
    }
    if (!linkedObj) return true;
    std::vector<std::string> pubN, privN;
    std::unordered_map<std::string, std::vector<std::string>> groupMap;
    std::vector<gm::native::dynlib::CrossLibLinkedCandidate> candidates;
    std::vector<std::vector<gm::native::NativeFuncConstBinding>> candidateConstants;
    NSData *entryBC = [entryFn gmBitcodeData];
    auto pushArr = [&](NSArray *arr, std::vector<std::string> &dst) -> bool {
        for (id fobj in arr) {
            if (![fobj isKindOfClass:[GarnetNativeFunction class]] ||
                [(GarnetNativeFunction *)fobj device] != device) {
                outErr = "linked function must belong to this GarnetDevice";
                return false;
            }
            auto *lfn = static_cast<GarnetNativeFunction *>(fobj);
            NSString *en = [lfn gmEntryName];
            if (!en || en.length == 0) {
                outErr = "linked function missing entry name";
                return false;
            }
            NSString *ln = [lfn name];
            std::string symStr(en.UTF8String);
            std::string linkStr = (ln && ln.length > 0) ? std::string(ln.UTF8String) : symStr;
            const bool hasAlias = (linkStr != symStr);
            NSData *lbc = [lfn gmBitcodeData];
            /* A specialized function keeps its own constants or alias name, so it links like one from another library. */
            const bool sameLib =
                entryBC && lbc && [lbc isEqualToData:entryBC] && [lfn gmFuncConstants].empty() && !hasAlias;
            if (!sameLib && (!lbc || lbc.length == 0)) {
                outErr = "cross-library linked function missing AIR bitcode";
                return false;
            }
            dst.push_back(linkStr);
            gm::native::dynlib::CrossLibLinkedCandidate cand;
            cand.entry_name = std::move(symStr);
            cand.link_name = std::move(linkStr);
            cand.bitcode = (!sameLib && lbc) ? static_cast<const uint8_t *>(lbc.bytes) : nullptr;
            cand.bitcode_len = (!sameLib && lbc) ? static_cast<size_t>(lbc.length) : 0u;
            cand.same_library = sameLib;
            candidates.push_back(std::move(cand));
            candidateConstants.push_back([lfn gmFuncConstants]);
        }
        return true;
    };
    if ([linkedObj respondsToSelector:@selector(functions)] &&
        !pushArr([linkedObj performSelector:@selector(functions)], pubN)) return false;
    if (!pushArr(binFns, pubN)) return false;
    if ([linkedObj respondsToSelector:@selector(privateFunctions)] &&
        !pushArr([linkedObj performSelector:@selector(privateFunctions)], privN)) return false;
    if ([linkedObj respondsToSelector:@selector(groups)]) {
        NSDictionary *gdict = [linkedObj performSelector:@selector(groups)];
        if (gdict && gdict.count > 0) {
            if (![gdict isKindOfClass:[NSDictionary class]]) {
                outErr = "linkedFunctions.groups must be an NSDictionary";
                return false;
            }
            for (id key in gdict) {
                if (![key isKindOfClass:[NSString class]] || [(NSString *)key length] == 0) {
                    outErr = "linkedFunctions.groups key must be a non-empty NSString";
                    return false;
                }
                id val = gdict[key];
                if (![val isKindOfClass:[NSArray class]]) {
                    outErr = "linkedFunctions.groups value must be an NSArray";
                    return false;
                }
                std::vector<std::string> members;
                if (!pushArr(static_cast<NSArray *>(val), members)) {
                    return false;
                }
                if (!members.empty()) {
                    groupMap.emplace(std::string([(NSString *)key UTF8String]), std::move(members));
                }
            }
        }
    }
    if (pubN.empty() && privN.empty() && groupMap.empty()) return true;
    if (!gm::native::vft::native_vft_ready(
            gm::native::mtl::is_current_process_window_server(),
            std::getenv("GARNET_NATIVE_VFT"))) {
        outErr = "UNSUPPORTED: linkedFunctions unavailable here (GARNET_NATIVE_VFT=0 disables them)";
        return false;
    }
    gm::native::dynlib::CrossLibLinkedPlan crossPlan;
    if (!gm::native::dynlib::plan_cross_library_linked_targets(candidates, crossPlan, outErr)) {
        return false;
    }
    for (size_t idx : crossPlan.external_candidate_idxs) {
        const auto &c = candidates[idx];
        const std::string &dedupKey = c.link_name.empty() ? c.entry_name : c.link_name;
        if (!addedExtSyms.insert(dedupKey).second) {
            continue;
        }
        gm::native::NativeExternalLinkedTarget et;
        et.bitcode.assign(c.bitcode, c.bitcode + c.bitcode_len);
        et.entry_name = c.entry_name;
        et.link_name = c.link_name;
        et.func_constants = candidateConstants[idx];
        out.external.push_back(std::move(et));
    }
    return gm::native::vft::collect_linked_function_groups(
        pubN, privN, groupMap, out.names, out.groups, outErr);
}

} // namespace gm::native::render_detail

namespace {

using gm::native::render_detail::kStSampBase;
using gm::native::render_detail::kStVtxStrideBase;
using gm::native::render_detail::status_code;

/* Lock NativeMetal-AMD NmVertexFormat values against gm_native_mtl_gfx_state.cpp. */
static_assert(NM_VTX_FMT_INVALID == 0u,            "NM_VTX_FMT_INVALID");
static_assert(NM_VTX_FMT_FLOAT == 1u,              "NM_VTX_FMT_FLOAT");
static_assert(NM_VTX_FMT_FLOAT2 == 2u,             "NM_VTX_FMT_FLOAT2");
static_assert(NM_VTX_FMT_FLOAT3 == 3u,             "NM_VTX_FMT_FLOAT3");
static_assert(NM_VTX_FMT_FLOAT4 == 4u,             "NM_VTX_FMT_FLOAT4");
static_assert(NM_VTX_FMT_HALF2 == 5u,              "NM_VTX_FMT_HALF2");
static_assert(NM_VTX_FMT_HALF4 == 6u,              "NM_VTX_FMT_HALF4");
static_assert(NM_VTX_FMT_UCHAR4 == 7u,             "NM_VTX_FMT_UCHAR4");
static_assert(NM_VTX_FMT_UCHAR4_NORM == 8u,        "NM_VTX_FMT_UCHAR4_NORM");
static_assert(NM_VTX_FMT_CHAR4 == 9u,              "NM_VTX_FMT_CHAR4");
static_assert(NM_VTX_FMT_CHAR4_NORM == 10u,        "NM_VTX_FMT_CHAR4_NORM");
static_assert(NM_VTX_FMT_USHORT2 == 11u,           "NM_VTX_FMT_USHORT2");
static_assert(NM_VTX_FMT_USHORT2_NORM == 12u,      "NM_VTX_FMT_USHORT2_NORM");
static_assert(NM_VTX_FMT_USHORT4 == 13u,           "NM_VTX_FMT_USHORT4");
static_assert(NM_VTX_FMT_USHORT4_NORM == 14u,      "NM_VTX_FMT_USHORT4_NORM");
static_assert(NM_VTX_FMT_SHORT2 == 15u,            "NM_VTX_FMT_SHORT2");
static_assert(NM_VTX_FMT_SHORT2_NORM == 16u,       "NM_VTX_FMT_SHORT2_NORM");
static_assert(NM_VTX_FMT_SHORT4 == 17u,            "NM_VTX_FMT_SHORT4");
static_assert(NM_VTX_FMT_SHORT4_NORM == 18u,       "NM_VTX_FMT_SHORT4_NORM");
static_assert(NM_VTX_FMT_UINT == 19u,              "NM_VTX_FMT_UINT");
static_assert(NM_VTX_FMT_UINT2 == 20u,             "NM_VTX_FMT_UINT2");
static_assert(NM_VTX_FMT_UINT3 == 21u,             "NM_VTX_FMT_UINT3");
static_assert(NM_VTX_FMT_UINT4 == 22u,             "NM_VTX_FMT_UINT4");
static_assert(NM_VTX_FMT_INT == 23u,               "NM_VTX_FMT_INT");
static_assert(NM_VTX_FMT_INT2 == 24u,              "NM_VTX_FMT_INT2");
static_assert(NM_VTX_FMT_INT3 == 25u,              "NM_VTX_FMT_INT3");
static_assert(NM_VTX_FMT_INT4 == 26u,              "NM_VTX_FMT_INT4");
static_assert(NM_VTX_FMT_UINT1010102_NORM == 27u,  "NM_VTX_FMT_UINT1010102_NORM");
static_assert(NM_VTX_FMT_INT1010102_NORM == 28u,   "NM_VTX_FMT_INT1010102_NORM");
static_assert(NM_VTX_FMT_BGRA8_NORM == 29u,        "NM_VTX_FMT_BGRA8_NORM");
static_assert(NM_VTX_FMT_UCHAR2 == 30u);
static_assert(NM_VTX_FMT_UCHAR3 == 31u);
static_assert(NM_VTX_FMT_CHAR2 == 32u);
static_assert(NM_VTX_FMT_CHAR3 == 33u);
static_assert(NM_VTX_FMT_UCHAR2_NORM == 34u);
static_assert(NM_VTX_FMT_UCHAR3_NORM == 35u);
static_assert(NM_VTX_FMT_CHAR2_NORM == 36u);
static_assert(NM_VTX_FMT_CHAR3_NORM == 37u);
static_assert(NM_VTX_FMT_USHORT3 == 38u);
static_assert(NM_VTX_FMT_SHORT3 == 39u);
static_assert(NM_VTX_FMT_USHORT3_NORM == 40u);
static_assert(NM_VTX_FMT_SHORT3_NORM == 41u);
static_assert(NM_VTX_FMT_HALF3 == 42u);
static_assert(NM_VTX_FMT_UCHAR == 43u);
static_assert(NM_VTX_FMT_CHAR == 44u);
static_assert(NM_VTX_FMT_UCHAR_NORM == 45u);
static_assert(NM_VTX_FMT_CHAR_NORM == 46u);
static_assert(NM_VTX_FMT_USHORT == 47u);
static_assert(NM_VTX_FMT_SHORT == 48u);
static_assert(NM_VTX_FMT_USHORT_NORM == 49u);
static_assert(NM_VTX_FMT_SHORT_NORM == 50u);
static_assert(NM_VTX_FMT_HALF == 51u);
static_assert(NM_VTX_FMT_FLOATRG11B10 == 52u);
static_assert(NM_VTX_FMT_FLOATRGB9E5 == 53u);

static NmVertexFormat map_mtl_vertex_format(MTLVertexFormat fmt) {
    return static_cast<NmVertexFormat>(
        gm::native::mtl::mtl_vertex_format_to_gm_vtx_fmt(static_cast<uint32_t>(fmt)));
}

using InlineSamplers = std::vector<std::array<uint32_t, 4>>;
static constexpr size_t kInlineSamplerOffset = kStSampBase +
    (nm::air::kNmInlineSamplerSlotBase - nm::air::kNmSamplerSlotBase) * 16;
static_assert(kInlineSamplerOffset + 16 * 16 <= kStVtxStrideBase);

static bool compile_inline_samplers(const gm::native::NativeSurfaceContext &ctx,
                                    const nm::air::NmAirReflectionMeta &meta,
                                    InlineSamplers &out, std::string &err) {
    for (const auto &sampler : meta.inline_samplers) {
        gm::native::NativeSamplerDesc desc;
        if (sampler.desc_set != 0 || sampler.desc_slot != nm::air::kNmInlineSamplerSlotBase + out.size() ||
            out.size() >= 16 || !gm::native::decode_inline_sampler(sampler, desc)) {
            err = "invalid AIR inline sampler or slot";
            return false;
        }
        if (!ctx.build_sampler_descriptor(desc, out.emplace_back().data(), err)) return false;
    }
    return true;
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
    uint32_t _maxVertexAmplificationCount;
    BOOL _supportsIcb;
    BOOL _alphaToCoverage;
    BOOL _alphaToOne;
    BOOL _rasterizationEnabled;
    BOOL _fsUsesDiscard;
    BOOL _fsWritesDepth;
    BOOL _fsWritesStencil;
    gm::native::MrtWritableTexMask _vsWritableTexMask;
    gm::native::MrtWritableTexMask _fsWritableTexMask;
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
    if (error) *error = nil;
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
    _supportsIcb = rpd.supportIndirectCommandBuffers;
    _rasterizationEnabled = rpd.isRasterizationEnabled ? YES : NO;
    id vsObj = rpd.vertexFunction;
    id fsObj = _rasterizationEnabled ? rpd.fragmentFunction : nil;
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
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    const uint32_t maxDeviceAmp = gm::native::mtl::native_vertex_amp_max_count();
    const uint64_t reqAmpCount = static_cast<uint64_t>(rpd.maxVertexAmplificationCount);
    if (reqAmpCount == 0ull || reqAmpCount > maxDeviceAmp) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:
                                 @"unsupported maxVertexAmplificationCount %llu (device max %u)",
                                 static_cast<unsigned long long>(reqAmpCount), maxDeviceAmp]);
        }
        return nil;
    }
    _maxVertexAmplificationCount = static_cast<uint32_t>(reqAmpCount);
    const auto vst = gm::native::mtl::validate_render_pipeline_desc(in, _blends, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    /* Lookup order: (1) explicit MTLBinaryArchive [caller], (2) read-only NMAIRPK1 pack
     * (zero writes, active for WindowServer/sandboxed processes), (3) writable GRBA v3
     * disk cache (GARNET_NATIVE_DISK_CACHE=0 disables, WS always OFF), (4) live AIR->NIR->ACO. */
    static const bool kDiskCacheEnvReady =
        gm::native::native_disk_cache_ready(
            gm::native::mtl::is_current_process_window_server(),
            std::getenv("GARNET_NATIVE_DISK_CACHE"));
    const bool canSaveDiskCache = kDiskCacheEnvReady;
    auto hasLinkedFns = [](id linkedObj) -> bool {
        if (!linkedObj) return false;
        if ([linkedObj respondsToSelector:@selector(functions)]) {
            NSArray *a = [linkedObj performSelector:@selector(functions)];
            if (a.count > 0) return true;
        }
        if ([linkedObj respondsToSelector:@selector(privateFunctions)]) {
            NSArray *a = [linkedObj performSelector:@selector(privateFunctions)];
            if (a.count > 0) return true;
        }
        if ([linkedObj respondsToSelector:@selector(binaryFunctions)]) {
            NSArray *a = [linkedObj performSelector:@selector(binaryFunctions)];
            if (a.count > 0) return true;
        }
        if ([linkedObj respondsToSelector:@selector(groups)]) {
            NSDictionary *d = [linkedObj performSelector:@selector(groups)];
            if (d.count > 0) return true;
        }
        return false;
    };
    bool hasLinkedOrPreloaded = false;
    bool isTessPipeline = false;
    if (vsObj && [vsObj respondsToSelector:@selector(patchType)] &&
        [vsObj patchType] != MTLPatchTypeNone) {
        isTessPipeline = true;
    }
    if ([rpd respondsToSelector:@selector(vertexLinkedFunctions)] &&
        hasLinkedFns([rpd performSelector:@selector(vertexLinkedFunctions)])) {
        hasLinkedOrPreloaded = true;
    }
    if (!hasLinkedOrPreloaded && [rpd respondsToSelector:@selector(fragmentLinkedFunctions)] &&
        hasLinkedFns([rpd performSelector:@selector(fragmentLinkedFunctions)])) {
        hasLinkedOrPreloaded = true;
    }
    if (!hasLinkedOrPreloaded && [rpd respondsToSelector:@selector(vertexPreloadedLibraries)]) {
        NSArray *libs = [rpd performSelector:@selector(vertexPreloadedLibraries)];
        if (libs.count > 0) hasLinkedOrPreloaded = true;
    }
    if (!hasLinkedOrPreloaded && [rpd respondsToSelector:@selector(fragmentPreloadedLibraries)]) {
        NSArray *libs = [rpd performSelector:@selector(fragmentPreloadedLibraries)];
        if (libs.count > 0) hasLinkedOrPreloaded = true;
    }
    gm::native::ba::ArchiveEnv cacheEnv{};
    gm::native::Sha256Digest renderCacheKey{};
    bool haveRenderCacheKey = false;
    std::string vsEntryStr;
    if (vsObj) {
        NSString *vsEntry = [static_cast<GarnetNativeFunction *>(vsObj) gmEntryName];
        if (vsEntry && vsEntry.UTF8String) vsEntryStr = vsEntry.UTF8String;
    }
    gm::native::Sha256Digest baseKey{};
    if (!isTessPipeline && !hasLinkedOrPreloaded && !vsEntryStr.empty() &&
        [GarnetNativeBinaryArchive gmArchiveEnvForCore:core outEnv:cacheEnv error:nil] &&
        [GarnetNativeBinaryArchive gmBuildRenderKeyForDescriptor:rpd env:cacheEnv outKey:baseKey]) {
        gm::native::RenderVariantFlags rflags{};
        rflags.input_primitive_topology = static_cast<uint32_t>(rpd.inputPrimitiveTopology);
        static const bool kNggcEnabled = []() {
            const char *culling = std::getenv("GARNET_NGGC"); /* 0 turns off culling in the vertex stage */
            return !(culling && std::strcmp(culling, "0") == 0);
        }();
        rflags.nggc_enabled = kNggcEnabled;
        rflags.rasterization_enabled = rpd.isRasterizationEnabled ? true : false;
        rflags.max_vertex_amp_count = _maxVertexAmplificationCount;
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            if (_blends[i].blend_enable &&
                ((_blends[i].src_rgb >= 13u && _blends[i].src_rgb <= 16u) ||
                 (_blends[i].dst_rgb >= 13u && _blends[i].dst_rgb <= 16u) ||
                 (_blends[i].src_alpha >= 13u && _blends[i].src_alpha <= 16u) ||
                 (_blends[i].dst_alpha >= 13u && _blends[i].dst_alpha <= 16u))) {
                rflags.dual_source_blend = true;
                break;
            }
        }
        renderCacheKey = gm::native::derive_render_variant_cache_key(baseKey, rflags);
        haveRenderCacheKey = true;

        auto restoreCached = [&](const uint8_t *bytes, size_t len) -> BOOL {
            gm::native::ba::ArchiveRenderPayload cachedPayload{};
            if (!gm::native::ba::decode_render_payload(bytes, len, cachedPayload) ||
                cachedPayload.vs.code_dwords.empty() ||
                (cachedPayload.has_fragment && cachedPayload.fs.code_dwords.empty())) {
                return NO;
            }
            NSError *cacheErr = nil;
            if (![self gmApplyArchivePayload:cachedPayload
                                        core:core
                                      device:device
                                  descriptor:rpd
                                       error:&cacheErr]) {
                return NO;
            }
            if (outPayload) *outPayload = std::move(cachedPayload);
            return YES;
        };

        std::vector<uint8_t> memBlob;
        if (core && core->inMemRenderPsoCache.get(renderCacheKey, memBlob) &&
            !memBlob.empty() && restoreCached(memBlob.data(), memBlob.size())) {
            return self;
        }
        gm::native::Nmairpk1FunctionRecord packRec{};
        if (gm::native::mtl::lookup_shader_pack_entry(
                core, vsEntryStr, renderCacheKey, gm::native::Nmairpk1Stage::Vertex, packRec) &&
            !packRec.meta_bytes.empty() &&
            restoreCached(packRec.meta_bytes.data(), packRec.meta_bytes.size())) {
            if (core) core->inMemRenderPsoCache.put(renderCacheKey, packRec.meta_bytes);
            return self;
        }
        if (canSaveDiskCache) {
            gm::native::IsaCacheEntry cachedEntry{};
            gm::native::CacheStatus gst = gm::native::CacheStatus::Miss;
            {
                std::lock_guard<std::mutex> dcLock(core->diskCacheMutex);
                if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(*core, isWs)) {
                    gst = dc->get(renderCacheKey, cachedEntry, /*invalidate_legacy=*/true);
                }
            }
            if (gst == gm::native::CacheStatus::Ok &&
                restoreCached(cachedEntry.reflection_bytes.data(),
                              cachedEntry.reflection_bytes.size())) {
                if (core) core->inMemRenderPsoCache.put(renderCacheKey, cachedEntry.reflection_bytes);
                return self;
            }
        }
        {
            gm::native::IsaCacheEntry prewarmEntry{};
            if (gm::native::mtl::lookup_prewarm_pso_entry(core, renderCacheKey, prewarmEntry) &&
                restoreCached(prewarmEntry.reflection_bytes.data(),
                              prewarmEntry.reflection_bytes.size())) {
                if (core) core->inMemRenderPsoCache.put(renderCacheKey, prewarmEntry.reflection_bytes);
                return self;
            }
        }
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
    if (nirOpts.max_unroll_iterations < 32)
        nirOpts.max_unroll_iterations = 32;
    if (nirOpts.max_unroll_iterations_aggressive < 128)
        nirOpts.max_unroll_iterations_aggressive = 128;
    nirOpts.lower_doubles_options = static_cast<nir_lower_doubles_options>(
        nirOpts.lower_doubles_options | nir_lower_drcp | nir_lower_dsqrt |
        nir_lower_drsq | nir_lower_ddiv);

    gm::native::render_detail::StageLinks vsLinks, fsLinks;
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
        !gm::native::render_detail::collect_stage_links(device, static_cast<GarnetNativeFunction *>(vsObj),
                                                         vsLinked, vsPreloaded, vsLinks, err)) {
        if (error) *error = [GarnetNativeDynamicLibrary gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure)
                                                               detail:@(err.c_str())];
        return nil;
    }
    if (fsObj && (fsLinked || fsPreloaded.count > 0) &&
        !gm::native::render_detail::collect_stage_links(device, static_cast<GarnetNativeFunction *>(fsObj),
                                                         fsLinked, fsPreloaded, fsLinks, err)) {
        if (error) *error = [GarnetNativeDynamicLibrary gmDynlibError:static_cast<NSInteger>(MTLDynamicLibraryErrorCompilationFailure)
                                                               detail:@(err.c_str())];
        return nil;
    }

    _vsLinkedNames = vsLinks.names;
    _fsLinkedNames = fsLinks.names;

    nm::air::NmAirNirOutput vsNirOut, fsNirOut;
    gm::native::MrtWritableTexMask vsWritableTexMask{}, fsWritableTexMask{};
    nir_shader *vsNir = gm::native::render_detail::lower_air_func_to_nir(
        static_cast<GarnetNativeFunction *>(vsObj), &nirOpts, vsLinks, {}, 64u, vsNirOut, err,
        &vsWritableTexMask);
    if (!vsNir) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"VS AIR->NIR failed: %s", err.c_str()]);
        }
        return nil;
    }

    nir_shader *fsNir = nullptr;
    if (fsObj) {
        nm::air::NmAirLoweringOptions fsLowering;
        fsLowering.raster_sample_count = in.sample_count; /* [[color(n)]] reads the sample of its own */
        fsNir = gm::native::render_detail::lower_air_func_to_nir(
        static_cast<GarnetNativeFunction *>(fsObj), &nirOpts, fsLinks, fsLowering, 64u, fsNirOut, err,
        &fsWritableTexMask);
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

    if (fsObj && !gm::native::render_detail::color_inputs_bindable(
                     fsNirOut.meta.fb_fetch_mask, rpd.colorAttachments, err)) {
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
    /* A culling shader assumes three vertices per primitive, so only a pipeline that declares
     * triangles may have one. */
    copts.enable_ngg_culling = rpd.inputPrimitiveTopology == MTLPrimitiveTopologyClassTriangle &&
                               rpd.isRasterizationEnabled && !isTessPipeline;
    copts.enable_inline_buffer_sgprs = true;
    copts.record_asm = false;
    copts.record_ir = false;
    copts.vs_requires_simdgroup_32 = vsNirOut.meta.requires_simdgroup_32;
    copts.fs_requires_simdgroup_32 = fsObj ? fsNirOut.meta.requires_simdgroup_32 : false;
    const bool anyRtMlas =
        vsNirOut.meta.rt_uses_multi_level || (fsObj && fsNirOut.meta.rt_uses_multi_level);
    const uint32_t maxRtMlas = std::max(
        vsNirOut.meta.rt_mlas_levels, fsObj ? fsNirOut.meta.rt_mlas_levels : 1u);
    copts.rt_opts.allow_multi_level = anyRtMlas;
    copts.rt_opts.max_mlas_levels = anyRtMlas ? maxRtMlas : 1u;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        copts.color_formats[i] = static_cast<GmColorAttachmentFormat>(
            gm::native::mtl::mtl_format_to_color_attachment_fmt(in.colors[i].pixel_format));
        copts.color_write_masks[i] = _blends[i].write_mask & 0xFu;
    }
    copts.dual_src_blend = gm_native_gfx_blend_is_dual_source(&_blends[0]);

    if (rpd.vertexDescriptor) {
        MTLVertexDescriptor *vd = rpd.vertexDescriptor;
        const uint32_t maxLayouts = std::min<uint32_t>(kGmGfx12MaxVertexBuffers, 31u);
        for (uint32_t i = 0u; i < maxLayouts; ++i) {
            MTLVertexBufferLayoutDescriptor *ld = vd.layouts[i];
            if (!ld || ld.stride == 0) continue;
            const bool dynamicStride = ld.stride == MTLBufferLayoutStrideDynamic;
            copts.vertex_descriptor.layouts[i].dynamic_stride = dynamicStride;
            copts.vertex_descriptor.layouts[i].stride =
                dynamicStride ? 0u : static_cast<uint32_t>(ld.stride);
            copts.vertex_descriptor.layouts[i].step_rate = static_cast<uint32_t>(ld.stepRate);
            switch (ld.stepFunction) {
            case MTLVertexStepFunctionConstant:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_CONSTANT;
                break;
            case MTLVertexStepFunctionPerInstance:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_INSTANCE;
                break;
            case MTLVertexStepFunctionPerPatch:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_PATCH;
                break;
            case MTLVertexStepFunctionPerPatchControlPoint:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_PATCH_CONTROL_POINT;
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
            const NmVertexFormat gvf = map_mtl_vertex_format(ad.format);
            if (gvf == NM_VTX_FMT_INVALID) {
                ralloc_free(vsNir);
                if (fsNir) ralloc_free(fsNir);
                if (error) {
                    const uint32_t rawFmt = static_cast<uint32_t>(ad.format);
                    const auto *vt = gm::native::mtl::lookup_mtl_vertex_format(rawFmt);
                    const char *reason = vt
                        ? "not yet lowered in NativeMetal-AMD NmVertexFormat"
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

    if (fsNir && !nm::air::link_fragment_inputs_by_name(vsNirOut.meta, fsNirOut)) {
        ralloc_free(vsNir);
        ralloc_free(fsNir);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"vertex and fragment functions use more than 32 varyings");
        }
        return nil;
    }

    gm::native::mtl::TessPipelineMeta tessMeta{};
    GmGfxCompiledPipeline compiled;
    if (isTessPipeline) {
        gm_native_gpu_profile_t gpuProf{};
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (!core->runner || !core->runner->is_initialized()) {
                ralloc_free(vsNir);
                if (fsNir) ralloc_free(fsNir);
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(2, @"device runner not initialized");
                }
                return nil;
            }
            gpuProf = core->runner->gpu_profile();
        }
        NSError *tessErr = nil;
        compiled = gm::native::mtl::compile_tess_render_pipeline(
            core, rpd, vsNir, fsNir, radInfo, gpuProf, copts, tessMeta, &tessErr);
        ralloc_free(vsNir);
        if (fsNir) {
            ralloc_free(fsNir);
        }
        if (!compiled.ok) {
            if (error) {
                *error = tessErr ?: gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"GFX12 tessellation compile failed: %s",
                                                  compiled.error.c_str()]);
            }
            return nil;
        }
        gm::native::mtl::set_tess_pipeline_meta(self, core, tessMeta);
    } else {
        compiled = gm_mesa_compile_graphics_gfx12(vsNir, fsNir, radInfo, copts);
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
    vsRin.gs_vgpr_comp_cnt = isTessPipeline ? 2u : 1u;
    vsRin.es_vgpr_comp_cnt = isTessPipeline ? 3u : 1u;
    gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
    gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);
    if (isTessPipeline) {
        /* GFX12 SPI_SHADER_PGM_RSRC2_GS.OC_LDS_EN (bit 18) for TES offchip LDS access. */
        vsRegs.rsrc2 |= (1u << 18u);
    }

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
    _gfxPso.spi_shader_idx_format = compiled.io_link.spi_shader_idx_format
                                          ? compiled.io_link.spi_shader_idx_format
                                          : 1u;
    _gfxPso.spi_shader_pos_format = compiled.io_link.spi_shader_pos_format ? compiled.io_link.spi_shader_pos_format : 4u;
    _gfxPso.spi_shader_z_format = compiled.io_link.spi_shader_z_format;
    _gfxPso.spi_shader_col_format = compiled.io_link.spi_shader_col_format;
    _gfxPso.db_shader_control = compiled.io_link.db_shader_control;
    _gfxPso.uses_dual_source_blend = gm_native_gfx_blend_is_dual_source(&_blends[0]);
    _gfxPso.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    _gfxPso.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    _gfxPso.spi_ps_in_control = compiled.io_link.spi_ps_in_control;
    _gfxPso.pa_cl_vs_out_cntl = compiled.io_link.pa_cl_vs_out_cntl;
    _gfxPso.sample_shading = copts.sample_shading;
    _gfxPso.raster_samples = in.sample_count;
    _gfxPso.fs_uses_point_coord = compiled.io_link.fs_uses_point_coord;
    _gfxPso.vs_writes_point_size = compiled.io_link.vs_writes_point_size;
    gm::native::mtl::set_shader_flags(_gfxPso, compiled.io_link);
    _gfxPso.ps_color_fetch_mask = static_cast<uint8_t>(fsObj ? fsNirOut.meta.fb_fetch_mask : 0u);
    _gfxPso.num_ps_inputs = std::min<uint32_t>(compiled.io_link.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < _gfxPso.num_ps_inputs; ++i) {
        _gfxPso.spi_ps_input_cntl[i] = compiled.io_link.ps_input_map[i];
    }
    _gfxPso.vgt_gs_instance_cnt = (1u << 2u);
    _gfxPso.vgt_primitiveid_en = compiled.io_link.vs_exports_prim_id ? 1u : 0u;
    const uint32_t nggWg = compiled.io_link.ngg_max_workgroup_size ? compiled.io_link.ngg_max_workgroup_size : 128u;
    _gfxPso.ge_cntl = (nggWg & 0x1FFu) | (256u << 9u) | (256u << 21u) | (1u << 31u);
    _gfxPso.ge_ngg_subgrp_cntl = 1u;
    _gfxPso.ge_max_output_per_subgroup = 256u;
    const bool culls = !isTessPipeline && compiled.io_link.ngg_culling_enabled;
    if (culls) {
        gm::native::apply_ngg_culling(_gfxPso, compiled.io_link.ngg_max_esverts,
                                      compiled.io_link.ngg_max_gsprims, compiled.io_link.ngg_max_out_verts);
    }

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
    _vsWritableTexMask = vsWritableTexMask;
    _fsWritableTexMask = fsWritableTexMask;

    if (outPayload || (haveRenderCacheKey && core)) {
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
        p.spi_shader_idx_format = _gfxPso.spi_shader_idx_format;
        p.spi_shader_pos_format = _gfxPso.spi_shader_pos_format;
        p.spi_shader_z_format = _gfxPso.spi_shader_z_format;
        p.spi_shader_col_format = _gfxPso.spi_shader_col_format;
        p.spi_ps_input_ena = _gfxPso.spi_ps_input_ena;
        p.spi_ps_input_addr = _gfxPso.spi_ps_input_addr;
        p.spi_ps_in_control = _gfxPso.spi_ps_in_control;
        p.pa_cl_vs_out_cntl = _gfxPso.pa_cl_vs_out_cntl;
        p.ngg_max_workgroup_size = nggWg;
        if (culls) {
            p.ngg_max_esverts = compiled.io_link.ngg_max_esverts;
            p.ngg_max_gsprims = compiled.io_link.ngg_max_gsprims;
            p.ngg_max_out_verts = compiled.io_link.ngg_max_out_verts;
        }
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
            (in.alpha_to_one ? (1u << 9) : 0u) |
            (_gfxPso.geom_writes_memory ? (1u << 10) : 0u) |
            (static_cast<uint32_t>(gm_native_gfx_pack_ps_flags(&_gfxPso)) << 16);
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
        p.db_shader_control = _gfxPso.db_shader_control;
        p.ps_color_fetch_mask = _gfxPso.ps_color_fetch_mask;
        if (haveRenderCacheKey && core) {
            gm::native::IsaCacheEntry newEntry{};
            newEntry.key = renderCacheKey;
            newEntry.gfx_level = cacheEnv.gfx_level;
            newEntry.garnet_abi_version = cacheEnv.garnet_abi_version;
            newEntry.shader_config = p.vs.shader_config;
            gm::native::ba::encode_render_payload(p, newEntry.reflection_bytes);
            core->inMemRenderPsoCache.put(renderCacheKey, newEntry.reflection_bytes);
            if (canSaveDiskCache) {
                std::lock_guard<std::mutex> dcLock(core->diskCacheMutex);
                if (auto *dc = gm::native::mtl::ensure_disk_cache_locked(*core, isWs)) {
                    (void)dc->put(newEntry, nullptr);
                }
            }
            gm::native::mtl::store_prewarm_pso_entry(core, newEntry);
        }
        if (outPayload) {
            *outPayload = std::move(p);
        }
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
    _supportsIcb = [descriptor respondsToSelector:@selector(supportIndirectCommandBuffers)] &&
                   [(MTLRenderPipelineDescriptor *)descriptor supportIndirectCommandBuffers];
    _rasterizationEnabled = ![descriptor respondsToSelector:@selector(isRasterizationEnabled)] ||
                            [(MTLRenderPipelineDescriptor *)descriptor isRasterizationEnabled];
    const NSUInteger reqAmp = [descriptor respondsToSelector:@selector(maxVertexAmplificationCount)]
                                  ? [(MTLRenderPipelineDescriptor *)descriptor maxVertexAmplificationCount]
                                  : 1u;
    _maxVertexAmplificationCount = static_cast<uint32_t>(reqAmp ? reqAmp : 1u);
    if (![self gmApplyArchivePayload:payload
                                core:std::move(core)
                              device:device
                          descriptor:descriptor
                               error:error]) {
        return nil;
    }
    return self;
}

- (BOOL)gmApplyArchivePayload:(const gm::native::ba::ArchiveRenderPayload &)payload
                         core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                       device:(GarnetDevice *)device
                   descriptor:(id)descriptor
                        error:(NSError * _Nullable * _Nullable)error {
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]] ||
        payload.vs.code_dwords.empty() ||
        (payload.has_fragment && payload.fs.code_dwords.empty())) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid render archive payload or descriptor");
        }
        return NO;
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
            return NO;
        }
        if (!core->gfxRunner->upload_shader_isa(
                payload.vs.code_dwords.data(), payload.vs.code_dwords.size(), vsCodeVA, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"archive VS ISA upload failed: %s", err.c_str()]);
            }
            return NO;
        }
        if (payload.has_fragment) {
            if (!core->gfxRunner->upload_shader_isa(
                    payload.fs.code_dwords.data(), payload.fs.code_dwords.size(), fsCodeVA, err)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"archive FS ISA upload failed: %s", err.c_str()]);
                }
                return NO;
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
    for (uint32_t i = 1u; i < gm::native::ba::kMaxColorTargets; ++i) {
        if (gm_native_gfx_blend_factor_is_dual_source(_blends[i].src_rgb) ||
            gm_native_gfx_blend_factor_is_dual_source(_blends[i].dst_rgb) ||
            gm_native_gfx_blend_factor_is_dual_source(_blends[i].src_alpha) ||
            gm_native_gfx_blend_factor_is_dual_source(_blends[i].dst_alpha)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"SRC1 blend factors are only valid on color attachment 0");
            }
            return NO;
        }
    }
    if (gm_native_gfx_blend_is_dual_source(&_blends[0])) {
        for (uint32_t i = 1u; i < gm::native::ba::kMaxColorTargets; ++i) {
            MTLRenderPipelineColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
            if (ca && ca.pixelFormat != MTLPixelFormatInvalid) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        5, @"dual-source blending on color attachment 0 forbids MRT1+");
                }
                return NO;
            }
        }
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
    _gfxPso.spi_shader_idx_format = payload.spi_shader_idx_format ? payload.spi_shader_idx_format : 1u;
    _gfxPso.spi_shader_pos_format = payload.spi_shader_pos_format ? payload.spi_shader_pos_format : 4u;
    _gfxPso.spi_shader_z_format = payload.spi_shader_z_format;
    _gfxPso.spi_shader_col_format = payload.spi_shader_col_format;
    _gfxPso.db_shader_control = payload.db_shader_control;
    _gfxPso.uses_dual_source_blend = gm_native_gfx_blend_is_dual_source(&_blends[0]);
    _gfxPso.spi_ps_input_ena = payload.spi_ps_input_ena;
    _gfxPso.spi_ps_input_addr = payload.spi_ps_input_addr;
    _gfxPso.spi_ps_in_control = payload.spi_ps_in_control;
    _gfxPso.pa_cl_vs_out_cntl = payload.pa_cl_vs_out_cntl;
    _gfxPso.sample_shading = (payload.io_flags & (1u << 7)) != 0u;
    _gfxPso.raster_samples = payload.sample_count;
    _gfxPso.fs_uses_point_coord = (payload.io_flags & (1u << 2)) != 0u;
    _gfxPso.vs_writes_point_size = (payload.io_flags & (1u << 0)) != 0u;
    _gfxPso.geom_writes_memory = (payload.io_flags & (1u << 10)) != 0u;
    gm_native_gfx_unpack_ps_flags(&_gfxPso, static_cast<uint16_t>(payload.io_flags >> 16));
    _gfxPso.ps_color_fetch_mask = payload.ps_color_fetch_mask;
    _gfxPso.num_ps_inputs = std::min<uint32_t>(payload.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < _gfxPso.num_ps_inputs; ++i) {
        _gfxPso.spi_ps_input_cntl[i] = payload.ps_input_map[i];
    }
    _gfxPso.vgt_gs_instance_cnt = (1u << 2u);
    _gfxPso.vgt_primitiveid_en = (payload.io_flags & (1u << 1)) != 0u ? 1u : 0u;
    const uint32_t nggWg = payload.ngg_max_workgroup_size ? payload.ngg_max_workgroup_size : 128u;
    _gfxPso.ge_cntl = (nggWg & 0x1FFu) | (256u << 9u) | (256u << 21u) | (1u << 31u);
    _gfxPso.ge_ngg_subgrp_cntl = 1u;
    _gfxPso.ge_max_output_per_subgroup = 256u;
    gm::native::apply_ngg_culling(_gfxPso, payload.ngg_max_esverts, payload.ngg_max_gsprims,
                                  payload.ngg_max_out_verts);
    gm_native_gfx_bake_pipeline_pm4(&_gfxPso, nullptr, gm_native_pm4_pairs_enabled(), &_bakedPsoPm4);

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
    id archVsObj = rpd.vertexFunction;
    id archFsObj = _rasterizationEnabled ? rpd.fragmentFunction : nil;
    _vsWritableTexMask =
        (archVsObj && [archVsObj isKindOfClass:[GarnetNativeFunction class]])
            ? gm::native::render_detail::extract_writable_tex_mask_for_fn(
                  static_cast<GarnetNativeFunction *>(archVsObj))
            : gm::native::MrtWritableTexMask{};
    _fsWritableTexMask =
        (archFsObj && [archFsObj isKindOfClass:[GarnetNativeFunction class]])
            ? gm::native::render_detail::extract_writable_tex_mask_for_fn(
                  static_cast<GarnetNativeFunction *>(archFsObj))
            : gm::native::MrtWritableTexMask{};

    _core = std::move(core);
    _device = device;
    _label = [rpd.label copy];
    return YES;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup { return 128; }
- (NSUInteger)threadExecutionWidth { return _gfxPso.ps_wave32 ? 32 : 64; }
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore { return _core; }
- (BOOL)supportIndirectCommandBuffers { return _supportsIcb; }
- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState { return _gfxPso; }
- (void)gmSetRasterOp:(uint8_t)op samplesOff:(uint32_t)samplesOff depthStencilWrites:(BOOL)writes {
    _gfxPso.raster_op = op;
    _gfxPso.samples_off = samplesOff;
    _gfxPso.ds_write_disabled = !writes;
    if (op == 0u) return;
    for (auto &b : _blends) b.blend_enable = false;
}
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
- (uint32_t)gmMaxVertexAmplificationCount { return _maxVertexAmplificationCount ? _maxVertexAmplificationCount : 1u; }
- (BOOL)gmAlphaToCoverage { return _alphaToCoverage; }
- (BOOL)gmAlphaToOne { return _alphaToOne; }
- (BOOL)gmFsUsesDiscard { return _fsUsesDiscard; }
- (BOOL)gmFsWritesDepth { return _fsWritesDepth; }
- (const gm::native::MrtWritableTexMask &)gmVsWritableTexMask { return _vsWritableTexMask; }
- (const gm::native::MrtWritableTexMask &)gmFsWritableTexMask { return _fsWritableTexMask; }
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
    NSString *wantName = [fn name];
    if ((!wantEntry || wantEntry.length == 0) && (!wantName || wantName.length == 0)) {
        return nil;
    }
    const std::string wantE = (wantEntry && wantEntry.length > 0) ? std::string(wantEntry.UTF8String) : std::string();
    const std::string wantN = (wantName && wantName.length > 0) ? std::string(wantName.UTF8String) : std::string();
    for (uint32_t i = 0u; i < static_cast<uint32_t>(names.size()); ++i) {
        if ((!wantN.empty() && names[i] == wantN) || (!wantE.empty() && names[i] == wantE)) {
            return [[GarnetNativeFunctionHandle alloc] initWithDevice:_device
                                                                 name:wantName ?: wantEntry
                                                         functionType:fn.functionType
                                                          targetIndex:i
                                                           ownerToken:ownerToken];
        }
    }
    return nil;
}
- (nullable id)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage {
    if (!name.length || (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment)) return nil;
    const auto &names = stage == MTLRenderStageFragment ? _fsLinkedNames : _vsLinkedNames;
    const std::string want(name.UTF8String);
    const auto it = std::find_if(names.begin(), names.end(), [&](const std::string &n) {
        return n == want || nm::air::extract_itanium_base_name(n) == want; /* visible functions are mangled */
    });
    if (it == names.end()) return nil;
    return [[GarnetNativeFunctionHandle alloc] initWithDevice:_device
                                                         name:name
                                                 functionType:MTLFunctionTypeVisible
                                                  targetIndex:static_cast<uint32_t>(it - names.begin())
                                                   ownerToken:static_cast<const void *>(&names)];
}
- (nullable id)newIntersectionFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage {
    if (![descriptor respondsToSelector:@selector(functionCount)] ||
        (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment))
        return nil;
    const auto &names = stage == MTLRenderStageFragment ? _fsLinkedNames : _vsLinkedNames;
    return [[GarnetNativeIntersectionFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, @selector(functionCount))
         targetCount:static_cast<uint32_t>(names.size())
          ownerToken:static_cast<const void *>(&names)
               error:nil];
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
    GarnetNativeVisibleFunctionTable *table = [[GarnetNativeVisibleFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:cnt
         targetCount:static_cast<uint32_t>(names.size())
          ownerToken:ownerToken
               error:nil];
    [table gmSetTargetNames:names];
    return table;
}
- (BOOL)gmRasterizationEnabled { return _rasterizationEnabled; }
- (BOOL)gmFsWritesStencil { return _fsWritesStencil; }

@end
