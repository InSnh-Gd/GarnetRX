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
#include "gm_mesa_aco_bridge.h"
#include "gm_native_fsr3_layout.h"
#include "gm_native_nir_bundle.h"

#include "compiler/spirv/nir_spirv.h"
#include "util/format/u_format.h"

extern "C" {
#include "compiler/spirv/spirv_info.h"
#include "garnet_fsr3_reflect.h"
#include "garnet_fsr3_shaders.h"
}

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

                /* Canonical NIR cleanup before serialization */
                NIR_PASS(_, nir, nir_lower_system_values);
                NIR_PASS(_, nir, nir_opt_constant_folding);
                NIR_PASS(_, nir, nir_opt_dce);

                std::vector<uint8_t> nir_bytes;
                std::string err;
                const bool ser_ok = gm_mesa_serialize_nir(nir, /*strip=*/true, nir_bytes, err);
                const uint32_t wg[3] = {
                    nir->info.workgroup_size[0],
                    nir->info.workgroup_size[1],
                    nir->info.workgroup_size[2],
                };
                const uint32_t num_ssbos = nir->info.num_ssbos;
                ralloc_free(nir);

                if (!ser_ok) {
                    std::fprintf(stderr, "ERROR: serialize failed for %s: %s\n", csel.path, err.c_str());
                    return 1;
                }

                std::vector<uint8_t> meta_bytes;
                if (!gm::native::native_fsr3_encode_layout(nir_lay, meta_bytes)) {
                    std::fprintf(stderr, "ERROR: encode GMFL1 failed for %s\n", csel.path);
                    return 1;
                }

                gm::native::Gmnirb1EntryInput nir_in{};
                nir_in.name = nsel.nir_entry_name;
                nir_in.kind = gm::native::Gmnirb1ShaderKind::ClassB_Fx;
                nir_in.variant_key = nsel.variant_key;
                nir_in.workgroup_size[0] = wg[0];
                nir_in.workgroup_size[1] = wg[1];
                nir_in.workgroup_size[2] = wg[2];
                nir_in.flags = csel.required_subgroup_size == 64u
                                   ? gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64
                                   : gm::native::GMNIRB1_FLAG_NONE;
                nir_in.num_ssbos = num_ssbos;
                nir_in.nir_bytes = std::move(nir_bytes);

                auto st = builder.add_entry(nir_in);
                if (st != gm::native::Gmnirb1Status::Ok) {
                    std::fprintf(stderr, "ERROR: add_entry(%s): %s\n",
                                 nir_in.name.c_str(), gm::native::gmnirb1_status_name(st));
                    return 1;
                }

                gm::native::Gmnirb1EntryInput meta_in{};
                meta_in.name = nsel.meta_entry_name;
                meta_in.kind = gm::native::Gmnirb1ShaderKind::ClassB_FxMeta;
                meta_in.variant_key = nsel.variant_key;
                meta_in.workgroup_size[0] = wg[0];
                meta_in.workgroup_size[1] = wg[1];
                meta_in.workgroup_size[2] = wg[2];
                meta_in.flags = nir_in.flags;
                meta_in.nir_bytes = std::move(meta_bytes);

                st = builder.add_entry(meta_in);
                if (st != gm::native::Gmnirb1Status::Ok) {
                    std::fprintf(stderr, "ERROR: add_entry(%s): %s\n",
                                 meta_in.name.c_str(), gm::native::gmnirb1_status_name(st));
                    return 1;
                }
                ++baked_shaders;
            }
        }
    }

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
