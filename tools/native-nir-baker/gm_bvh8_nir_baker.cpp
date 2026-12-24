/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_bvh8_nir_baker.cpp - Build-time-only offline baker converting Mesa GFX12
 * BVH8 compute shaders (plus Metal curves/motion shaders and Class A pure-NIR
 * instance transpose) into a zero-SPIR-V GMNIRB1 bundle with strict Wave64
 * (requiredSubgroupSize=64) enforcement, Debug nir_validate_shader() checks,
 * and optional end-to-end ACO GFX12 ISA verification.
 *
 * Isolation invariant: ONLY build-time offline baker tools link Mesa libvtn.a;
 * runtime GarnetMetal never links libvtn or embeds SPIR-V magic bytes.
 */
#include "gm_mesa_aco_bridge.h"
#include "gm_native_nir_bundle.h"
#include "gm_native_rt_bvh8.h"

#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"

extern "C" {
#include "compiler/spirv/spirv_info.h"
#include "garnet_rt_spv_curves.h"
#include "garnet_rt_spv_motion.h"
}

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

/* Exact Mesa BVH8 build flag constants (mirroring src/amd/vulkan/bvh/bvh_defines.h). */
constexpr uint32_t kVkBuildFlagPropagateCullFlags        = 1u << 1;
constexpr uint32_t kVkBuildFlag64BitKeys                 = 1u << 2;
constexpr uint32_t kVkBuildFlagCount                     = 4u;
constexpr uint32_t kRadvBuildFlagBvh8                    = 1u << (kVkBuildFlagCount + 0u);
constexpr uint32_t kRadvBuildFlagUpdateInPlace           = 1u << (kVkBuildFlagCount + 1u);
/* Omit RADV_TEST_BUILD_FLAG_UPDATE_SINGLE_GEOMETRY (bit kVkBuildFlagCount + 4) so
 * bvh8_update reads args.geom_data[] for both single- and multi-geometry BLAS refits. */
constexpr uint32_t kRadvBuildFlagBatchCompressTriangles  = 1u << (kVkBuildFlagCount + 6u);
constexpr uint32_t kRadvBuildFlagBatchCompressRetry      = 1u << (kVkBuildFlagCount + 7u);
constexpr uint32_t kRadvBuildFlagWriteLeafNodeOffsets     = 1u << (kVkBuildFlagCount + 3u);
constexpr uint32_t kRadvBuildFlagPairCompressTriangles    = 1u << (kVkBuildFlagCount + 5u);

/* Exact Mesa radv_accel_struct_header offsets verified against NativeRtBvh8AccelHeader. */
static_assert(offsetof(gm::native::NativeRtBvh8AccelHeader, root_flags) == 4u, "root_flags offset");
static_assert(offsetof(gm::native::NativeRtBvh8AccelHeader, aabb) == 8u, "aabb offset");
static_assert(offsetof(gm::native::NativeRtBvh8AccelHeader, type) == 112u, "type offset");

bool read_spv_file(const std::filesystem::path &path, std::vector<uint32_t> &out_words) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs)
        return false;
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0 || (sz % 4) != 0)
        return false;
    out_words.resize(static_cast<size_t>(sz / 4));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out_words.data()), sz));
}

/* Reject shaders built for the older BVH4 node formats: their box nodes never occur in a GFX12
 * BVH8, so a pass that names one reads garbage. Instance nodes are allowed only where the
 * shader picks the format from the BVH8 build flag. A module without struct names cannot be
 * checked and is rejected too. */
bool check_bvh8_node_formats(const char *file, const std::vector<uint32_t> &words,
                             uint32_t build_flags) {
    constexpr uint32_t kOpName = 5u;
    bool saw_struct_name = false;
    for (size_t i = 5u; i < words.size();) {
        const uint32_t len = words[i] >> 16u;
        if (len == 0u || len > words.size() - i) {
            std::fprintf(stderr, "ERROR: %s: malformed SPIR-V\n", file);
            return false;
        }
        if ((words[i] & 0xFFFFu) == kOpName && len > 2u) {
            const char *str = reinterpret_cast<const char *>(&words[i + 2u]);
            const std::string name(str, strnlen(str, (len - 2u) * 4u));
            saw_struct_name |= name.rfind("vk_ir_", 0) == 0 || name.rfind("radv_accel_", 0) == 0;
            const bool box = name == "radv_bvh_box32_node" || name == "radv_bvh_box16_node";
            const bool inst = name == "radv_bvh_instance_node" &&
                              (build_flags & kRadvBuildFlagBvh8) == 0u;
            if (box || inst) {
                std::fprintf(stderr, "ERROR: %s reads %s, which is not a BVH8 node\n", file,
                             name.c_str());
                return false;
            }
        }
        i += len;
    }
    if (!saw_struct_name)
        std::fprintf(stderr, "ERROR: %s has no struct names; build it with debug names\n", file);
    return saw_struct_name;
}

