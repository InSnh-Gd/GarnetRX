/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_fsr3_nir_baker.cpp - Build-time-only offline baker converting compiled AMD
 * FidelityFX FSR 3.1.6 SPIR-V permutations into a zero-SPIR-V GMNIRB1 bundle
 * (ClassB_Fx serialized NIR + ClassB_FxMeta GMFL1 reflection metadata).
 *
 * Isolation invariant: ONLY this build-time tool links Mesa libvtn.a; runtime
 * GarnetMetal.bundle and gm_nir_baker never link libvtn or parse SPIR-V.
 */
#include "gm_fsr3_slots.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_native_fsr3_layout.h"
#include "gm_native_nir_bundle.h"

#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_format_convert.h"
#include "compiler/spirv/nir_spirv.h"
#include "util/format/u_format.h"

extern "C" {
#include "compiler/spirv/spirv_info.h"
#include "garnet_fsr3_reflect.h"
#include "garnet_fsr3_shaders.h"
}
#include "garnet_spatial_denoise_spv.h"
#include "garnet_temporal_denoise_spv.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

/* Compile-time lock between GMNIRB1 wire ABI constants and Mesa ACO bridge Stage Table ABI. */
static_assert(kGmStageTableGridSizeOffset == gm::native::kGmnirb1Gfx12GridSizeOffset,
              "Stage table grid_size offset drift: bump kGmnirb1Gfx12StageTableAbiVer");
static_assert(kGmStageTableTier2HeapCountOffset == gm::native::kGmnirb1Gfx12Tier2CountOffset,
              "Stage table tier2_count offset drift: bump kGmnirb1Gfx12StageTableAbiVer");
static_assert(kGmStageTableNumWorkgroupsOffset == gm::native::kGmnirb1Gfx12NumWorkgroupsOffset,
              "Stage table num_workgroups offset drift: bump kGmnirb1Gfx12StageTableAbiVer");
static_assert(kGmStageTableLocalSizeOffset == gm::native::kGmnirb1Gfx12LocalSizeOffset,
              "Stage table local_size offset drift: bump kGmnirb1Gfx12StageTableAbiVer");
static_assert(kGmStageTableTotalBytes == gm::native::kGmnirb1Gfx12StageTableBytes,
              "Stage table byte size drift: bump kGmnirb1Gfx12StageTableAbiVer");
static_assert(kGmGfx12MaxUserSgprs == gm::native::kGmnirb1Gfx12MaxUserSgprs,
              "GFX12 max user SGPRs drift: bump kGmnirb1Gfx12StageTableAbiVer");
static_assert(kGmGfx12MaxInlineBuffers == gm::native::kGmnirb1Gfx12MaxInlineBuffers,
              "GFX12 max inline buffers drift: bump kGmnirb1Gfx12StageTableAbiVer");

gm::native::NativeFsr3DescKind map_vk_desc_kind(VkDescriptorType t) {
    switch (t) {
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return gm::native::NativeFsr3DescKind::UniformBuffer;
    case VK_DESCRIPTOR_TYPE_SAMPLER:        return gm::native::NativeFsr3DescKind::Sampler;
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:  return gm::native::NativeFsr3DescKind::SampledImage;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:  return gm::native::NativeFsr3DescKind::StorageImage;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return gm::native::NativeFsr3DescKind::StorageBuffer;
    default:                                return gm::native::NativeFsr3DescKind::Unknown;
    }
}

gm::native::NativeFsr3ImageFormat map_vk_format(VkFormat f) {
    switch (f) {
    case VK_FORMAT_UNDEFINED:          return gm::native::NativeFsr3ImageFormat::Undefined;
    case VK_FORMAT_R32G32B32A32_SFLOAT:return gm::native::NativeFsr3ImageFormat::Rgba32f;
    case VK_FORMAT_R16G16B16A16_SFLOAT:return gm::native::NativeFsr3ImageFormat::Rgba16f;
    case VK_FORMAT_R32_SFLOAT:         return gm::native::NativeFsr3ImageFormat::R32f;
    case VK_FORMAT_R8G8B8A8_UNORM:     return gm::native::NativeFsr3ImageFormat::Rgba8Unorm;
    case VK_FORMAT_R16G16_SFLOAT:      return gm::native::NativeFsr3ImageFormat::Rg16f;
    case VK_FORMAT_R16_SFLOAT:         return gm::native::NativeFsr3ImageFormat::R16f;
    case VK_FORMAT_R8G8_UNORM:         return gm::native::NativeFsr3ImageFormat::Rg8Unorm;
    case VK_FORMAT_R8_UNORM:           return gm::native::NativeFsr3ImageFormat::R8Unorm;
    case VK_FORMAT_R16G16_SINT:        return gm::native::NativeFsr3ImageFormat::Rg16Sint;
    case VK_FORMAT_R32_UINT:           return gm::native::NativeFsr3ImageFormat::R32Uint;
    case VK_FORMAT_R8_UINT:            return gm::native::NativeFsr3ImageFormat::R8Uint;
    default:                           return gm::native::NativeFsr3ImageFormat::Undefined;
    }
}

