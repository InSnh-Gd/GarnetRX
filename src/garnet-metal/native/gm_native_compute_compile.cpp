/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_compile.cpp - AIR/metallib, MLX WMMA, serialized NIR,
 * FSR3/BVH8, and internal meta-kernel compilation for NativeComputeRunner.
 */
#include "gm_native_compute_runner_internal.h"
#include "gm_native_dynlib_pure.h"
#include "gm_native_nir_bundle.h"
#include "gm_nir_meta_compute.h"
#include "nm_air_metadata.h"
#include "nm_air_to_nir.h"
#include "gm_native_air_link.h"
#include "nm_bitcode_reader.h"
#include "nm_mtlb_parser.h"
#include "amd/common/ac_shader_util.h"
#include "gm_native_gpu_profile.h"
#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/darwin/ac_darwin_drm.h"
#ifndef GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H
#include "compiler/glsl_types.h"
#include "compiler/nir/nir_builder.h"
#endif
#endif
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace gm::native {

bool NativeComputeRunner::compile_air_bitcode(const uint8_t *bc_data,
                                              size_t bc_size,
                                              const std::string &entry_name,
                                              const uint32_t local_size[3],
                                              NativeCompiledKernel &out_kernel,
                                              std::string &out_error) {
    return compile_air_bitcode_ex(bc_data, bc_size, entry_name, local_size, false,
                                  out_kernel, out_error);
}

bool NativeComputeRunner::compile_air_bitcode_ex(const uint8_t *bc_data,
                                                 size_t bc_size,
                                                 const std::string &entry_name,
                                                 const uint32_t local_size[3],
                                                 bool partial_threadgroups,
                                                 NativeCompiledKernel &out_kernel,
                                                 std::string &out_error) {
    return compile_air_bitcode_fc(bc_data, bc_size, entry_name, local_size,
                                  partial_threadgroups, {}, out_kernel, out_error);
}

#ifdef HAVE_AMDGPU_DARWIN
static std::shared_ptr<const NativeKernelBindings> kernel_bindings(const nm::air::NmAirReflectionMeta &meta,
                                                                   const gm_aco_compiled_shader &compiled,
                                                                   bool serves_any_grid = false) {
    auto out = std::make_shared<NativeKernelBindings>();
    for (const auto &b : meta.bindings) {
        if (b.desc_set != 0u) continue; /* argument buffer members live in the resource heap */
        if (b.kind == nm::air::NM_AIR_BIND_TEXTURE && b.desc_slot >= nm::air::kNmTexSlotBase &&
            b.desc_slot < nm::air::kNmSamplerSlotBase) {
            out->images.push_back({static_cast<uint8_t>(b.desc_slot - nm::air::kNmTexSlotBase),
                                   static_cast<uint8_t>(b.tex_dim),
                                   static_cast<uint8_t>(b.access ? b.access & 3u : 1u)});
        } else if (b.kind == nm::air::NM_AIR_BIND_SAMPLER && b.desc_slot >= nm::air::kNmSamplerSlotBase &&
                   b.desc_slot < nm::air::kNmInlineSamplerSlotBase) {
            out->sampler_mask |= 1u << (b.desc_slot - nm::air::kNmSamplerSlotBase);
        }
    }
    for (const auto &s : meta.inline_samplers)
        out->inline_samplers.push_back({s.desc_slot - nm::air::kNmInlineSamplerSlotBase,
                                        {s.raw_state[0], s.raw_state[1]}});
    out->threadgroup_offsets = meta.dynamic_threadgroup_table;
    out->stage_input = meta.uses_stage_input;
    out->logs = meta.uses_log; out->rt_uses_multi_level = meta.rt_uses_multi_level;
    out->imageblock_stride = meta.imageblock_stride;
    out->uses_heap = compiled.uses_tier2_heap;
    out->reads_pointers = compiled.reads_memory_pointers;
    out->writes_pointers = compiled.writes_memory_pointers;
    out->uses_buffer_lengths = compiled.uses_buffer_lengths; out->partition_oblivious = compiled.partition_oblivious;
    out->serves_any_grid = serves_any_grid;
    out->copy_buffer_masks_from(compiled, 0);
    return out;
}
#endif

bool NativeComputeRunner::compile_air_bitcode_fc(
    const uint8_t *bc_data,
    size_t bc_size,
    const std::string &entry_name,
    const uint32_t local_size[3],
    bool partial_threadgroups,
    const std::vector<NativeFuncConstBinding> &func_constants,
    NativeCompiledKernel &out_kernel,
    std::string &out_error,
    bool dynamic_workgroup_size,
    NativeShaderUploadDesc *out_upload_desc,
    std::vector<uint32_t> *out_code_dwords,
    const std::vector<std::string> *linked_function_names,
    const std::vector<NativeExternalLinkedTarget> *external_linked_targets,
    bool enable_rt_sidecar,
    const std::unordered_map<std::string, std::vector<std::string>> *linked_function_groups,
    bool fold_indirect_grid,
    bool build_partial_variant,
    std::mutex *upload_mutex) {
    out_kernel = {};
    if (!initialized_) {
        out_error = "runner is not initialized";
        return false;
    }
    if (!bc_data || bc_size == 0) {
        out_error = "empty AIR bitcode buffer";
        return false;
    }

    const uint8_t *raw_bc = nullptr;
    size_t raw_bc_size = 0;
    if (!nm::air::unwrap_bitcode(bc_data, bc_size, raw_bc, raw_bc_size, out_error)) {
        return false;
    }

    auto mod = std::make_shared<nm::air::AirModule>();
    if (!nm::air::parse_air_bitcode(raw_bc, raw_bc_size, *mod, out_error)) {
        return false;
    }
    if (!nm::air::parse_air_metadata(*mod, out_error)) {
        return false;
    }

    const nm::air::AirEntryPointMeta *entry = nullptr;
    for (const auto &ep : mod->entries) {
        if (ep.func_name == entry_name ||
            nm::air::extract_itanium_base_name(ep.func_name) == entry_name) {
            entry = &ep;
            break;
        }
    }
    if (!entry && mod->entries.size() == 1 && entry_name.empty()) {
        entry = &mod->entries[0];
    }
    if (!entry) {
        out_error = "AIR entry point not found: " + entry_name;
        return false;
    }

    nm::air::NmAirCompilerOptions comp_opts =
        gm_mesa_make_amd_air_compiler_options(&impl_->nir_opts);
    comp_opts.max_shared_memory_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;

    nm::air::NmAirLoweringOptions low_opts;
    low_opts.partial_threadgroups = partial_threadgroups;
    low_opts.dynamic_workgroup_size = dynamic_workgroup_size;
    /* Pure-native Stage Binding Table has no Tier-1 argbuf descriptor slots (256+);
     * treat struct-of-pointer arguments as Tier-2 64-bit GPU VA loads (BDA). */
    low_opts.tier2_argbuf = true;
    if (!dynamic_workgroup_size && local_size &&
        local_size[0] > 0 && local_size[1] > 0 && local_size[2] > 0) {
        low_opts.local_size_override[0] = local_size[0];
        low_opts.local_size_override[1] = local_size[1];
        low_opts.local_size_override[2] = local_size[2];
    }
    low_opts.func_constants = lowering_constants(func_constants);
    low_opts.stage_input = stage_input_from_constants(func_constants);
    /* Pure-native always uses the GVFT remap BO ABI for IFT (including 0-slot empty tables). */
    low_opts.rt_ift_use_remap_table = true;
    low_opts.rt_allow_multi_level = true;
    low_opts.rt_max_instancing_levels = 4u;
    if (enable_rt_sidecar) {
        low_opts.rt_enable_sidecar_curves_motion = true;
        low_opts.rt_sidecar_slot = rt::kNativeRtSidecarSlot;
    }
    if (!link_air_functions(mod, linked_function_names, external_linked_targets, linked_function_groups,
                            low_opts, out_error))
        return false;

    nm::air::NmAirNirOutput nir_out = nm::air::lower_air_to_nir(comp_opts, *mod, *entry, low_opts);
    if (nir_out.status != nm::air::NM_AIR_OK || !nir_out.nir) {
        out_error = "lower_air_to_nir failed: " + nir_out.error_detail;
        return false;
    }
    /* A kernel this large takes seconds to compile, and the few instructions that end the grid
     * inside a threadgroup cost nothing in it. Compile it once, for whole and for ragged grids. */
    if (!partial_threadgroups && !dynamic_workgroup_size && !fold_indirect_grid && build_partial_variant &&
        local_size && gm_native_partial_tg_env_enabled(nullptr) && gm_mesa_prefers_one_variant(nir_out.nir)) {
        low_opts.partial_threadgroups = low_opts.serves_any_grid = true;
        nm::air::NmAirNirOutput any_grid = nm::air::lower_air_to_nir(comp_opts, *mod, *entry, low_opts);
        if (any_grid.status == nm::air::NM_AIR_OK && any_grid.nir) {
            ralloc_free(nir_out.nir);
            nir_out = std::move(any_grid);
        } else {
            low_opts.partial_threadgroups = low_opts.serves_any_grid = false;
        }
    }
    nir_shader *nir = nir_out.nir;
    if (nir_out.meta.rt_mlas_levels > 4u) {
        ralloc_free(nir);
        out_error = "RT multi-level instancing depth exceeds GFX12 limit (4)";
        return false;
    }
    /* Leave private-array unrolling, scratch lowering, and idiv strength-reduction to
     * gm_mesa_compile_compute_nir_gfx12 so specialized register tiles avoid scratch spills. */

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = nir_out.meta.requires_simdgroup_32;
    aco_opts.gfx12_cs_divergent_wave32 = true;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.max_workgroup_size = nir_out.meta.max_total_threads_per_threadgroup;
    aco_opts.partial_threadgroups = low_opts.partial_threadgroups;
    aco_opts.serves_any_grid = low_opts.serves_any_grid;
    aco_opts.dynamic_workgroup_size = dynamic_workgroup_size;
    aco_opts.fold_indirect_grid = fold_indirect_grid;
    aco_opts.enable_inline_buffer_sgprs = true;
    aco_opts.rt_opts.allow_multi_level = nir_out.meta.rt_uses_multi_level;
    aco_opts.rt_opts.max_mlas_levels = nir_out.meta.rt_uses_multi_level ? nir_out.meta.rt_mlas_levels : 1u;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);
    if (!compiled.ok) {
        out_error = "gm_mesa_compile_compute_nir_gfx12 failed: " + compiled.error;
        return false;
    }
    if (!gm_native_validate_compiled_wg_size(low_opts.partial_threadgroups, dynamic_workgroup_size,
                                             compiled.uses_grid_tiles, local_size,
                                             compiled.lowered_workgroup_size)) {
        out_error = "partial_threadgroups lowered workgroup_size disagrees with uses_grid_tiles";
        return false;
    }
    const size_t code_bytes = compiled.code.size() * sizeof(uint32_t);
    std::unique_lock<std::mutex> upload_lock;
    if (upload_mutex) upload_lock = std::unique_lock<std::mutex>(*upload_mutex);
    uint64_t code_va = 0ull;
    if (!code_heap_.upload_isa(compiled.code.data(), compiled.code.size(), code_va, out_error)) return false;
    code_icache_dirty_ = true;
    if (upload_lock) upload_lock.unlock();

    const uint32_t user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    gm_native_shader_rsrc_input_t rsrc_in = {};
    rsrc_in.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    rsrc_in.num_shared_vgprs = compiled.config.num_shared_vgprs;
    rsrc_in.float_mode = compiled.config.float_mode;
    rsrc_in.wave_size = compiled.wave_size;
    rsrc_in.num_user_sgprs = user_sgprs;
    rsrc_in.lds_bytes = compiled.config.lds_size;
    rsrc_in.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    rsrc_in.exec_size_bytes = compiled.exec_size;
    const uint32_t tgid_xyz_mask = compiled.tgid_xyz_mask | (compiled.folded_indirect_grid ? 1u : 0u);
    rsrc_in.tidig_comp_cnt = compiled.tidig_comp_cnt;
    rsrc_in.wgp_mode = compiled.config.wgp_mode;
    rsrc_in.tgid_x_en = (tgid_xyz_mask & 0x1u) != 0u;
    rsrc_in.tgid_y_en = (tgid_xyz_mask & 0x2u) != 0u;
    rsrc_in.tgid_z_en = (tgid_xyz_mask & 0x4u) != 0u;
    rsrc_in.tg_size_en = compiled.uses_tg_size_sgpr;

    gm_native_shader_rsrc_regs_t regs = {};
    if (!gm_native_derive_shader_rsrc(&gpu_profile_, &rsrc_in, &regs)) {
        out_error = "gm_native_derive_shader_rsrc failed";
        return false;
    }

    out_kernel.name = entry_name.empty() ? entry->func_name : entry_name;
    out_kernel.code_va = code_va;
    out_kernel.code_size = static_cast<uint32_t>(code_bytes);
    out_kernel.wave_size = compiled.wave_size;
    out_kernel.num_vgprs = rsrc_in.num_vgprs;
    out_kernel.num_sgprs = compiled.config.num_sgprs;
    out_kernel.spilled_vgprs = compiled.config.spilled_vgprs;
    out_kernel.spilled_sgprs = compiled.config.spilled_sgprs;
    out_kernel.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    out_kernel.lds_bytes = compiled.config.lds_size;
    out_kernel.rsrc1 = regs.rsrc1;
    out_kernel.rsrc2 = regs.rsrc2;
    out_kernel.rsrc3 = regs.rsrc3;
    out_kernel.num_user_sgprs = user_sgprs;
    out_kernel.inline_buffer_mask = compiled.inline_buffer_mask;
    out_kernel.uses_simdgroup_32 = nir_out.meta.requires_simdgroup_32;
    out_kernel.uses_grid_tiles = compiled.uses_grid_tiles;
    out_kernel.is_partial_variant = partial_threadgroups;
    out_kernel.folded_indirect_grid = compiled.folded_indirect_grid;
    out_kernel.bindings = kernel_bindings(nir_out.meta, compiled, low_opts.serves_any_grid);
    if (nir_out.meta.mps_conv2d.eligible) {
        const auto &p = nir_out.meta.mps_conv2d;
        out_kernel.mps_conv2d = {p.eligible, p.conv_kind, p.epilogue, p.has_buf23, p.uses_2d_tiles, p.reads_fastdiv_hw, p.reads_in_dims, p.tile_n_shift, p.src_slot, p.wt_slot, p.out_slot, p.bias_slot, p.res_slot, p.buf23_min_bytes};
    }
    out_kernel.disasm = std::move(compiled.disasm);
    if (build_partial_variant && local_size && !partial_threadgroups && !fold_indirect_grid &&
        !gm_native_partial_tg_env_enabled(nullptr)) {
        auto partial = std::make_shared<NativeCompiledKernel>(); std::string partial_error;
        if (!compile_air_bitcode_fc(bc_data, bc_size, entry_name, local_size, true, func_constants,
                                    *partial, partial_error, dynamic_workgroup_size, nullptr, nullptr,
                                    linked_function_names, external_linked_targets, enable_rt_sidecar,
                                    linked_function_groups, false, false, upload_mutex)) {
            out_error = "software partial workgroup variant failed: " + partial_error; return false;
        }
        out_kernel.software_partial_variant = std::move(partial);
    }
    if (out_upload_desc) {
        NativeShaderUploadDesc up{};
        up.name = out_kernel.name;
        up.exec_size_bytes = compiled.exec_size;
        up.wave_size = compiled.wave_size;
        up.num_vgprs = rsrc_in.num_vgprs;
        up.num_sgprs = compiled.config.num_sgprs;
        up.num_shared_vgprs = compiled.config.num_shared_vgprs;
        up.spilled_vgprs = compiled.config.spilled_vgprs;
        up.spilled_sgprs = compiled.config.spilled_sgprs;
        up.float_mode = compiled.config.float_mode;
        up.lds_bytes = compiled.config.lds_size;
        up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
        up.wgp_mode = compiled.config.wgp_mode;
        up.num_user_sgprs = user_sgprs;
        up.inline_buffer_mask = compiled.inline_buffer_mask;
        up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
        up.uses_simdgroup_32 = nir_out.meta.requires_simdgroup_32;
        up.uses_grid_tiles = compiled.uses_grid_tiles;
        up.bindings = out_kernel.bindings;
        *out_upload_desc = std::move(up);
    }
    if (out_code_dwords) {
        *out_code_dwords = compiled.code;
    }
    return true;
}