void init_bvh8_spirv_caps(struct spirv_capabilities &caps) {
    std::memset(&caps, 0, sizeof(caps));
    spirv_capabilities_set(&caps, SpvCapabilityShader, true);
    spirv_capabilities_set(&caps, SpvCapabilityMatrix, true);
    spirv_capabilities_set(&caps, SpvCapabilityFloat16, true);
    spirv_capabilities_set(&caps, SpvCapabilityFloat64, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt8, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt16, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt64, true);
    spirv_capabilities_set(&caps, SpvCapabilityInt64Atomics, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageBuffer8BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityUniformAndStorageBuffer8BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityStorageBuffer16BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityUniformAndStorageBuffer16BitAccess, true);
    spirv_capabilities_set(&caps, SpvCapabilityStoragePushConstant8, true);
    spirv_capabilities_set(&caps, SpvCapabilityStoragePushConstant16, true);
    spirv_capabilities_set(&caps, SpvCapabilityPhysicalStorageBufferAddresses, true);
    spirv_capabilities_set(&caps, SpvCapabilityVulkanMemoryModel, true);
    spirv_capabilities_set(&caps, SpvCapabilityVulkanMemoryModelDeviceScope, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniform, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformVote, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformArithmetic, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformBallot, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformShuffle, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformShuffleRelative, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformClustered, true);
    spirv_capabilities_set(&caps, SpvCapabilityGroupNonUniformQuad, true);
    spirv_capabilities_set(&caps, SpvCapabilityVariablePointers, true);
    spirv_capabilities_set(&caps, SpvCapabilityVariablePointersStorageBuffer, true);
    spirv_capabilities_set(&caps, SpvCapabilityWorkgroupMemoryExplicitLayoutKHR, true);
    spirv_capabilities_set(&caps, SpvCapabilityWorkgroupMemoryExplicitLayout8BitAccessKHR, true);
    spirv_capabilities_set(&caps, SpvCapabilityWorkgroupMemoryExplicitLayout16BitAccessKHR, true);
    spirv_capabilities_set(&caps, SpvCapabilityShaderClockKHR, true);
    spirv_capabilities_set(&caps, SpvCapabilityFloatControls2, true);
    spirv_capabilities_set(&caps, SpvCapabilitySignedZeroInfNanPreserve, true);
    spirv_capabilities_set(&caps, SpvCapabilityRoundingModeRTE, true);
    spirv_capabilities_set(&caps, SpvCapabilityRoundingModeRTZ, true);
    spirv_capabilities_set(&caps, SpvCapabilityDenormPreserve, true);
    spirv_capabilities_set(&caps, SpvCapabilityDenormFlushToZero, true);
}

/* Class A pure nir_builder kernel (zero SPIR-V even at build time):
 * Transposes Metal 4x3 column-major instance descriptors (64B) into GFX12 BVH8
 * 3x4 row-major instance descriptors (64B) via BDA push-constant pointers.
 * Push constants at s[2:3]:
 *   [0..7]   uint64_t src_va
 *   [8..15]  uint64_t dst_va
 *   [16..19] uint32_t instance_count
 */