gm::native::NativeFsr3ImageFormat map_pipe_format(enum pipe_format pf) {
    switch (pf) {
    case PIPE_FORMAT_NONE:               return gm::native::NativeFsr3ImageFormat::Undefined;
    case PIPE_FORMAT_R32G32B32A32_FLOAT: return gm::native::NativeFsr3ImageFormat::Rgba32f;
    case PIPE_FORMAT_R16G16B16A16_FLOAT: return gm::native::NativeFsr3ImageFormat::Rgba16f;
    case PIPE_FORMAT_R32_FLOAT:          return gm::native::NativeFsr3ImageFormat::R32f;
    case PIPE_FORMAT_R8G8B8A8_UNORM:     return gm::native::NativeFsr3ImageFormat::Rgba8Unorm;
    case PIPE_FORMAT_R16G16_FLOAT:       return gm::native::NativeFsr3ImageFormat::Rg16f;
    case PIPE_FORMAT_R16_FLOAT:          return gm::native::NativeFsr3ImageFormat::R16f;
    case PIPE_FORMAT_R8G8_UNORM:         return gm::native::NativeFsr3ImageFormat::Rg8Unorm;
    case PIPE_FORMAT_R8_UNORM:           return gm::native::NativeFsr3ImageFormat::R8Unorm;
    case PIPE_FORMAT_R16G16_SINT:        return gm::native::NativeFsr3ImageFormat::Rg16Sint;
    case PIPE_FORMAT_R32_UINT:           return gm::native::NativeFsr3ImageFormat::R32Uint;
    case PIPE_FORMAT_R8_UINT:            return gm::native::NativeFsr3ImageFormat::R8Uint;
    default:                             return gm::native::NativeFsr3ImageFormat::Undefined;
    }
}

bool reflect_from_nir(const nir_shader *nir,
                      uint32_t required_subgroup_size,
                      gm::native::NativeFsr3Layout &out) {
    out = {};
    if (!nir)
        return false;
    out.local_size[0] = nir->info.workgroup_size[0];
    out.local_size[1] = nir->info.workgroup_size[1];
    out.local_size[2] = nir->info.workgroup_size[2];
    out.required_subgroup_size = required_subgroup_size;

    std::vector<gm::native::NativeFsr3Binding> list;
    nir_foreach_variable_with_modes(var, nir,
                                    nir_var_uniform | nir_var_image | nir_var_mem_ubo | nir_var_mem_ssbo) {
        if (var->data.descriptor_set != 0u)
            return false;
        const struct glsl_type *type = glsl_without_array(var->type);
        gm::native::NativeFsr3Binding b{};
        b.slot = var->data.binding;
        if (var->data.mode == nir_var_mem_ubo) {
            b.kind = gm::native::NativeFsr3DescKind::UniformBuffer;
            b.constant_bytes = glsl_get_explicit_size(type, false);
        } else if (var->data.mode == nir_var_mem_ssbo) {
            b.kind = gm::native::NativeFsr3DescKind::StorageBuffer;
        } else if (glsl_type_is_texture(type)) {
            b.kind = gm::native::NativeFsr3DescKind::SampledImage;
        } else if (glsl_type_is_sampler(type)) {
            b.kind = glsl_get_sampler_dim(type) == GLSL_SAMPLER_DIM_BUF
                         ? gm::native::NativeFsr3DescKind::SampledImage
                         : (glsl_type_is_bare_sampler(type)
                                ? gm::native::NativeFsr3DescKind::Sampler
                                : gm::native::NativeFsr3DescKind::SampledImage);
        } else if (glsl_type_is_image(type)) {
            b.kind = gm::native::NativeFsr3DescKind::StorageImage;
            b.storage_format = map_pipe_format(var->data.image.format);
        } else {
            continue;
        }
        if (var->name) {
            std::snprintf(b.name, sizeof(b.name), "%s", var->name);
        }
        list.push_back(b);
    }

    std::sort(list.begin(), list.end(),
              [](const gm::native::NativeFsr3Binding &a, const gm::native::NativeFsr3Binding &b) {
                  return a.slot < b.slot;
              });
    if (list.size() > gm::native::kNativeFsr3MaxBindings)
        return false;
    out.binding_count = static_cast<uint32_t>(list.size());
    for (size_t i = 0; i < list.size(); ++i)
        out.bindings[i] = list[i];
    return out.local_size[0] > 0u && out.local_size[1] > 0u && out.local_size[2] > 0u;
}