bool NativeComputeRunner::compile_metallib(const uint8_t *mtlb_data,
                                           size_t mtlb_size,
                                           const std::string &entry_name,
                                           const uint32_t local_size[3],
                                           NativeCompiledKernel &out_kernel,
                                           std::string &out_error) {
    nm::air::MtlbArchive archive;
    if (!nm::air::parse_mtlb(mtlb_data, mtlb_size, true, archive, out_error)) {
        return false;
    }
    const nm::air::MtlbFunctionEntry *fn = archive.find_function(entry_name);
    if (!fn) {
        for (const auto &cand : archive.functions) {
            if (nm::air::extract_itanium_base_name(cand.name) == entry_name) {
                fn = &cand;
                break;
            }
        }
    }
    if (!fn || !fn->has_bitcode || !fn->bitcode_ptr || fn->bitcode_size == 0) {
        out_error = "metallib function missing bitcode: " + entry_name;
        return false;
    }
    return compile_air_bitcode(fn->bitcode_ptr, fn->bitcode_size, entry_name,
                               local_size, out_kernel, out_error);
}

bool NativeComputeRunner::compile_mlx_gemm_wmma_kernel(const NativeMlxWmmaCompileDesc &desc,
                                                       NativeCompiledKernel &out_kernel,
                                                       std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)desc;
    out_error = "compile_mlx_gemm_wmma_kernel requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    nir_shader *nir = nullptr;
    bool need_wave32 = true;
    if (desc.is_mps_conv2d) {
        gm_mps_nhwc_conv2d_wmma_key ckey{desc.mps_split_bf16, desc.mps_conv_path, desc.mps_epilogue};
        nir = gm_meta_build_mps_nhwc_conv2d_wmma_nir(&impl_->nir_opts, ckey);
    } else {
        if (desc.dtype_tag > static_cast<uint8_t>(GM_WMMA_DTYPE_FP32)) { out_error = "invalid MLX WMMA dtype tag"; return false; }
        gm_mlx_wmma_nir_key key{static_cast<gm_wmma_gemm_dtype>(desc.dtype_tag), desc.trans_a, desc.trans_b, desc.aligned_64x64x32, desc.tile_128x128, desc.output_fp32, desc.has_bias, desc.apply_relu, desc.accum_fp16};
        need_wave32 = (key.dtype != GM_WMMA_DTYPE_FP32);
        nir = gm_meta_build_mlx_gemm_wmma_nir(&impl_->nir_opts, key);
    }
    if (!nir) { out_error = "WMMA NIR meta builder returned null"; return false; }

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = need_wave32;
    aco_opts.gfx12_cs_divergent_wave32 = false;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.partial_threadgroups = false;
    aco_opts.enable_inline_buffer_sgprs = true;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);

    if (!compiled.ok) {
        out_error = "MLX WMMA ACO compile failed: " + compiled.error;
        return false;
    }

    NativeShaderUploadDesc up{};
    up.name = desc.name.empty() ? "mlx_gemm_wmma" : desc.name;
    up.code = compiled.code.data();
    up.code_dwords = compiled.code.size();
    up.exec_size_bytes = compiled.exec_size;
    up.wave_size = compiled.wave_size;
    up.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    up.num_sgprs = compiled.config.num_sgprs;
    up.num_shared_vgprs = compiled.config.num_shared_vgprs;
    up.spilled_vgprs = compiled.config.spilled_vgprs;
    up.spilled_sgprs = compiled.config.spilled_sgprs;
    up.float_mode = compiled.config.float_mode;
    up.lds_bytes = compiled.config.lds_size;
    up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    up.wgp_mode = compiled.config.wgp_mode;
    up.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    up.inline_buffer_mask = compiled.inline_buffer_mask;
    up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    up.uses_simdgroup_32 = need_wave32;
    up.uses_grid_tiles = compiled.uses_grid_tiles;
    up.disasm = std::move(compiled.disasm);
    return upload_compiled_shader(up, out_kernel, out_error);