nir_shader *build_class_a_rt_instance_transpose_nir(const nir_shader_compiler_options *nir_opts) {
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, nir_opts, "rt_instance_transpose");
    b.shader->info.workgroup_size[0] = 64u;
    b.shader->info.workgroup_size[1] = 1u;
    b.shader->info.workgroup_size[2] = 1u;
    b.shader->info.workgroup_size_variable = false;
    b.shader->info.shared_size = 0u;

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32u), 0u);
    nir_def *src_va = nir_load_push_constant(&b, 1u, 64u, nir_imm_int(&b, 0), .base = 0, .range = 24);
    nir_def *dst_va = nir_load_push_constant(&b, 1u, 64u, nir_imm_int(&b, 8), .base = 0, .range = 24);
    nir_def *count  = nir_load_push_constant(&b, 1u, 32u, nir_imm_int(&b, 16), .base = 0, .range = 24);

    nir_push_if(&b, nir_ult(&b, gid, count));
    {
        nir_def *byte_off = nir_imul_imm(&b, nir_u2u64(&b, gid), 64ull);
        nir_def *sbase = nir_iadd(&b, src_va, byte_off);
        nir_def *dbase = nir_iadd(&b, dst_va, byte_off);

        /* Load 4 columns of 3 floats (column-major packed_float4x3 = 48B) */
        nir_def *c0 = nir_load_global(&b, 3u, 32u, sbase, .align_mul = 4);
        nir_def *c1 = nir_load_global(&b, 3u, 32u, nir_iadd_imm(&b, sbase, 12ull), .align_mul = 4);
        nir_def *c2 = nir_load_global(&b, 3u, 32u, nir_iadd_imm(&b, sbase, 24ull), .align_mul = 4);
        nir_def *c3 = nir_load_global(&b, 3u, 32u, nir_iadd_imm(&b, sbase, 36ull), .align_mul = 4);
        nir_def *tail = nir_load_global(&b, 4u, 32u, nir_iadd_imm(&b, sbase, 48ull), .align_mul = 4);

        /* Store 3 rows of 4 floats (row-major 3x4 = 48B) + 16B metadata tail */
        nir_def *r0 = nir_vec4(&b, nir_channel(&b, c0, 0), nir_channel(&b, c1, 0),
                               nir_channel(&b, c2, 0), nir_channel(&b, c3, 0));
        nir_def *r1 = nir_vec4(&b, nir_channel(&b, c0, 1), nir_channel(&b, c1, 1),
                               nir_channel(&b, c2, 1), nir_channel(&b, c3, 1));
        nir_def *r2 = nir_vec4(&b, nir_channel(&b, c0, 2), nir_channel(&b, c1, 2),
                               nir_channel(&b, c2, 2), nir_channel(&b, c3, 2));

        nir_store_global(&b, r0, dbase, .write_mask = 0xFu, .align_mul = 4);
        nir_store_global(&b, r1, nir_iadd_imm(&b, dbase, 16ull), .write_mask = 0xFu, .align_mul = 4);
        nir_store_global(&b, r2, nir_iadd_imm(&b, dbase, 32ull), .write_mask = 0xFu, .align_mul = 4);
        nir_store_global(&b, tail, nir_iadd_imm(&b, dbase, 48ull), .write_mask = 0xFu, .align_mul = 4);
    }
    nir_pop_if(&b, nullptr);

    nir_validate_shader(b.shader, "rt_instance_transpose");
    return b.shader;
}

/* Lower nir_intrinsic_load_push_constant to 64-bit global loads from GFX12 User-SGPR s[2:3],
 * matching gm_native_rt_bvh8_emit_pm4() which places push_args_va in s[2:3]. */
bool lower_push_constants_to_s2_s3_global(nir_shader *nir, struct ac_arg push_va_arg) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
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
                                               intrin->def.bit_size, addr,
                                               .align_mul = 4);
                nir_def_rewrite_uses(&intrin->def, val);
                nir_instr_remove(instr);
                progress = true;
            }
        }
        if (progress)
            nir_progress(true, impl, nir_metadata_control_flow);
    }
    return progress;
}

bool lower_clock_and_misc_for_standalone_aco(nir_shader *nir) {
    bool progress = false;
    nir_foreach_function_impl (impl, nir) {
        nir_builder b = nir_builder_create(impl);
        nir_foreach_block (block, impl) {
            nir_foreach_instr_safe (instr, block) {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
                if (intrin->intrinsic == nir_intrinsic_shader_clock) {
                    b.cursor = nir_before_instr(instr);
                    nir_def *zero = nir_imm_zero(&b, intrin->def.num_components,
                                                 intrin->def.bit_size);
                    nir_def_rewrite_uses(&intrin->def, zero);
                    nir_instr_remove(instr);
                    progress = true;
                }
            }
        }
        if (progress)
            nir_progress(true, impl, nir_metadata_control_flow);
    }
    return progress;
}