bool convert_spv_layout(const garnet_fsr3_shader_layout &spv_lay,
                        uint32_t required_subgroup_size,
                        gm::native::NativeFsr3Layout &out) {
    out = {};
    out.local_size[0] = spv_lay.local_size[0];
    out.local_size[1] = spv_lay.local_size[1];
    out.local_size[2] = spv_lay.local_size[2];
    out.required_subgroup_size = required_subgroup_size;
    if (spv_lay.binding_count > gm::native::kNativeFsr3MaxBindings)
        return false;
    out.binding_count = spv_lay.binding_count;
    for (uint32_t i = 0; i < spv_lay.binding_count; ++i) {
        auto &d = out.bindings[i];
        const auto &s = spv_lay.bindings[i];
        d.slot = s.slot;
        d.kind = map_vk_desc_kind(s.type);
        d.storage_format = map_vk_format(s.storage_format);
        d.constant_bytes = s.constant_bytes;
        std::snprintf(d.name, sizeof(d.name), "%s", s.name);
        if (d.kind == gm::native::NativeFsr3DescKind::Unknown)
            return false;
    }
    return true;
}

bool read_file_bytes(const std::filesystem::path &p, std::vector<uint8_t> &out) {
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs)
        return false;
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0 || (sz % 4) != 0)
        return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), sz));
}

void init_gfx12_spirv_caps(struct spirv_capabilities &caps) {
    std::memset(&caps, 0, sizeof(caps));
    spirv_capabilities_set(&caps, SpvCapabilityShader, true);
    spirv_capabilities_set(&caps, SpvCapabilityMatrix, true);
    spirv_capabilities_set(&caps, SpvCapabilityFloat16, true);
    spirv_capabilities_set(&caps, SpvCapabilityFloat64, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt16, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt8, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt64, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageBuffer16BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityUniformAndStorageBuffer16BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageBuffer8BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityUniformAndStorageBuffer8BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageImageExtendedFormats, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageImageReadWithoutFormat, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageImageWriteWithoutFormat, true);
    spirv_capabilities_set(&caps, SpvCapabilityImageQuery, true);
    spirv_capabilities_set(&caps, SpvCapabilityDerivativeControl, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniform, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformVote, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformArithmetic, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformBallot, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformShuffle, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformShuffleRelative, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformClustered, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformQuad, true);
    spirv_capabilities_set(&caps, SpvCapabilityVulkanMemoryModel, true);
    spirv_capabilities_set(&caps, SpvCapabilityVulkanMemoryModelDeviceScope, true);
    spirv_capabilities_set(&caps, SpvCapabilityFloatControls2, true);
    spirv_capabilities_set(&caps, SpvCapabilityShaderNonUniform, true);
    spirv_capabilities_set(&caps, SpvCapabilityRuntimeDescriptorArray, true);
    spirv_capabilities_set(&caps, SpvCapabilitySampledImageArrayNonUniformIndexing, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageImageArrayNonUniformIndexing, true);
}

/* The GPU does not bounds-check these reads, so a bad offset would be a page fault. Every
 * constant read must use a declared buffer, a constant offset, and stay inside the buffer. */