#endif
}

bool NativeComputeRunner::compile_serialized_nir(const uint8_t *nir_bytes,
                                                 size_t nir_size,
                                                 const std::string &name,
                                                 bool require_wave32,
                                                 NativeCompiledKernel &out_kernel,
                                                 std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)nir_bytes; (void)nir_size; (void)name; (void)require_wave32;
    out_error = "compile_serialized_nir requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!nir_bytes || nir_size == 0u) {
        out_error = "empty serialized NIR payload";
        return false;
    }

    nir_shader *nir = gm_mesa_deserialize_nir(nir_bytes, nir_size, &impl_->nir_opts, out_error);
    if (!nir)
        return false;

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = require_wave32 || nir->info.cs.has_cooperative_matrix;
    aco_opts.gfx12_cs_divergent_wave32 = false;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.partial_threadgroups = false;
    aco_opts.enable_inline_buffer_sgprs = true;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);

    if (!compiled.ok) {
        out_error = "gm_mesa_compile_compute_nir_gfx12 failed: " + compiled.error;
        return false;
    }

    const size_t code_bytes = compiled.code.size() * sizeof(uint32_t);
    uint64_t code_va = 0ull;
    if (!code_heap_.upload_isa(compiled.code.data(), compiled.code.size(), code_va, out_error))
        return false;
    code_icache_dirty_ = true;

    const uint32_t user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    gm_native_shader_rsrc_input_t rsrc_in = {};
    rsrc_in.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    rsrc_in.num_shared_vgprs = compiled.config.num_shared_vgprs;
    rsrc_in.float_mode = compiled.config.float_mode;
    rsrc_in.wave_size = compiled.wave_size;
    rsrc_in.num_user_sgprs = user_sgprs;
    rsrc_in.lds_bytes = compiled.config.lds_size;
    rsrc_in.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    rsrc_in.exec_size_bytes = compiled.exec_size;
    rsrc_in.tidig_comp_cnt = 2u;
    rsrc_in.wgp_mode = compiled.config.wgp_mode;
    rsrc_in.tgid_x_en = true;
    rsrc_in.tgid_y_en = true;
    rsrc_in.tgid_z_en = true;
    rsrc_in.tg_size_en = compiled.uses_tg_size_sgpr;

    gm_native_shader_rsrc_regs_t regs = {};
    if (!gm_native_derive_shader_rsrc(&gpu_profile_, &rsrc_in, &regs)) {
        out_error = "gm_native_derive_shader_rsrc failed";
        return false;
    }

    out_kernel.name = name;
    out_kernel.code_va = code_va;
    out_kernel.code_size = static_cast<uint32_t>(code_bytes);
    out_kernel.wave_size = compiled.wave_size;
    out_kernel.num_vgprs = rsrc_in.num_vgprs;
    out_kernel.num_sgprs = compiled.config.num_sgprs;
    out_kernel.spilled_vgprs = compiled.config.spilled_vgprs;
    out_kernel.spilled_sgprs = compiled.config.spilled_sgprs;
    out_kernel.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    out_kernel.lds_bytes = compiled.config.lds_size;
    out_kernel.rsrc1 = regs.rsrc1;
    out_kernel.rsrc2 = regs.rsrc2;
    out_kernel.rsrc3 = regs.rsrc3;
    out_kernel.num_user_sgprs = user_sgprs;
    out_kernel.inline_buffer_mask = compiled.inline_buffer_mask;
    out_kernel.uses_simdgroup_32 = aco_opts.requires_simdgroup_32;
    out_kernel.uses_grid_tiles = compiled.uses_grid_tiles;
    out_kernel.is_partial_variant = false;
    out_kernel.disasm = std::move(compiled.disasm);
    return true;