bool verify_bundle_through_aco(const gm::native::Gmnirb1Bundle &bundle,
                               const struct radeon_info &rad_info,
                               const nir_shader_compiler_options &nir_opts,
                               uint32_t &out_compiled,
                               uint32_t &out_wave64) {
    out_compiled = 0u;
    out_wave64 = 0u;

    for (const auto &entry : bundle.entries()) {
        std::string derr;
        nir_shader *nir =
            gm_mesa_deserialize_nir(entry.nir_data, entry.nir_size, &nir_opts, derr);
        if (!nir) {
            std::fprintf(stderr, "ERROR: deserialize failed for %s: %s\n",
                         entry.name.c_str(), derr.c_str());
            return false;
        }
        nir_validate_shader(nir, entry.name.c_str());

        /* Standalone compute argument layout matching gm_native_rt_bvh8_emit_pm4:
         *   s[0:1] = stage_table_va
         *   s[2:3] = push_args_va (BDA to push constants, carried in tier2_heap_va slot) */
        gm_gfx12_compute_args gargs = {};
        if (!gm_mesa_build_gfx12_compute_args(nir, &rad_info, /*enable_inline_buffers=*/false,
                                              &gargs)) {
            std::fprintf(stderr, "ERROR: gm_mesa_build_gfx12_compute_args failed for %s\n",
                         entry.name.c_str());
            ralloc_free(nir);
            return false;
        }

        NIR_PASS(_, nir, lower_push_constants_to_s2_s3_global, gargs.tier2_heap_va);
        NIR_PASS(_, nir, lower_clock_and_misc_for_standalone_aco);
        gm_mesa_lower_stage_table_descriptors_ex(nir, &gargs, 0u);
        NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
                 glsl_get_natural_size_align_bytes);
        NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
                 nir_address_format_64bit_global);
        NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
                 nir_address_format_32bit_offset);
        NIR_PASS(_, nir, nir_split_struct_vars,
                 static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp));
        NIR_PASS(_, nir, nir_lower_var_copies);
        NIR_PASS(_, nir, nir_lower_vars_to_ssa);
        NIR_PASS(_, nir, nir_opt_dce);
        nir_validate_shader(nir, entry.name.c_str());

        const bool require_w64 =
            (entry.flags & gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64) != 0u;
        if (require_w64) {
            nir->info.min_subgroup_size = 64u;
            nir->info.max_subgroup_size = 64u;
            nir->info.api_subgroup_size = 64u;
        }

        gm_aco_compute_compile_options copts{};
        copts.family = rad_info.family;
        copts.requires_simdgroup_32 = false;
        copts.gfx12_cs_divergent_wave32 = false;
        copts.gfx12_cs_private_stack_opt = true;
        copts.partial_threadgroups = false;
        copts.enable_inline_buffer_sgprs = false;
        copts.record_asm = false;

        gm_aco_compiled_shader compiled =
            gm_mesa_compile_compute_nir(nir, &rad_info, &gargs.ac, copts);
        ralloc_free(nir);

        if (!compiled.ok || compiled.code.empty()) {
            std::fprintf(stderr, "ERROR: ACO compile failed for %s: %s\n",
                         entry.name.c_str(), compiled.error.c_str());
            return false;
        }
        if (require_w64 && compiled.wave_size != 64u) {
            std::fprintf(stderr, "ERROR: ACO wave_size=%u != 64 for Wave64 shader %s\n",
                         compiled.wave_size, entry.name.c_str());
            return false;
        }
        ++out_compiled;
        if (compiled.wave_size == 64u)
            ++out_wave64;
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string spv_dir;
    std::string out_path;
    std::string mesa_commit = GARNET_MESA_COMMIT;
    bool verify_aco = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--spv-dir") == 0 && i + 1 < argc)
            spv_dir = argv[++i];
        else if (std::strcmp(argv[i], "--out") == 0 && i + 1 < argc)
            out_path = argv[++i];
        else if (std::strcmp(argv[i], "--mesa-commit") == 0 && i + 1 < argc)
            mesa_commit = argv[++i];
        else if (std::strcmp(argv[i], "--verify-aco") == 0)
            verify_aco = true;
    }

    if (spv_dir.empty() || out_path.empty()) {
        std::fprintf(stderr,
                     "Usage: %s --spv-dir <bvh8-spv-dir> --out <bvh8_gfx12.gmnirb1> "
                     "[--mesa-commit <sha>] [--verify-aco]\n",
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

    /* 1. Class A pure nir_builder RT instance transpose (zero SPIR-V even at build time). */
    {
        nir_shader *nir = build_class_a_rt_instance_transpose_nir(&nir_opts);
        std::vector<uint8_t> nir_bytes;
        std::string err;
        const bool ok = gm_mesa_serialize_nir(nir, /*strip=*/true, nir_bytes, err);
        const uint32_t wg[3] = {
            nir->info.workgroup_size[0],
            nir->info.workgroup_size[1],
            nir->info.workgroup_size[2],
        };
        ralloc_free(nir);
        if (!ok) {
            std::fprintf(stderr, "ERROR: serialize rt_instance_transpose failed: %s\n", err.c_str());
            return 1;
        }

        gm::native::Gmnirb1EntryInput in{};
        in.name = gm::native::native_rt_bvh8_pass_entry_name(
            gm::native::NativeRtBvh8Pass::InstanceTranspose);
        in.kind = gm::native::Gmnirb1ShaderKind::ClassA_Mtl4;
        in.variant_key = 0x4256483800000001ull;
        in.workgroup_size[0] = wg[0];
        in.workgroup_size[1] = wg[1];
        in.workgroup_size[2] = wg[2];
        in.flags = gm::native::GMNIRB1_FLAG_NONE;
        in.nir_bytes = std::move(nir_bytes);
        const auto st = builder.add_entry(in);
        if (st != gm::native::Gmnirb1Status::Ok) {
            std::fprintf(stderr, "ERROR: add_entry(%s): %s\n",
                         in.name.c_str(), gm::native::gmnirb1_status_name(st));
            return 1;
        }
    }

    /* 2. Class B Mesa GFX12 BVH8 shaders (compiled with requiredSubgroupSize=64). */
    struct Bvh8ShaderSpec {
        gm::native::NativeRtBvh8Pass pass;
        const char                  *spv_filename;
        uint32_t                     build_flags;
        uint64_t                     variant_key;
    };

    /* Match RADV GFX12 BVH8 build flags. Encode entries are separate because
     * BUILD_FLAGS_ID controls compile-time geometry layout and compression paths. */
    static constexpr Bvh8ShaderSpec kMesaBvh8Specs[] = {
        /* The generic leaf shader: radv_leaf reads the bottom-level root as a BVH4 box node to
         * tighten instance bounds, which is garbage for a BVH8 root. */
        {gm::native::NativeRtBvh8Pass::Leaf, "leaf.spv",
         kVkBuildFlagPropagateCullFlags, 0x101ull},
        {gm::native::NativeRtBvh8Pass::MortonSort32, "morton_sort_32.spv",
         0u, 0x102ull},
        {gm::native::NativeRtBvh8Pass::MortonSort64, "morton_sort_64.spv",
         kVkBuildFlag64BitKeys, 0x103ull},
        {gm::native::NativeRtBvh8Pass::PairTriangles, "pair_triangles.spv",
         0u, 0x104ull},
        {gm::native::NativeRtBvh8Pass::IdPrefixSum, "id_prefix_sum.spv",
         0u, 0x105ull},
        {gm::native::NativeRtBvh8Pass::LbvhMain, "lbvh_main.spv",
         0u, 0x106ull},
        {gm::native::NativeRtBvh8Pass::LbvhGenerateIr, "lbvh_generate_ir.spv",
         kVkBuildFlagPropagateCullFlags, 0x107ull},
        {gm::native::NativeRtBvh8Pass::Ploc, "ploc_internal.spv",
         kVkBuildFlagPropagateCullFlags, 0x108ull},
        {gm::native::NativeRtBvh8Pass::Hploc, "hploc_internal.spv",
         kVkBuildFlagPropagateCullFlags | kVkBuildFlag64BitKeys, 0x109ull},
        {gm::native::NativeRtBvh8Pass::Encode, "encode_gfx12.spv",
         kRadvBuildFlagBatchCompressTriangles, 0x10Aull},
        {gm::native::NativeRtBvh8Pass::EncodeGeneric, "encode_gfx12.spv",
         0u, 0x10Bull},
        {gm::native::NativeRtBvh8Pass::EncodeOffsets, "encode_gfx12.spv",
         kRadvBuildFlagWriteLeafNodeOffsets, 0x10Cull},
        {gm::native::NativeRtBvh8Pass::EncodePair, "encode_gfx12.spv",
         kRadvBuildFlagPairCompressTriangles, 0x10Dull},
        {gm::native::NativeRtBvh8Pass::EncodeCompact, "encode_triangles_gfx12.spv",
         0u, 0x10Eull},
        {gm::native::NativeRtBvh8Pass::EncodeCompactRetry, "encode_triangles_gfx12.spv",
         kRadvBuildFlagBatchCompressRetry, 0x10Full},
        {gm::native::NativeRtBvh8Pass::HeaderInit, "header.spv",
         kRadvBuildFlagBvh8, 0x110ull},
        {gm::native::NativeRtBvh8Pass::Update, "update_gfx12.spv",
         kVkBuildFlagPropagateCullFlags | kRadvBuildFlagUpdateInPlace,
         0x111ull},
        {gm::native::NativeRtBvh8Pass::Copy, "copy.spv",
         kRadvBuildFlagBvh8, 0x112ull},
        {gm::native::NativeRtBvh8Pass::CopyAddrs, "copy_addrs.spv",
         kRadvBuildFlagBvh8, 0x113ull},
    };

    struct spirv_capabilities caps;
    init_bvh8_spirv_caps(caps);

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
    spv_opts.group_non_uniform_subgroup_size = 64u; /* requiredSubgroupSize=64 */
    spv_opts.skip_os_break_in_debug_build = true;

    auto bake_spv_words = [&](gm::native::NativeRtBvh8Pass pass,
                              const uint32_t *words,
                              size_t word_count,
                              uint32_t build_flags,
                              uint64_t variant_key,
                              bool use_mesa_specs) -> bool {
        const char *entry_name = gm::native::native_rt_bvh8_pass_entry_name(pass);
        struct nir_spirv_specialization *spec = nullptr;
        if (use_mesa_specs) {
            const uint32_t spec_vals[7] = {
                64u,                                      /* 0: SUBGROUP_SIZE_ID */
                8u,                                       /* 1: BVH_BOUNDS_OFFSET_ID */
                build_flags,                              /* 2: BUILD_FLAGS_ID */
                4u,                                       /* 3: ROOT_FLAGS_OFFSET_ID */
                gm::native::kNativeRtMortonWorkgroupSize, /* 4: MORTON_SORT_WORKGROUP_SIZE_ID */
                gm::native::kNativeRtMortonKvsPerThread,  /* 5: MORTON_SORT_KVS_PER_THREAD_ID */
                112u,                                     /* 6: AS_TYPE_OFFSET_ID */
            };
            spec = vtn_alloc_specialization(7u);
            for (uint32_t s = 0u; s < 7u; ++s) {
                vtn_add_specialization_entry(spec, s, s, sizeof(uint32_t), &spec_vals[s], true);
            }
        }

        nir_shader *nir = spirv_to_nir(words, word_count, spec, MESA_SHADER_COMPUTE,
                                       "main", &spv_opts, &nir_opts);
        if (spec)
            vtn_free_specialization(spec);
        if (!nir) {
            std::fprintf(stderr, "ERROR: spirv_to_nir failed for %s\n", entry_name);
            return false;
        }

        /* Enforce requiredSubgroupSize=64 and internal=true (allows unaligned dispatch
         * with COMPUTE_NUM_THREAD_X < 64 without ACO assuming EXEC == -1). */
        nir->info.internal = true;
        nir->info.min_subgroup_size = 64u;
        nir->info.max_subgroup_size = 64u;
        nir->info.api_subgroup_size = 64u;
        nir->info.workgroup_size_variable = false;

        /* Standard post-vtn canonicalization: inline GLSL helpers, eliminate copy/push_const
         * derefs, and lower explicit global/shared I/O so runtime only runs ABI lowering + ACO. */
        NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
        NIR_PASS(_, nir, nir_lower_returns);
        NIR_PASS(_, nir, nir_inline_functions);
        NIR_PASS(_, nir, nir_opt_copy_prop);
        NIR_PASS(_, nir, nir_opt_deref);
        nir_foreach_function_safe (func, nir) {
            if (!func->is_entrypoint)
                exec_node_remove(&func->node);
        }
        NIR_PASS(_, nir, nir_lower_global_vars_to_local);
        NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_all);
        NIR_PASS(_, nir, nir_split_struct_vars,
                 static_cast<nir_variable_mode>(nir_var_function_temp | nir_var_shader_temp));
        NIR_PASS(_, nir, nir_lower_var_copies);
        NIR_PASS(_, nir, nir_lower_vars_to_ssa);
        NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
                 nir_address_format_32bit_offset);
        NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
                 nir_address_format_64bit_global);
        NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared,
                 glsl_get_natural_size_align_bytes);
        NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
                 nir_address_format_32bit_offset);
        NIR_PASS(_, nir, nir_lower_system_values);

        /* Canonical Wave64 subgroup lowering (matching Mesa RADV GFX12 subgroup options)
         * so 64-bit shuffles, boolean reduces, and cluster ballots lower cleanly in ACO. */
        nir_lower_subgroups_options sg_opts = {};
        sg_opts.subgroup_size = 64u;
        sg_opts.ballot_bit_size = 64u;
        sg_opts.ballot_components = 1u;
        sg_opts.lower_to_scalar = true;
        sg_opts.lower_subgroup_masks = true;
        sg_opts.lower_relative_shuffle = true;
        sg_opts.lower_shuffle_to_32bit = true;
        sg_opts.lower_vote_bool_eq = true;
        sg_opts.lower_quad_broadcast_dynamic = true;
        sg_opts.lower_shuffle_to_swizzle_amd = true;
        sg_opts.lower_ballot_bit_count_to_mbcnt_amd = true;
        sg_opts.lower_boolean_reduce = true;
        sg_opts.lower_boolean_shuffle = true;
        NIR_PASS(_, nir, nir_lower_subgroups, &sg_opts);
        NIR_PASS(_, nir, nir_lower_memory_model);

        NIR_PASS(_, nir, nir_opt_constant_folding);
        NIR_PASS(_, nir, nir_opt_dce);
        NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_all, nullptr);
        nir_validate_shader(nir, entry_name);

        const uint32_t wg[3] = {
            nir->info.workgroup_size[0],
            nir->info.workgroup_size[1],
            nir->info.workgroup_size[2],
        };
        const uint32_t num_ssbos = nir->info.num_ssbos;

        std::vector<uint8_t> nir_bytes;
        std::string err;
        const bool ser_ok = gm_mesa_serialize_nir(nir, /*strip=*/true, nir_bytes, err);
        ralloc_free(nir);
        if (!ser_ok) {
            std::fprintf(stderr, "ERROR: serialize failed for %s: %s\n", entry_name, err.c_str());
            return false;
        }

        gm::native::Gmnirb1EntryInput in{};
        in.name = entry_name;
        in.kind = gm::native::kGmnirb1KindClassBRtBvh8;
        in.variant_key = variant_key;
        in.workgroup_size[0] = wg[0];
        in.workgroup_size[1] = wg[1];
        in.workgroup_size[2] = wg[2];
        in.flags = gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64;
        in.num_ssbos = num_ssbos;
        in.nir_bytes = std::move(nir_bytes);

        const auto st = builder.add_entry(in);
        if (st != gm::native::Gmnirb1Status::Ok) {
            std::fprintf(stderr, "ERROR: add_entry(%s): %s\n",
                         entry_name, gm::native::gmnirb1_status_name(st));
            return false;
        }
        return true;
    };

    uint32_t mesa_baked = 0u;
    for (const auto &spec : kMesaBvh8Specs) {
        const std::filesystem::path spv_path = std::filesystem::path(spv_dir) / spec.spv_filename;
        std::vector<uint32_t> words;
        if (!read_spv_file(spv_path, words)) {
            std::fprintf(stderr, "ERROR: failed reading %s\n", spv_path.c_str());
            return 1;
        }
        if (!check_bvh8_node_formats(spec.spv_filename, words, spec.build_flags))
            return 1;
        if (!bake_spv_words(spec.pass, words.data(), words.size(),
                            spec.build_flags, spec.variant_key, /*use_mesa_specs=*/true)) {
            return 1;
        }
        ++mesa_baked;
    }

    /* 3. Class B Metal RT Curves & Motion kernels (offline SPIR-V -> zero-SPIR-V serialized NIR). */
    if (!bake_spv_words(gm::native::NativeRtBvh8Pass::CurvesExpand,
                        rdna4rt_spv_curve_build,
                        sizeof(rdna4rt_spv_curve_build) / sizeof(uint32_t),
                        0u, 0x201ull, /*use_mesa_specs=*/false)) {
        return 1;
    }
    if (!bake_spv_words(gm::native::NativeRtBvh8Pass::MotionBlasExpand,
                        rdna4rt_spv_motion_blas_build,
                        sizeof(rdna4rt_spv_motion_blas_build) / sizeof(uint32_t),
                        0u, 0x202ull, /*use_mesa_specs=*/false)) {
        return 1;
    }
    if (!bake_spv_words(gm::native::NativeRtBvh8Pass::MotionTlasExpand,
                        rdna4rt_spv_motion_tlas_build,
                        sizeof(rdna4rt_spv_motion_tlas_build) / sizeof(uint32_t),
                        0u, 0x203ull, /*use_mesa_specs=*/false)) {
        return 1;
    }

    /* 4. Finalize & self-verify GMNIRB1 bundle (strict zero SPIR-V magic). */
    std::vector<uint8_t> bundle_bytes;
    const auto fst = builder.finalize(bundle_bytes);
    if (fst != gm::native::Gmnirb1Status::Ok) {
        std::fprintf(stderr, "ERROR: GMNIRB1 finalize failed: %s\n",
                     gm::native::gmnirb1_status_name(fst));
        return 1;
    }
    if (gm::native::gmnirb1_contains_spirv_magic(bundle_bytes.data(), bundle_bytes.size())) {
        std::fprintf(stderr, "ERROR: output GMNIRB1 bundle contains forbidden SPIR-V magic!\n");
        return 1;
    }

    gm::native::Gmnirb1Bundle self_verify;
    const auto vst = self_verify.load_from_bytes(bundle_bytes, wire_abi_hash);
    if (vst != gm::native::Gmnirb1Status::Ok ||
        self_verify.entries().size() != builder.entry_count()) {
        std::fprintf(stderr, "ERROR: GMNIRB1 self-verify failed: %s\n",
                     gm::native::gmnirb1_status_name(vst));
        return 1;
    }

    /* Verify every single NativeRtBvh8Pass entry resolves cleanly through the runtime selector. */
    for (uint8_t p = 0u; p < static_cast<uint8_t>(gm::native::NativeRtBvh8Pass::Count); ++p) {
        const gm::native::Gmnirb1EntryView *view = nullptr;
        const auto sst = gm::native::native_rt_bvh8_select_bundle_entry(
            self_verify, static_cast<gm::native::NativeRtBvh8Pass>(p), &view);
        if (sst != gm::native::NativeRtBvh8Status::Ok || !view) {
            std::fprintf(stderr, "ERROR: runtime selector failed for pass %u: %s\n",
                         static_cast<unsigned>(p),
                         gm::native::native_rt_bvh8_status_name(sst));
            return 1;
        }
    }

    uint32_t aco_compiled = 0u;
    uint32_t aco_wave64 = 0u;
    if (verify_aco) {
        if (!verify_bundle_through_aco(self_verify, rad_info, nir_opts,
                                       aco_compiled, aco_wave64)) {
            return 1;
        }
    }

    std::filesystem::path out_fs(out_path);
    if (out_fs.has_parent_path())
        std::filesystem::create_directories(out_fs.parent_path());

    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs || !ofs.write(reinterpret_cast<const char *>(bundle_bytes.data()),
                           static_cast<std::streamsize>(bundle_bytes.size()))) {
        std::fprintf(stderr, "ERROR: failed writing %s\n", out_path.c_str());
        return 1;
    }

    std::printf("GMNIRB1_BVH8_BAKE_OK: total_entries=%zu mesa_bvh8=%u curves_motion=3 "
                "class_a=1 bytes=%zu abi=0x%016llx host_struct_abi=0x%016llx commit=%s "
                "spirv_magic=0 debug_nir_validate=%u aco_compiled=%u aco_wave64=%u out=%s\n",
                builder.entry_count(), mesa_baked, bundle_bytes.size(),
                static_cast<unsigned long long>(wire_abi_hash),
                static_cast<unsigned long long>(snap.abi_hash),
                norm_commit.c_str(),
                snap.debug_validation_enabled ? 1u : 0u,
                aco_compiled, aco_wave64, out_path.c_str());
    return 0;
}