bool constant_reads_in_bounds(const nir_shader *source,
                              const gm::native::NativeFsr3Layout &layout,
                              std::string &error) {
    nir_shader *nir = nir_shader_clone(nullptr, source);
    const gm_fsr3_stage_table_map map{};
    if (!gm_mesa_lower_fsr3_nir_for_gfx12(nir, map, &error)) {
        ralloc_free(nir);
        return false;
    }
    nir_foreach_function_impl (impl, nir) {
        nir_foreach_block (block, impl) {
            nir_foreach_instr (instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
                if (load->intrinsic != nir_intrinsic_load_ubo) continue;
                nir_intrinsic_instr *handle = nir_src_as_intrinsic(load->src[0]);
                if (!handle || handle->intrinsic != nir_intrinsic_vulkan_resource_index ||
                    !nir_src_is_const(handle->src[0]) || !nir_src_is_const(load->src[1])) {
                    error = "constant buffer read with a run-time slot or offset";
                    continue;
                }
                const uint64_t slot = nir_src_as_uint(handle->src[0]);
                /* 64-bit, so that an offset near 4 GiB cannot wrap back into range. */
                const uint64_t end = uint64_t(nir_src_as_uint(load->src[1])) +
                                     uint64_t(load->def.num_components) * load->def.bit_size / 8u;
                uint64_t size = 0u;
                for (uint32_t i = 0u; i < layout.binding_count; ++i) {
                    const auto &binding = layout.bindings[i];
                    if (binding.kind == gm::native::NativeFsr3DescKind::UniformBuffer &&
                        gm_fsr3_buffer_slot(binding.slot) == slot)
                        size = binding.constant_bytes;
                }
                if (end > size)
                    error = "constant buffer read ends at byte " + std::to_string(end) + " of " + std::to_string(size);
            }
        }
    }
    ralloc_free(nir);
    return error.empty();
}

bool add_shader(gm::native::Gmnirb1Builder &builder,
                nir_shader *nir,
                const gm::native::NativeFsr3Layout &layout,
                const gm::native::NativeFsr3Selection &sel,
                bool wave64) {
    /* Canonical NIR cleanup before serialization */
    NIR_PASS(_, nir, nir_lower_system_values);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    NIR_PASS(_, nir, nir_opt_dce);

    gm::native::Gmnirb1EntryInput nir_in{};
    gm::native::Gmnirb1EntryInput meta_in{};
    std::string err;
    if (!constant_reads_in_bounds(nir, layout, err)) {
        std::fprintf(stderr, "ERROR: %s: %s\n", sel.nir_entry_name.c_str(), err.c_str());
        return false;
    }
    if (!gm_mesa_serialize_nir(nir, /*strip=*/true, nir_in.nir_bytes, err)) {
        std::fprintf(stderr, "ERROR: serialize failed for %s: %s\n", sel.nir_entry_name.c_str(), err.c_str());
        return false;
    }
    if (!gm::native::native_fsr3_encode_layout(layout, meta_in.nir_bytes)) {
        std::fprintf(stderr, "ERROR: encode GMFL1 failed for %s\n", sel.nir_entry_name.c_str());
        return false;
    }
    nir_in.name = sel.nir_entry_name;
    nir_in.kind = gm::native::Gmnirb1ShaderKind::ClassB_Fx;
    nir_in.num_ssbos = nir->info.num_ssbos;
    meta_in.name = sel.meta_entry_name;
    meta_in.kind = gm::native::Gmnirb1ShaderKind::ClassB_FxMeta;
    for (gm::native::Gmnirb1EntryInput *entry : {&nir_in, &meta_in}) {
        entry->variant_key = sel.variant_key;
        entry->flags = wave64 ? gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64 : gm::native::GMNIRB1_FLAG_NONE;
        for (unsigned axis = 0; axis < 3u; ++axis)
            entry->workgroup_size[axis] = nir->info.workgroup_size[axis];
        const auto st = builder.add_entry(*entry);
        if (st != gm::native::Gmnirb1Status::Ok) {
            std::fprintf(stderr, "ERROR: add_entry(%s): %s\n", entry->name.c_str(),
                         gm::native::gmnirb1_status_name(st));
            return false;
        }
    }
    return true;
}

/* Moves descriptor bindings (indexed by old binding) into the FidelityFX banks. */
void remap_bindings(std::vector<uint32_t> &words, const std::vector<uint32_t> &bindings) {
    for (size_t pc = 5u; pc < words.size();) {
        const uint32_t count = words[pc] >> 16u;
        if (count == 0u || pc + count > words.size())
            return;
        if ((words[pc] & 0xFFFFu) == SpvOpDecorate && count >= 4u && words[pc + 2u] == SpvDecorationBinding &&
            words[pc + 3u] < bindings.size())
            words[pc + 3u] = bindings[words[pc + 3u]];
        pc += count;
    }
}

/* Clear writes one raw texel everywhere, so it serves float and integer images alike.
 * Convert copies t0, optionally encoding to sRGB because image stores never do. */