#endif
}

bool NativeComputeRunner::compile_fsr3_nir(const uint8_t *nir_bytes,
                                           size_t nir_size,
                                           const std::string &name,
                                           uint32_t required_subgroup_size,
                                           NativeCompiledKernel &out_kernel,
                                           std::string &out_error) {
    out_kernel = {};
#ifndef HAVE_AMDGPU_DARWIN
    (void)nir_bytes; (void)nir_size; (void)name; (void)required_subgroup_size;
    out_error = "compile_fsr3_nir requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!nir_bytes || nir_size == 0u) {
        out_error = "empty serialized FSR3 NIR payload";
        return false;
    }

    nir_shader *nir = gm_mesa_deserialize_nir(nir_bytes, nir_size, &impl_->nir_opts, out_error);
    if (!nir)
        return false;

    gm_fsr3_stage_table_map st_map{};
    if (!gm_mesa_lower_fsr3_nir_for_gfx12(nir, st_map, &out_error)) {
        ralloc_free(nir);
        return false;
    }

    gm_aco_compute_compile_options aco_opts;
    aco_opts.family = impl_->rad_info.family;
    aco_opts.requires_simdgroup_32 = (required_subgroup_size == 32u);
    aco_opts.gfx12_cs_divergent_wave32 = false;
    aco_opts.gfx12_cs_private_stack_opt = true;
    aco_opts.partial_threadgroups = false;
    aco_opts.enable_inline_buffer_sgprs = false;
    aco_opts.record_asm = false;
    aco_opts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir_gfx12(nir, &impl_->rad_info, aco_opts);
    ralloc_free(nir);

    if (!compiled.ok) {
        out_error = "FSR3 ACO compile failed: " + compiled.error;
        return false;
    }

    NativeShaderUploadDesc up{};
    up.name = name;
    up.code = compiled.code.data();
    up.code_dwords = compiled.code.size();
    up.exec_size_bytes = compiled.exec_size;
    up.wave_size = compiled.wave_size;
    up.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    up.num_sgprs = compiled.config.num_sgprs;
    up.num_shared_vgprs = compiled.config.num_shared_vgprs;
    up.spilled_vgprs = compiled.config.spilled_vgprs;
    up.spilled_sgprs = compiled.config.spilled_sgprs;
    up.float_mode = compiled.config.float_mode;
    up.lds_bytes = compiled.config.lds_size;
    up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    up.wgp_mode = compiled.config.wgp_mode;
    up.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    up.inline_buffer_mask = compiled.inline_buffer_mask;
    up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    up.uses_simdgroup_32 = aco_opts.requires_simdgroup_32;
    up.uses_grid_tiles = compiled.uses_grid_tiles;
    return upload_compiled_shader(up, out_kernel, out_error);