nir_shader *build_store_kernel(const nir_shader_compiler_options *nir_opts, bool convert) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, convert ? "fx_convert" : "fx_clear");
    b.shader->info.workgroup_size[0] = 8;
    b.shader->info.workgroup_size[1] = 8;
    b.shader->info.workgroup_size[2] = 1;

    struct glsl_struct_field field = {};
    field.type = glsl_uvec4_type();
    field.name = "value";
    field.offset = 0; /* the default is -1, which would read 4 GiB past the buffer */
    const struct glsl_type *ubo_type =
        glsl_interface_type(&field, 1, GLSL_INTERFACE_PACKING_STD140, false, "cbFx");
    nir_variable *ubo = nir_variable_create(b.shader, nir_var_mem_ubo, ubo_type, "cbFx");
    ubo->data.binding = 128;
    nir_variable *image = nir_variable_create(
        b.shader, nir_var_image, glsl_image_type(GLSL_SAMPLER_DIM_2D, false, GLSL_TYPE_FLOAT), "rw_output");
    image->data.binding = 64;
    image->data.image.format = PIPE_FORMAT_NONE;

    nir_def *resource = nir_vulkan_resource_index(
        &b, 1, 32, nir_imm_int(&b, 0), .desc_set = 0, .binding = 128,
        .desc_type = static_cast<nir_descriptor_type>(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
    nir_deref_instr *block = nir_build_deref_cast(
        &b, nir_load_vulkan_descriptor(&b, 2, 32, resource), nir_var_mem_ubo, ubo_type, 0);
    nir_def *value = nir_load_deref(&b, nir_build_deref_struct(&b, block, 0));
    nir_def *pixel = nir_trim_vector(&b, nir_load_global_invocation_id(&b, 32), 2);

    if (convert) {
        nir_variable *input = nir_variable_create(
            b.shader, nir_var_uniform, glsl_texture_type(GLSL_SAMPLER_DIM_2D, false, GLSL_TYPE_FLOAT), "r_input");
        input->data.binding = 0;
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 3);
        tex->op = nir_texop_txf;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->dest_type = nir_type_float32;
        tex->coord_components = 2;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, pixel);
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(&b, 0));
        tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_deref, &nir_build_deref_var(&b, input)->def);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        nir_def *rgb = nir_trim_vector(&b, &tex->def, 3);
        rgb = nir_bcsel(&b, nir_ine_imm(&b, nir_channel(&b, value, 0), 0),
                        nir_format_linear_to_srgb(&b, rgb), rgb);
        value = nir_vec4(&b, nir_channel(&b, rgb, 0), nir_channel(&b, rgb, 1), nir_channel(&b, rgb, 2),
                         nir_channel(&b, &tex->def, 3));
    }
    nir_def *zero = nir_imm_int(&b, 0);
    nir_image_deref_store(&b, &nir_build_deref_var(&b, image)->def,
                          nir_vec4(&b, nir_channel(&b, pixel, 0), nir_channel(&b, pixel, 1), zero, zero),
                          zero, value, zero, .image_dim = GLSL_SAMPLER_DIM_2D, .format = PIPE_FORMAT_NONE,
                          .access = ACCESS_NON_READABLE, .src_type = nir_type_float32);
    return b.shader;
}