#endif
}

#if defined(HAVE_AMDGPU_DARWIN) && !defined(GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H)
namespace {

bool bvh8_lower_push_constants_to_s2_s3(nir_shader *nir, struct ac_arg push_va_arg) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        bool fn_progress = false;
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic != nir_intrinsic_load_push_constant)
                    continue;
                b.cursor = nir_before_instr(instr);
                nir_def *base_va = nir_pack_64_2x32(
                    &b, nir_load_scalar_arg_amd(&b, 2u, .base = push_va_arg.arg_index));
                nir_def *off32 = nir_iadd_imm(&b, intrin->src[0].ssa, nir_intrinsic_base(intrin));
                nir_def *addr = nir_iadd(&b, base_va, nir_u2u64(&b, off32));
                nir_def *val = nir_load_global(&b, intrin->def.num_components,
                                               intrin->def.bit_size, addr, .align_mul = 4);
                nir_def_rewrite_uses(&intrin->def, val);
                nir_instr_remove(instr);
                fn_progress = true;
            }
        }
        if (fn_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    return progress;
}

bool bvh8_lower_shader_clock_zero(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        bool fn_progress = false;
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic != nir_intrinsic_shader_clock)
                    continue;
                b.cursor = nir_before_instr(instr);
                nir_def *z = nir_imm_zero(&b, intrin->def.num_components, intrin->def.bit_size);
                nir_def_rewrite_uses(&intrin->def, z);
                nir_instr_remove(instr);
                fn_progress = true;
            }
        }
        if (fn_progress) {
            nir_progress(true, impl, nir_metadata_control_flow);
            progress = true;
        }
    }
    return progress;
}

} // namespace
#endif

bool NativeComputeRunner::compile_bvh8_nir(const uint8_t *nir_bytes,
                                           size_t nir_size,
                                           const std::string &name,
                                           uint32_t entry_flags,
                                           NativeCompiledKernel &out_kernel,
                                           std::string &out_error) {
    out_kernel = {};
#if !defined(HAVE_AMDGPU_DARWIN) || defined(GARNET_RUNNER_SHUTDOWN_STUBS_CORE_H)
    (void)nir_bytes; (void)nir_size; (void)name; (void)entry_flags;
    out_error = "compile_bvh8_nir requires macOS build with HAVE_AMDGPU_DARWIN";
    return false;
#else
    if (!initialized_ || !impl_) {
        out_error = "NativeComputeRunner not initialized";
        return false;
    }
    if (!nir_bytes || nir_size == 0u) {
        out_error = "empty serialized BVH8 NIR payload";
        return false;
    }

    nir_shader *nir = gm_mesa_deserialize_nir(nir_bytes, nir_size, &impl_->nir_opts, out_error);
    if (!nir)
        return false;

    gm_gfx12_compute_args gargs = {};
    if (!gm_mesa_build_gfx12_compute_args(nir, &impl_->rad_info, false, &gargs)) {
        ralloc_free(nir);
        out_error = "gm_mesa_build_gfx12_compute_args failed for " + name;
        return false;
    }

    NIR_PASS(_, nir, bvh8_lower_push_constants_to_s2_s3, gargs.tier2_heap_va);
    NIR_PASS(_, nir, bvh8_lower_shader_clock_zero);
    gm_mesa_lower_stage_table_descriptors_ex(nir, &gargs, 0u);
    NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
             glsl_get_natural_size_align_bytes);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global, nir_address_format_64bit_global);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_split_struct_vars,
             static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp));
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_opt_dce);

    const bool require_w64 = (entry_flags & GMNIRB1_FLAG_REQUIRE_WAVE64) != 0u;
    /* Internal BVH8 passes execute with unaligned COMPUTE_NUM_THREAD_X < 64; preserve partial HW EXEC. */
    nir->info.internal = true;
    if (require_w64) {
        nir->info.min_subgroup_size = 64u;
        nir->info.max_subgroup_size = 64u;
        nir->info.api_subgroup_size = 64u;
    }

    gm_aco_compute_compile_options copts{};
    copts.family = impl_->rad_info.family;
    copts.requires_simdgroup_32 = false;
    copts.gfx12_cs_divergent_wave32 = false;
    copts.gfx12_cs_private_stack_opt = true;
    copts.enable_inline_buffer_sgprs = false;
    copts.record_asm = false;
    copts.record_ir = false;

    gm_aco_compiled_shader compiled =
        gm_mesa_compile_compute_nir(nir, &impl_->rad_info, &gargs.ac, copts);
    ralloc_free(nir);
    if (!compiled.ok) {
        out_error = "BVH8 ACO compile failed for " + name + ": " + compiled.error;
        return false;
    }
    if (require_w64 && compiled.wave_size != 64u) {
        out_error = "expected Wave64 for BVH8 pass " + name;
        return false;
    }

    NativeShaderUploadDesc up{};
    up.name = name;
    up.code = compiled.code.data();
    up.code_dwords = compiled.code.size();
    up.exec_size_bytes = compiled.exec_size;
    up.wave_size = compiled.wave_size;
    up.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    up.num_sgprs = compiled.config.num_sgprs;
    up.num_shared_vgprs = compiled.config.num_shared_vgprs;
    up.spilled_vgprs = compiled.config.spilled_vgprs;
    up.spilled_sgprs = compiled.config.spilled_sgprs;
    up.float_mode = compiled.config.float_mode;
    up.lds_bytes = compiled.config.lds_size;
    up.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    up.wgp_mode = compiled.config.wgp_mode;
    up.num_user_sgprs = gargs.num_user_sgprs ? gargs.num_user_sgprs : 4u;
    up.inline_buffer_mask = 0u;
    up.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    up.uses_simdgroup_32 = false;
    up.uses_grid_tiles = compiled.uses_grid_tiles;
    return upload_compiled_shader(up, out_kernel, out_error);