bool add_fx_kernels(gm::native::Gmnirb1Builder &builder,
                    const std::string &spv_dir,
                    const struct spirv_to_nir_options &spv_opts,
                    const nir_shader_compiler_options &nir_opts) {
    using gm::native::NativeFxKernel;
    std::vector<uint8_t> ui;
    if (!read_file_bytes(std::filesystem::path(spv_dir) / "garnet/frame-ui.spv", ui)) {
        std::fprintf(stderr, "ERROR: missing garnet/frame-ui.spv in %s\n", spv_dir.c_str());
        return false;
    }
    const auto *ui_words = reinterpret_cast<const uint32_t *>(ui.data());
    struct Source {
        NativeFxKernel kernel;
        const char *entry;
        std::vector<uint32_t> words;
        std::vector<uint32_t> bindings;
    };
    const Source sources[] = {
        {NativeFxKernel::FrameUi, "CS", {ui_words, ui_words + ui.size() / 4u}, {}},
        {NativeFxKernel::SpatialDenoise, "main",
         {garnet_spatial_denoise_spv, garnet_spatial_denoise_spv + garnet_spatial_denoise_spv_bytes / 4u},
         {128u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 64u}},
        {NativeFxKernel::TemporalDenoise, "main",
         {garnet_temporal_denoise_spv, garnet_temporal_denoise_spv + garnet_temporal_denoise_spv_bytes / 4u},
         {128u, 193u, 0u, 1u, 2u, 3u, 4u, 5u, 6u, 64u, 65u}},
        {NativeFxKernel::Clear, nullptr, {}, {}},
        {NativeFxKernel::Convert, nullptr, {}, {}},
    };
    static_assert(std::size(sources) == gm::native::kNativeFxKernelCount, "bake every MetalFX kernel");
    for (const Source &source : sources) {
        gm::native::NativeFsr3Selection sel{};
        gm::native::NativeFsr3Layout layout{};
        nir_shader *nir;
        if (source.entry) {
            std::vector<uint32_t> words = source.words;
            remap_bindings(words, source.bindings);
            nir = spirv_to_nir(words.data(), words.size(), nullptr, MESA_SHADER_COMPUTE, source.entry,
                               &spv_opts, &nir_opts);
        } else {
            nir = build_store_kernel(&nir_opts, source.kernel == NativeFxKernel::Convert);
        }
        const bool ok = nir && gm::native::native_fx_kernel_select(source.kernel, sel) &&
                        reflect_from_nir(nir, 0u, layout) && add_shader(builder, nir, layout, sel, false);
        ralloc_free(nir);
        if (!ok) {
            std::fprintf(stderr, "ERROR: cannot bake MetalFX kernel %u\n", static_cast<unsigned>(source.kernel));
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string spv_dir;
    std::string out_path;
    std::string mesa_commit = GARNET_MESA_COMMIT;
    bool only_half1 = false;
    bool verify_diff = true;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--spv-dir") == 0 && i + 1 < argc)
            spv_dir = argv[++i];
        else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc)
            out_path = argv[++i];
        else if (std::strcmp(argv[i], "--mesa-commit") == 0 && i + 1 < argc)
            mesa_commit = argv[++i];
        else if (std::strcmp(argv[i], "--half1-only") == 0)
            only_half1 = true;
        else if (std::strcmp(argv[i], "--no-diff") == 0)
            verify_diff = false;
    }
    if (spv_dir.empty() || out_path.empty()) {
        std::fprintf(stderr,
                     "Usage: %s --spv-dir <fsr3-shaders> --out <fsr3.gmnirb1> "
                     "[--mesa-commit <sha>] [--half1-only]\n",
                     argv[0]);
        return 2;
    }

    const std::string norm_commit = gm::native::gmnirb1_normalize_mesa_commit(mesa_commit);
    if (norm_commit.empty() || norm_commit == "unknown") {
        std::fprintf(stderr, "ERROR: refusing to bake GMNIRB1 without valid --mesa-commit (got '%s')\n",
                     mesa_commit.c_str());
        return 1;
    }
    const uint64_t wire_abi_hash = gm::native::gmnirb1_compute_wire_abi_hash(norm_commit);
    if (wire_abi_hash == 0u) {
        std::fprintf(stderr, "ERROR: failed to compute GMNIRB1 wire ABI hash for commit '%s'\n",
                     norm_commit.c_str());
        return 1;
    }

    struct radeon_info rad_info = {};
    nir_shader_compiler_options nir_opts = {};
    if (!gm_mesa_init_gfx12_target(CHIP_GFX1200, &rad_info, &nir_opts)) {
        std::fprintf(stderr, "ERROR: gm_mesa_init_gfx12_target failed\n");
        return 1;
    }
    const gm_mesa_abi_snapshot snap = gm_mesa_get_abi_snapshot();
    gm::native::Gmnirb1Builder builder(wire_abi_hash, norm_commit);

    struct spirv_capabilities caps;
    init_gfx12_spirv_caps(caps);

    struct spirv_to_nir_options spv_opts = {};
    spv_opts.environment = NIR_SPIRV_VULKAN;
    spv_opts.capabilities = &caps;
    spv_opts.ubo_addr_format = nir_address_format_32bit_index_offset;
    spv_opts.ssbo_addr_format = nir_address_format_32bit_index_offset;
    spv_opts.phys_ssbo_addr_format = nir_address_format_64bit_global;
    spv_opts.push_const_addr_format = nir_address_format_logical;
    spv_opts.shared_addr_format = nir_address_format_32bit_offset;
    spv_opts.min_ubo_alignment = 16u;
    spv_opts.min_ssbo_alignment = 4u;
    spv_opts.skip_os_break_in_debug_build = true;

    struct EffectSpec {
        garnet_fsr3_effect c_eff;
        gm::native::NativeFsr3Effect n_eff;
        uint32_t max_pass;
        uint32_t max_opt;
        uint32_t half_mask;
    };
    static constexpr EffectSpec kEffects[3] = {
        {GARNET_FSR3_UPSCALER,      gm::native::NativeFsr3Effect::Upscaler,      11u, 256u, 0x80u},
        {GARNET_FSR3_OPTICAL_FLOW,  gm::native::NativeFsr3Effect::OpticalFlow,    7u,   8u, 0x02u},
        {GARNET_FSR3_INTERPOLATION, gm::native::NativeFsr3Effect::Interpolation, 11u,  32u, 0x10u},
    };

    uint32_t baked_shaders = 0u;
    uint32_t diff_checked = 0u;
    uint32_t diff_mismatches = 0u;
    uint32_t missing_files = 0u;

    for (const auto &es : kEffects) {
        for (uint32_t pass = 0; pass < es.max_pass; ++pass) {
            for (uint32_t opt = 0; opt < es.max_opt; ++opt) {
                if (only_half1 && (opt & es.half_mask) == 0u)
                    continue;
                garnet_fsr3_shader_selection csel{};
                if (!garnet_fsr3_select_shader(es.c_eff, pass, opt, &csel))
                    continue;

                const std::filesystem::path fpath = std::filesystem::path(spv_dir) / csel.path;
                if (!std::filesystem::exists(fpath)) {
                    ++missing_files;
                    continue;
                }

                gm::native::NativeFsr3Selection nsel{};
                if (!gm::native::native_fsr3_select(es.n_eff, pass, opt, nsel)) {
                    std::fprintf(stderr, "ERROR: native_fsr3_select failed for %s\n", csel.path);
                    return 1;
                }

                std::vector<uint8_t> spv_bytes;
                if (!read_file_bytes(fpath, spv_bytes)) {
                    std::fprintf(stderr, "ERROR: failed reading %s\n", fpath.c_str());
                    return 1;
                }

                /* Reference SPIR-V reflection (build-time oracle only) */
                gm::native::NativeFsr3Layout ref_lay{};
                if (verify_diff) {
                    garnet_fsr3_shader_layout ref_spv_lay{};
                    if (!garnet_fsr3_reflect(reinterpret_cast<const uint32_t *>(spv_bytes.data()),
                                             spv_bytes.size(), &ref_spv_lay)) {
                        std::fprintf(stderr, "ERROR: garnet_fsr3_reflect failed for %s\n", csel.path);
                        return 1;
                    }
                    if (!convert_spv_layout(ref_spv_lay, csel.required_subgroup_size, ref_lay)) {
                        std::fprintf(stderr, "ERROR: convert_spv_layout failed for %s\n", csel.path);
                        return 1;
                    }
                }

                /* Keep OpticalFlow search pass 4 subgroup-size-agnostic in NIR so
                 * runtime optical_search_wave (32 or 64) never fights baked SubgroupSize folding. */
                const bool dynamic_of_search =
                    (es.n_eff == gm::native::NativeFsr3Effect::OpticalFlow && pass == 4u);
                spv_opts.group_non_uniform_subgroup_size =
                    dynamic_of_search ? 0u : static_cast<uint8_t>(csel.required_subgroup_size);

                nir_shader *nir = spirv_to_nir(
                    reinterpret_cast<const uint32_t *>(spv_bytes.data()),
                    spv_bytes.size() / 4u,
                    nullptr, MESA_SHADER_COMPUTE, "CS",
                    &spv_opts, &nir_opts);
                if (!nir) {
                    std::fprintf(stderr, "ERROR: spirv_to_nir failed for %s\n", csel.path);
                    return 1;
                }

                /* NIR-derived reflection (primary) + differential check against SPIR-V oracle */
                gm::native::NativeFsr3Layout nir_lay{};
                if (!reflect_from_nir(nir, csel.required_subgroup_size, nir_lay)) {
                    std::fprintf(stderr, "ERROR: reflect_from_nir failed for %s\n", csel.path);
                    ralloc_free(nir);
                    return 1;
                }
                if (verify_diff) {
                    bool match = nir_lay.local_size[0] == ref_lay.local_size[0] &&
                                 nir_lay.local_size[1] == ref_lay.local_size[1] &&
                                 nir_lay.local_size[2] == ref_lay.local_size[2] &&
                                 nir_lay.required_subgroup_size == ref_lay.required_subgroup_size &&
                                 nir_lay.binding_count == ref_lay.binding_count;
                    if (match) {
                        for (uint32_t bi = 0; bi < ref_lay.binding_count; ++bi) {
                            const auto &a = nir_lay.bindings[bi];
                            const auto &b = ref_lay.bindings[bi];
                            if (a.slot != b.slot || a.kind != b.kind ||
                                a.storage_format != b.storage_format ||
                                a.constant_bytes != b.constant_bytes ||
                                std::strcmp(a.name, b.name) != 0) {
                                match = false;
                                std::fprintf(stderr,
                                             "DIFF %s [%u]: nir(slot=%u kind=%u fmt=%u cb=%u name=%s) vs ref(slot=%u kind=%u fmt=%u cb=%u name=%s)\n",
                                             csel.path, bi,
                                             a.slot, static_cast<unsigned>(a.kind), static_cast<unsigned>(a.storage_format), a.constant_bytes, a.name,
                                             b.slot, static_cast<unsigned>(b.kind), static_cast<unsigned>(b.storage_format), b.constant_bytes, b.name);
                                break;
                            }
                        }
                    }
                    ++diff_checked;
                    if (!match) {
                        ++diff_mismatches;
                        std::fprintf(stderr, "ERROR: NIR/SPV diff on %s (nir_bc=%u ref_bc=%u)\n",
                                     csel.path, nir_lay.binding_count, ref_lay.binding_count);
                    }
                }

                const bool added = add_shader(builder, nir, nir_lay, nsel, csel.required_subgroup_size == 64u);
                ralloc_free(nir);
                if (!added)
                    return 1;
                ++baked_shaders;
            }
        }
    }

    spv_opts.group_non_uniform_subgroup_size = 0u;
    if (!add_fx_kernels(builder, spv_dir, spv_opts, nir_opts))
        return 1;

    if (baked_shaders == 0u) {
        std::fprintf(stderr, "ERROR: 0 FSR 3.1.6 shaders found in %s\n", spv_dir.c_str());
        return 1;
    }
    if (verify_diff && diff_mismatches != 0u) {
        std::fprintf(stderr, "ERROR: aborting bake with %u NIR-vs-SPIR-V reflection mismatches\n",
                     diff_mismatches);
        return 1;
    }

    std::vector<uint8_t> bundle_bytes;
    const auto fst = builder.finalize(bundle_bytes);
    if (fst != gm::native::Gmnirb1Status::Ok) {
        std::fprintf(stderr, "ERROR: finalize failed: %s\n", gm::native::gmnirb1_status_name(fst));
        return 1;
    }
    if (gm::native::gmnirb1_contains_spirv_magic(bundle_bytes.data(), bundle_bytes.size())) {
        std::fprintf(stderr, "ERROR: output GMNIRB1 bundle contains forbidden SPIR-V magic!\n");
        return 1;
    }
    gm::native::Gmnirb1Bundle self_verify;
    const auto vst = self_verify.load_from_bytes(bundle_bytes, wire_abi_hash);
    if (vst != gm::native::Gmnirb1Status::Ok || self_verify.entries().size() != builder.entry_count()) {
        std::fprintf(stderr, "ERROR: GMNIRB1 self-verify failed: %s\n",
                     gm::native::gmnirb1_status_name(vst));
        return 1;
    }

    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs || !ofs.write(reinterpret_cast<const char *>(bundle_bytes.data()),
                           static_cast<std::streamsize>(bundle_bytes.size()))) {
        std::fprintf(stderr, "ERROR: failed writing %s\n", out_path.c_str());
        return 1;
    }

    std::printf("GMNIRB1_FSR3_BAKE_OK: shaders=%u entries=%zu bytes=%zu abi=0x%016llx "
                "host_struct_abi=0x%016llx commit=%s diff_checked=%u diff_mismatches=%u "
                "missing=%u spirv_magic=0 out=%s\n",
                baked_shaders, builder.entry_count(), bundle_bytes.size(),
                static_cast<unsigned long long>(wire_abi_hash),
                static_cast<unsigned long long>(snap.abi_hash),
                norm_commit.c_str(),
                diff_checked, diff_mismatches, missing_files, out_path.c_str());
    return 0;
}