#endif
}


bool NativeComputeRunner::compile_meta_buffer_copy(NativeCompiledKernel &out_kernel,
                                                   std::string &out_error) {
    out_kernel = {};
    if (!initialized_) { out_error = "runner is not initialized"; return false; }
    gm_meta_compile_options mopts;
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_meta_compile_buffer_copy(impl_->rad_info.family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "gm_meta_compile_buffer_copy failed: " + compiled.error;
        return false;
    }
    NativeShaderUploadDesc udesc;
    udesc.name = "gm_meta_buffer_copy";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = 6u;
    if (!upload_compiled_shader(udesc, out_kernel, out_error)) return false;
    out_kernel.disasm = std::move(compiled.disasm);
    return true;
}

bool NativeComputeRunner::compile_meta_buffer_fill(NativeCompiledKernel &out_kernel,
                                                   std::string &out_error) {
    out_kernel = {};
    if (!initialized_) { out_error = "runner is not initialized"; return false; }
    gm_meta_compile_options mopts;
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled = gm_meta_compile_buffer_fill(impl_->rad_info.family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "gm_meta_compile_buffer_fill failed: " + compiled.error;
        return false;
    }
    NativeShaderUploadDesc udesc;
    udesc.name = "gm_meta_buffer_fill";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = 5u;
    return upload_compiled_shader(udesc, out_kernel, out_error);
}

bool NativeComputeRunner::compile_meta_icb_expand(bool draw, NativeCompiledKernel &out_kernel,
                                                  std::string &out_error) {
    out_kernel = {};
    if (!initialized_) { out_error = "runner is not initialized"; return false; }
    gm_meta_compile_options mopts;
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled =
        draw ? gm_meta_compile_icb_expand_draw(impl_->rad_info.family, mopts)
             : gm_meta_compile_icb_expand_compute(impl_->rad_info.family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "ICB expander compile failed: " + compiled.error;
        return false;
    }
    NativeShaderUploadDesc udesc;
    udesc.name = draw ? "gm_meta_icb_expand_draw" : "gm_meta_icb_expand_compute";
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
    if (!upload_compiled_shader(udesc, out_kernel, out_error)) return false;
    out_kernel.disasm = std::move(compiled.disasm);
    return true;
}


} // namespace gm::native
