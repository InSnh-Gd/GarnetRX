/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m4b_rt_live.cpp - Standalone process-isolated pure-native macOS
 * GFX12 live M4b Hardware Ray Tracing & ACO indirect call (s_swappc_b64) harness
 * directly over Garnet.kext MES 12.1 UMQ (zero m2v, zero Vulkan, zero runtime
 * SPIR-V, zero libvtn).
 *
 * Suites:
 *   1. Real GFX12 BVH8 Build + Single-Level HW LDS Stack Traversal
 *      (bvh8_leaf -> lbvh_main -> lbvh_generate_ir -> encode_gfx12 -> bvh8_header
 *       from zero-SPIR-V bvh8_gfx12.gmnirb1, traced with image_bvh8_intersect_ray +
 *       ds_bvh_stack_push8_pop1_rtn_b32, verified against CPU Moller-Trumbore ref).
 *   2. Multi-Level MLAS Software Stack Traversal
 *      (GM_GFX12_RT_STACK_SW_MLAS, allow_multi_level=true, max_mlas_levels=3,
 *       force_scratch_stack=true, 256B odd-interleaved scratch stride, zero
 *       ds_bvh_stack*, verified against CPU Moller-Trumbore ref).
 *   3. IFT/VFT Dual-Strategy Live Dispatch
 *      - Small table (<= 4 slots): inline switch dispatch (0 s_swappc_b64).
 *      - Large table (16 slots): ACO native indirect call (s_swappc_b64 via 64B
 *        NativeRtFnTableGpuEntry + NativeRtFnWhitelist), verifying every slot
 *        invokes the exact callee VA, plus null/unbound & OOB fail-closed guard.
 *
 * Build/run on macOS against prebuilt Darwin Mesa static libs:
 *   garnet-native-m4b-rt-live --bvh8-bundle /path/to/bvh8_gfx12.gmnirb1
 * Add --compile-only to run full NIR/ACO compile + ISA checks offline without
 * opening the GPU device.
 */
#include "aco_nir_call_attribs.h"
#include "gm_mesa_aco_bridge.h"
#include "native/gm_native_compute_runner.h"
#include "native/gm_native_nir_bundle.h"
#include "native/gm_native_rt_bvh8.h"
#include "native/gm_native_rt_ift.h"

#include "nir_builder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define M4B_CHECK(cond, msg)                                                                    \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL [%s:%d]: %s (%s)\n", __func__, __LINE__, (msg), #cond);  \
            ++g_fail;                                                                           \
            return false;                                                                       \
        }                                                                                       \
    } while (0)

struct Bvh8VkIrHeader {
    int32_t  min_bounds[3];
    int32_t  max_bounds[3];
    uint32_t active_leaf_count;
    uint32_t tmp_active_leaf_count;
    uint32_t ir_internal_node_count;
    uint32_t dispatch_size_y;
    uint32_t dispatch_size_z;
    uint32_t sync_data[8];
    uint32_t dst_node_offset;
    uint32_t dst_leaf_node_offset;
    uint32_t driver_internal[6];
};
static_assert(sizeof(Bvh8VkIrHeader) == 108u, "vk_ir_header size");

struct Bvh8GeomData {
    uint64_t data;
    uint64_t indices;
    uint64_t transform;
    uint32_t geometry_id;
    uint32_t geometry_type;
    uint32_t first_id;
    uint32_t stride;
    uint32_t vertex_format;
    uint32_t index_format;
};
static_assert(sizeof(Bvh8GeomData) == 48u, "vk_bvh_geometry_data size");

struct Bvh8LeafArgs {
    uint64_t     bvh;
    uint64_t     header;
    uint64_t     ids;
    Bvh8GeomData geom_data;
};
static_assert(sizeof(Bvh8LeafArgs) == 72u, "leaf_args size");

struct Bvh8LbvhMainArgs {
    uint64_t bvh;
    uint64_t src_ids;
    uint64_t node_info;
    uint64_t header;
    uint32_t internal_node_base;
    uint32_t pad;
};
static_assert(sizeof(Bvh8LbvhMainArgs) == 40u, "lbvh_main_args size");

struct Bvh8LbvhGenIrArgs {
    uint64_t bvh;
    uint64_t node_info;
    uint64_t header;
    uint32_t internal_node_base;
    uint32_t pad;
};
static_assert(sizeof(Bvh8LbvhGenIrArgs) == 32u, "lbvh_generate_ir_args size");

struct Bvh8Key32IdPair {
    uint32_t id;
    uint32_t key;
};
static_assert(sizeof(Bvh8Key32IdPair) == 8u, "key32_id_pair size");

struct Bvh8EncodeGfx12Args {
    uint64_t intermediate_bvh;
    uint64_t output_base;
    uint64_t header;
    uint32_t output_bvh_offset;
    uint32_t leaf_node_offsets_offset;
    uint32_t leaf_node_count;
    uint32_t geometry_type;
};
static_assert(sizeof(Bvh8EncodeGfx12Args) == 40u, "encode_gfx12_args size");

struct Bvh8EncodeTrianglesGfx12Args {
    uint64_t intermediate_bvh;
    uint64_t output_base;
    uint64_t header;
    uint32_t output_bvh_offset;
    uint32_t leaf_node_offsets_offset;
    uint32_t batches_size;
    uint32_t pad;
};
static_assert(sizeof(Bvh8EncodeTrianglesGfx12Args) == 40u, "encode_triangles_gfx12_args size");

constexpr uint32_t kVkIrTriangleNodeBytes = 68u;
constexpr uint32_t kRadvTriangleEncodeTaskBytes = 68u;
constexpr uint32_t kRadvGfx12BoxNodeBytes = 128u;

struct Bvh8HeaderInitData {
    uint64_t src;
    uint64_t dst;
    uint32_t bvh_offset;
    uint32_t internal_nodes_offset;
    uint32_t primitive_count;
    uint32_t type;
    uint32_t geometry_type;
    uint32_t geometry_count;
    uint32_t leaf_node_offsets_offset;
    uint32_t build_flags;
};
static_assert(sizeof(Bvh8HeaderInitData) == 48u, "radv_header_init_data size");

struct RayInput {
    float    origin[3];
    float    tmin;
    float    dir[3];
    float    tmax;
};
static_assert(sizeof(RayInput) == 32u, "RayInput size");

struct RayOutput {
    uint32_t hit;
    uint32_t prim_id;
    float    t;
    float    u;
    float    v;
    uint32_t pad[3];
};
static_assert(sizeof(RayOutput) == 32u, "RayOutput size");

struct Tri3 {
    float v[3][3];
};

bool cpu_ray_tri(const RayInput &ray, const Tri3 &tri, float &out_t, float &out_u, float &out_v) {
    auto sub = [](const float a[3], const float b[3], float o[3]) {
        o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2];
    };
    auto cross = [](const float a[3], const float b[3], float o[3]) {
        o[0] = a[1]*b[2] - a[2]*b[1];
        o[1] = a[2]*b[0] - a[0]*b[2];
        o[2] = a[0]*b[1] - a[1]*b[0];
    };
    auto dot = [](const float a[3], const float b[3]) {
        return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
    };
    float e1[3], e2[3], h[3], s[3], q[3];
    sub(tri.v[1], tri.v[0], e1);
    sub(tri.v[2], tri.v[0], e2);
    cross(ray.dir, e2, h);
    const float a = dot(e1, h);
    if (std::fabs(a) < 1e-8f)
        return false;
    const float f = 1.0f / a;
    sub(ray.origin, tri.v[0], s);
    const float u = f * dot(s, h);
    if (u < 0.0f || u > 1.0f)
        return false;
    cross(s, e1, q);
    const float v = f * dot(ray.dir, q);
    if (v < 0.0f || u + v > 1.0f)
        return false;
    const float t = f * dot(e2, q);
    if (t < ray.tmin || t > ray.tmax)
        return false;
    out_t = t; out_u = u; out_v = v;
    return true;
}

int32_t to_emulated_float(float f) {
    int32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    return (bits < 0) ? (static_cast<int32_t>(0x80000000u) - bits) : bits;
}

bool lower_push_constants_to_s2_s3(nir_shader *nir, struct ac_arg push_va_arg) {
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
                                               intrin->def.bit_size, addr, .align_mul = 4);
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

bool lower_shader_clock_zero(nir_shader *nir) {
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
                    nir_def *z = nir_imm_zero(&b, intrin->def.num_components, intrin->def.bit_size);
                    nir_def_rewrite_uses(&intrin->def, z);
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

bool has_insn(const std::string &disasm, const char *mnemonic) {
    return disasm.find(mnemonic) != std::string::npos;
}

bool upload_aco_shader(gm::native::NativeComputeRunner &runner,
                       const std::string &name,
                       const gm_aco_compiled_shader &compiled,
                       gm::native::NativeCompiledKernel &out_kernel,
                       std::string &out_error) {
    if (!compiled.ok || compiled.code.empty()) {
        out_error = "ACO compile failed for " + name + ": " + compiled.error;
        return false;
    }
    gm::native::NativeShaderUploadDesc desc{};
    desc.name = name;
    desc.code = compiled.code.data();
    desc.code_dwords = compiled.code.size();
    desc.exec_size_bytes = compiled.exec_size;
    desc.wave_size = compiled.wave_size;
    desc.num_vgprs = compiled.config.num_vgprs;
    desc.num_sgprs = compiled.config.num_sgprs;
    desc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    desc.spilled_vgprs = compiled.config.spilled_vgprs;
    desc.spilled_sgprs = compiled.config.spilled_sgprs;
    desc.float_mode = compiled.config.float_mode;
    desc.lds_bytes = compiled.config.lds_size;
    desc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    desc.wgp_mode = compiled.config.wgp_mode;
    desc.num_user_sgprs = compiled.num_user_sgprs;
    desc.inline_buffer_mask = compiled.inline_buffer_mask;
    desc.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    desc.uses_simdgroup_32 = (compiled.wave_size == 32u);
    desc.uses_grid_tiles = compiled.uses_grid_tiles;
    return runner.upload_compiled_shader(desc, out_kernel, out_error);
}

bool compile_bvh8_entry(const struct radeon_info &rad_info,
                        const gm::native::Gmnirb1EntryView *entry,
                        gm_aco_compiled_shader &out_compiled,
                        std::string &out_error) {
    nir_shader_compiler_options nir_opts = {};
    ac_nir_set_options(&rad_info.compiler_info, false, &nir_opts);

    nir_shader *nir = gm_mesa_deserialize_nir(entry->nir_data, entry->nir_size, &nir_opts, out_error);
    if (!nir)
        return false;

    gm_gfx12_compute_args gargs = {};
    if (!gm_mesa_build_gfx12_compute_args(nir, &rad_info, false, &gargs)) {
        ralloc_free(nir);
        out_error = "gm_mesa_build_gfx12_compute_args failed for " + entry->name;
        return false;
    }

    NIR_PASS(_, nir, lower_push_constants_to_s2_s3, gargs.tier2_heap_va);
    NIR_PASS(_, nir, lower_shader_clock_zero);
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

    const bool require_w64 = (entry->flags & gm::native::GMNIRB1_FLAG_REQUIRE_WAVE64) != 0u;
    /* Internal BVH8 passes may execute with unaligned COMPUTE_NUM_THREAD_X < 64
     * (e.g. leaf, encode_triangles_gfx12, header); preserve partial HW EXEC mask. */
    nir->info.internal = true;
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
    copts.enable_inline_buffer_sgprs = false;
    copts.record_asm = false;

    out_compiled = gm_mesa_compile_compute_nir(nir, &rad_info, &gargs.ac, copts);
    ralloc_free(nir);
    if (!out_compiled.ok) {
        out_error = "ACO compile failed for " + entry->name + ": " + out_compiled.error;
        return false;
    }
    if (require_w64 && out_compiled.wave_size != 64u) {
        out_error = "expected Wave64 for " + entry->name;
        return false;
    }
    out_compiled.num_user_sgprs = gargs.num_user_sgprs;
    out_compiled.inline_buffer_mask = 0u;
    return true;
}

/* Host planner regressions for GFX12 BVH8 build/refit/compact dispatch planning.
 * These run in both --compile-only and live modes (no GPU device required). */
using namespace gm::native;

uint32_t planner_default_wg_x(NativeRtBvh8Pass pass) {
    using P = gm::native::NativeRtBvh8Pass;
    switch (pass) {
    case P::MortonSort32:
    case P::MortonSort64: return gm::native::kNativeRtMortonWorkgroupSize;
    case P::PairTriangles:
    case P::IdPrefixSum: return gm::native::kNativeRtPairTriWorkgroupSize;
    case P::Ploc: return gm::native::kNativeRtPlocWorkgroupSize;
    default: return 64u;
    }
}

bool planner_make_bundle(Gmnirb1Bundle &out, NativeRtBvh8Pass break_pass = NativeRtBvh8Pass::Count,
                         uint32_t break_flags = GMNIRB1_FLAG_NONE, uint32_t break_wg = 0u) {
    const uint64_t kAbi = gmnirb1_compute_wire_abi_hash("m4b-planner-regression");
    Gmnirb1Builder builder(kAbi, "m4b-planner-regression");
    for (uint8_t p = 0u; p < static_cast<uint8_t>(NativeRtBvh8Pass::Count); ++p) {
        const auto pass = static_cast<NativeRtBvh8Pass>(p);
        Gmnirb1EntryInput in{};
        in.name = native_rt_bvh8_pass_entry_name(pass);
        in.kind = native_rt_bvh8_pass_expected_kind(pass);
        in.variant_key = 0x1000ull + p;
        in.workgroup_size[0] = (pass == break_pass && break_wg != 0u) ? break_wg
                                                                      : planner_default_wg_x(pass);
        in.workgroup_size[1] = 1u;
        in.workgroup_size[2] = 1u;
        if (pass == break_pass && break_wg == 0u)
            in.flags = break_flags;
        else
            in.flags = native_rt_bvh8_pass_requires_wave64(pass) ? GMNIRB1_FLAG_REQUIRE_WAVE64
                                                                 : GMNIRB1_FLAG_NONE;
        in.nir_bytes = {0x4Eu, 0x49u, 0x52u, 0x31u, p, 0x12u, 0x34u, 0x56u};
        if (builder.add_entry(in) != Gmnirb1Status::Ok)
            return false;
    }
    std::vector<uint8_t> bytes;
    if (builder.finalize(bytes) != Gmnirb1Status::Ok)
        return false;
    return out.load_from_bytes(std::move(bytes), kAbi) == Gmnirb1Status::Ok;
}

void planner_make_shaders(NativeRtBvh8PassShader out[static_cast<size_t>(NativeRtBvh8Pass::Count)]) {
    for (uint8_t p = 0u; p < static_cast<uint8_t>(NativeRtBvh8Pass::Count); ++p) {
        const auto pass = static_cast<NativeRtBvh8Pass>(p);
        auto &s = out[p];
        s = {};
        s.pass = pass;
        s.code_va = 0x0000000400000000ull + static_cast<uint64_t>(p) * 4096ull;
        s.rsrc1 = 0x002C0041u;
        s.rsrc2 = 0x0000008Cu;
        s.rsrc3 = 0x00000100u;
        s.workgroup_size[0] = planner_default_wg_x(pass);
        s.workgroup_size[1] = 1u;
        s.workgroup_size[2] = 1u;
        s.wave_size = 64u;
        s.elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
        s.lds_bytes = 0u;
        s.valid = true;
    }
}

gm_native_gpu_profile_t planner_gpu_profile() {
    gm_native_gpu_profile_t prof = {};
    gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 4u, 64u);
    return prof;
}

NativeRtBvh8BuildRequest planner_base_blas_req(uint32_t prims, NativeRtBuildMode mode) {
    NativeRtBvh8BuildRequest req{};
    req.level = NativeRtAsLevel::Blas;
    req.mode = mode;
    req.require_va_validation = true;
    req.dst_as_va = 0x0000000100000000ull;
    req.dst_as_capacity = 64ull * 1024ull * 1024ull;
    req.scratch_va = 0x0000000120000000ull;
    req.scratch_capacity = 64ull * 1024ull * 1024ull;
    NativeRtGeometryDesc g{};
    g.kind = NativeRtGeometryKind::Triangles;
    g.primitive_count = prims;
    g.vertex_stride = 12u;
    g.data_va = 0x0000000140000000ull;
    req.geometries.push_back(g);
    return req;
}

struct PlannerPm4Summary {
    bool valid = false;
    uint32_t indirect_total = 0u;
    uint32_t indirect_thread_dims = 0u;
    uint32_t indirect_w64 = 0u;
    uint32_t indirect_partial_tg = 0u;
    uint32_t leaf_full_ok = 0u;
    uint32_t leaf_rem_ok = 0u;
    uint32_t encode_direct_total = 0u;
    uint32_t encode_ordered = 0u;
    uint32_t update_indirect_total = 0u;
    uint32_t update_ordered = 0u;
};

uint32_t planner_pass_index(uint64_t code_va) {
    constexpr uint64_t kCodeBase = 0x0000000400000000ull;
    constexpr uint32_t kNoPass = std::numeric_limits<uint32_t>::max();
    if (code_va < kCodeBase)
        return kNoPass;
    const uint64_t delta = code_va - kCodeBase;
    if ((delta % 4096ull) != 0ull)
        return kNoPass;
    const uint64_t idx = delta / 4096ull;
    return (idx < static_cast<uint64_t>(NativeRtBvh8Pass::Count)) ? static_cast<uint32_t>(idx)
                                                                 : kNoPass;
}

PlannerPm4Summary planner_scan_pm4(const std::vector<uint32_t> &dw) {
    PlannerPm4Summary st{};
    if (dw.empty() || (dw.size() % 8u) != 0u)
        return st;
    uint64_t pgm_lo = 0ull, pgm_hi = 0ull;
    uint32_t threads_x = 0u, start_x = 0u;
    size_t i = 0u;
    while (i < dw.size()) {
        const uint32_t hdr = dw[i];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++i;
            continue;
        }
        const uint32_t type = (hdr >> 30u) & 3u;
        const uint32_t count = ((hdr >> 16u) & 0x3FFFu) + 1u;
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        if (type != GM_NATIVE_PM4_TYPE3 || i + 1u + count > dw.size())
            return st;
        if (op == GM_NATIVE_PM4_OP_SET_SH_REG && count >= 2u) {
            const uint32_t reg = GM_NATIVE_GFX12_SH_REG_BASE + (dw[i + 1u] << 2u);
            const uint32_t nvals = count - 1u;
            if (reg == GM_NATIVE_R_00B830_COMPUTE_PGM_LO && nvals >= 2u) {
                pgm_lo = dw[i + 2u];
                pgm_hi = dw[i + 3u];
            } else if (reg == GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X && nvals >= 1u) {
                threads_x = dw[i + 2u];
            } else if (reg == GM_NATIVE_R_00B810_COMPUTE_START_X && nvals >= 1u) {
                start_x = dw[i + 2u];
            }
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT && count == 4u) {
            const uint64_t code_va = (pgm_hi << 40u) | (pgm_lo << 8u);
            const uint32_t pass_idx = planner_pass_index(code_va);
            const uint32_t x = dw[i + 1u];
            const uint32_t init = dw[i + 4u];
            if (pass_idx == static_cast<uint32_t>(NativeRtBvh8Pass::Leaf)) {
                if (x == 1u && threads_x == 64u && start_x == 0u &&
                    (init & GM_NATIVE_DISP_FORCE_START_AT_000) != 0u &&
                    (init & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u) {
                    st.leaf_full_ok++;
                }
                if (x == 2u && threads_x == 36u && start_x == 1u &&
                    (init & GM_NATIVE_DISP_FORCE_START_AT_000) == 0u &&
                    (init & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u) {
                    st.leaf_rem_ok++;
                }
            }
            if (pass_idx == static_cast<uint32_t>(NativeRtBvh8Pass::Encode) ||
                pass_idx == static_cast<uint32_t>(NativeRtBvh8Pass::EncodeGeneric) ||
                pass_idx == static_cast<uint32_t>(NativeRtBvh8Pass::EncodeOffsets) ||
                pass_idx == static_cast<uint32_t>(NativeRtBvh8Pass::EncodePair)) {
                st.encode_direct_total++;
                if ((init & GM_NATIVE_DISP_ORDER_MODE) == 0u)
                    st.encode_ordered++;
            }
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_INDIRECT && count == 3u) {
            const uint64_t code_va = (pgm_hi << 40u) | (pgm_lo << 8u);
            const uint32_t pass_idx = planner_pass_index(code_va);
            const uint32_t init = dw[i + 3u];
            st.indirect_total++;
            if (init & (1u << 5u))
                st.indirect_thread_dims++;
            if (init & GM_NATIVE_DISP_PARTIAL_TG_EN)
                st.indirect_partial_tg++;
            if ((init & GM_NATIVE_DISP_CS_W32_EN) == 0u)
                st.indirect_w64++;
            if (pass_idx == static_cast<uint32_t>(NativeRtBvh8Pass::Update)) {
                st.update_indirect_total++;
                if ((init & GM_NATIVE_DISP_ORDER_MODE) == 0u)
                    st.update_ordered++;
            }
        }
        i += 1u + count;
    }
    st.valid = (i == dw.size());
    return st;
}

bool run_m4b_planner_regressions() {
    using namespace gm::native;

    /* Seven baked GFX12 BVH8 specialization constants: ABI layout locks + Wave64. */
    M4B_CHECK(sizeof(NativeRtBvh8AccelHeader) == 184u &&
                  offsetof(NativeRtBvh8AccelHeader, aabb) == 8u &&
                  offsetof(NativeRtBvh8AccelHeader, root_flags) == 4u &&
                  offsetof(NativeRtBvh8AccelHeader, type) == 112u &&
                  kNativeRtWave64SubgroupSize == 64u &&
                  kNativeRtMortonWorkgroupSize == 512u &&
                  kNativeRtMortonKvsPerThread == 2u,
              "seven BVH8 specialization constants layout");
    uint32_t class_b_w64 = 0u;
    for (uint8_t p = 0u; p < static_cast<uint8_t>(NativeRtBvh8Pass::Count); ++p) {
        const auto pass = static_cast<NativeRtBvh8Pass>(p);
        if (pass == NativeRtBvh8Pass::InstanceTranspose)
            continue;
        M4B_CHECK(native_rt_bvh8_pass_expected_kind(pass) == kGmnirb1KindClassBRtBvh8 &&
                      native_rt_bvh8_pass_requires_wave64(pass),
                  "Class B BVH8 pass requires Wave64");
        ++class_b_w64;
    }
    M4B_CHECK(class_b_w64 == 22u, "Class B BVH8 pass count");

    Gmnirb1Bundle bundle;
    M4B_CHECK(planner_make_bundle(bundle), "build planner regression bundle");
    const Gmnirb1EntryView *view = nullptr;
    M4B_CHECK(native_rt_bvh8_select_bundle_entry(bundle, NativeRtBvh8Pass::Leaf, &view) ==
                  NativeRtBvh8Status::Ok && view != nullptr,
              "select leaf entry");
    M4B_CHECK(native_rt_bvh8_select_bundle_entry(bundle, NativeRtBvh8Pass::EncodeGeneric, &view) ==
                  NativeRtBvh8Status::Ok && view != nullptr &&
                  view->variant_key == 0x1000ull + static_cast<uint64_t>(NativeRtBvh8Pass::EncodeGeneric),
              "select non-batch Encode variant");
    M4B_CHECK(native_rt_bvh8_select_bundle_entry(bundle, NativeRtBvh8Pass::EncodeOffsets, &view) ==
                  NativeRtBvh8Status::Ok && view != nullptr &&
                  view->variant_key == 0x1000ull + static_cast<uint64_t>(NativeRtBvh8Pass::EncodeOffsets),
              "select leaf-offset Encode variant");
    Gmnirb1Bundle bad_w32, bad_wg;
    M4B_CHECK(planner_make_bundle(bad_w32, NativeRtBvh8Pass::Leaf, GMNIRB1_FLAG_REQUIRE_WAVE32) &&
                  native_rt_bvh8_select_bundle_entry(bad_w32, NativeRtBvh8Pass::Leaf, &view) ==
                      NativeRtBvh8Status::BundleWave64Violation,
              "reject Wave32 Class B leaf entry");
    M4B_CHECK(planner_make_bundle(bad_wg, NativeRtBvh8Pass::Leaf, GMNIRB1_FLAG_REQUIRE_WAVE64, 32u) &&
                  native_rt_bvh8_select_bundle_entry(bad_wg, NativeRtBvh8Pass::Leaf, &view) ==
                      NativeRtBvh8Status::BundleWave64Violation,
              "reject non-Wave64-multiple leaf workgroup");

    /* Instance-bearing builds always use HPLOC + 64-bit Morton keys (RADV parity). */
    {
        NativeRtBvh8BuildRequest req{};
        req.level = NativeRtAsLevel::Tlas;
        req.mode = NativeRtBuildMode::Build;
        req.require_va_validation = true;
        req.dst_as_va = 0x0000000200000000ull;
        req.dst_as_capacity = 64ull * 1024ull * 1024ull;
        req.scratch_va = 0x0000000220000000ull;
        req.scratch_capacity = 64ull * 1024ull * 1024ull;
        req.instances.instance_count = 4u;
        req.instances.format = NativeRtInstanceDescFormat::Default;
        req.instances.stride_bytes = 64u;
        req.instances.instances_va = 0x0000000240000000ull;
        req.instances.blas_table_va = 0x0000000241000000ull;
        req.instances.blas_table_count = 4u;
        NativeRtBvh8DispatchPlan plan{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(req, bundle, plan) == NativeRtBvh8Status::Ok,
                  "TLAS 4-instance plan");
        bool saw_hploc = false, saw_m64 = false, saw_lbvh = false;
        for (const auto &s : plan.steps) {
            saw_hploc |= (s.pass == NativeRtBvh8Pass::Hploc);
            saw_m64 |= (s.pass == NativeRtBvh8Pass::MortonSort64);
            saw_lbvh |= (s.pass == NativeRtBvh8Pass::LbvhMain ||
                         s.pass == NativeRtBvh8Pass::LbvhGenerateIr);
        }
        M4B_CHECK(plan.memory.builder == NativeRtInternalBuilder::Hploc &&
                      plan.memory.u64_morton_keys && saw_hploc && saw_m64 && !saw_lbvh,
                  "TLAS <=4 instances uses HPLOC + MortonSort64");
    }

    /* Instance transpose is only needed for Metal's column-major 4x3 records; row-major
     * 3x4 records already match the GFX12 BVH8 input layout. Motion TLAS expansion still
     * stages its own output but must not be followed by an unnecessary transpose. */
    {
        auto make_tlas = [](NativeRtMatrixLayout layout, bool motion) {
            NativeRtBvh8BuildRequest req{};
            req.level = NativeRtAsLevel::Tlas;
            req.mode = NativeRtBuildMode::Build;
            req.require_va_validation = true;
            req.dst_as_va = 0x0000000200000000ull;
            req.dst_as_capacity = 64ull * 1024ull * 1024ull;
            req.scratch_va = 0x0000000220000000ull;
            req.scratch_capacity = 64ull * 1024ull * 1024ull;
            req.instances.instance_count = 4u;
            req.instances.format = motion ? NativeRtInstanceDescFormat::Motion
                                          : NativeRtInstanceDescFormat::Default;
            req.instances.matrix_layout = layout;
            req.instances.stride_bytes = motion ? 44u : 64u;
            req.instances.has_motion_transforms = motion;
            req.instances.motion_transform_count = motion ? 4u : 0u;
            req.instances.instances_va = 0x0000000240000000ull;
            req.instances.blas_table_va = 0x0000000241000000ull;
            req.instances.blas_table_count = 4u;
            if (motion) {
                req.instances.motion_transforms_va = 0x0000000242000000ull;
                req.sidecar_va = 0x0000000230000000ull;
                req.sidecar_capacity = 16ull * 1024ull * 1024ull;
            }
            return req;
        };
        auto saw_pass = [](const NativeRtBvh8DispatchPlan &plan, NativeRtBvh8Pass pass) {
            for (const auto &s : plan.steps) {
                if (s.pass == pass)
                    return true;
            }
            return false;
        };

        NativeRtBvh8DispatchPlan col{}, row{}, row_motion{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(
                      make_tlas(NativeRtMatrixLayout::ColumnMajor, false), bundle, col) ==
                      NativeRtBvh8Status::Ok &&
                      native_rt_bvh8_build_dispatch_plan(
                          make_tlas(NativeRtMatrixLayout::RowMajor, false), bundle, row) ==
                          NativeRtBvh8Status::Ok &&
                      native_rt_bvh8_build_dispatch_plan(
                          make_tlas(NativeRtMatrixLayout::RowMajor, true), bundle, row_motion) ==
                          NativeRtBvh8Status::Ok,
                  "TLAS matrix-layout plans");
        M4B_CHECK(col.memory.needs_instance_transpose &&
                      saw_pass(col, NativeRtBvh8Pass::InstanceTranspose) &&
                      col.memory.scratch_instance_staging_offset != 0ull &&
                      !row.memory.needs_instance_transpose &&
                      !saw_pass(row, NativeRtBvh8Pass::InstanceTranspose) &&
                      row.memory.scratch_instance_staging_offset == 0ull,
                  "RowMajor skips InstanceTranspose");
        M4B_CHECK(row_motion.memory.needs_motion_expansion &&
                      saw_pass(row_motion, NativeRtBvh8Pass::MotionTlasExpand) &&
                      !row_motion.memory.needs_instance_transpose &&
                      !saw_pass(row_motion, NativeRtBvh8Pass::InstanceTranspose) &&
                      row_motion.memory.scratch_instance_staging_offset != 0ull,
                  "RowMajor motion TLAS expands without transpose");
    }

    /* Non-multiple-of-64 leaf dispatch: exact invocation count, continuation START_X,
     * one-thread header init, and USE_THREAD_DIMENSIONS on indirect passes. */
    NativeRtBvh8PassShader shaders[static_cast<size_t>(NativeRtBvh8Pass::Count)];
    planner_make_shaders(shaders);
    const gm_native_gpu_profile_t prof = planner_gpu_profile();
    {
        NativeRtBvh8BuildRequest req = planner_base_blas_req(100u, NativeRtBuildMode::Build);
        NativeRtBvh8DispatchPlan plan{};
        NativeRtBvh8Pm4Result pm4{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(req, bundle, plan) == NativeRtBvh8Status::Ok &&
                      native_rt_bvh8_emit_pm4(prof, plan, shaders, 0x0000000160000000ull,
                                              0x0000000170000000ull, pm4) == NativeRtBvh8Status::Ok,
                  "BLAS 100-triangle plan + PM4 emit");
        uint64_t leaf_threads = 0u, header_threads = 0u;
        for (const auto &s : plan.steps) {
            const uint64_t launched = static_cast<uint64_t>(s.workgroup_size[0]) *
                                      s.workgroup_size[1] * s.workgroup_size[2] *
                                      s.groups[0] * s.groups[1] * s.groups[2];
            if (s.pass == NativeRtBvh8Pass::Leaf)
                leaf_threads += launched;
            if (s.pass == NativeRtBvh8Pass::HeaderInit)
                header_threads += launched;
        }
        M4B_CHECK(leaf_threads == 100u, "Leaf exact invocation count");
        M4B_CHECK(header_threads == 1u, "HeaderInit exact single invocation");
        const PlannerPm4Summary scan = planner_scan_pm4(pm4.dwords);
        M4B_CHECK(scan.valid && scan.leaf_full_ok == 1u && scan.leaf_rem_ok == 1u,
                  "Leaf full + START_X remainder encoding");
        M4B_CHECK(scan.indirect_total == 2u && scan.indirect_thread_dims == 2u &&
                      scan.indirect_w64 == 2u && scan.indirect_partial_tg == 0u,
                  "batch compress indirect USE_THREAD_DIMENSIONS");
        M4B_CHECK(scan.encode_direct_total == 1u && scan.encode_ordered == 1u,
                  "Encode dispatch clears ORDER_MODE (RADV ordered)");
    }

    {
        NativeRtBvh8BuildRequest req = planner_base_blas_req(100u, NativeRtBuildMode::Refit);
        req.usage_flags = NATIVE_RT_USAGE_ALLOW_REFIT;
        req.in_place_refit = true;
        req.src_as_va = req.dst_as_va;
        NativeRtBvh8DispatchPlan plan{};
        NativeRtBvh8Pm4Result pm4{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(req, bundle, plan) == NativeRtBvh8Status::Ok &&
                      native_rt_bvh8_emit_pm4(prof, plan, shaders, 0x0000000160000000ull,
                                              0x0000000170000000ull, pm4) == NativeRtBvh8Status::Ok,
                  "in-place BLAS refit plan + PM4 emit");
        const PlannerPm4Summary scan = planner_scan_pm4(pm4.dwords);
        M4B_CHECK(scan.valid && scan.indirect_total == 1u && scan.indirect_thread_dims == 1u &&
                      scan.indirect_w64 == 1u && scan.indirect_partial_tg == 0u,
                  "refit indirect USE_THREAD_DIMENSIONS");
        M4B_CHECK(scan.update_indirect_total == 1u && scan.update_ordered == 1u,
                  "Update dispatch clears ORDER_MODE (RADV ordered)");
    }

    {
        NativeRtBvh8BuildRequest req = planner_base_blas_req(100u, NativeRtBuildMode::Refit);
        req.usage_flags = NATIVE_RT_USAGE_ALLOW_REFIT;
        req.in_place_refit = false;
        req.src_as_va = 0x0000000100000000ull;
        req.dst_as_va = 0x0000000110000000ull;
        NativeRtBvh8DispatchPlan plan{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(req, bundle, plan) == NativeRtBvh8Status::Ok,
                  "out-of-place BLAS refit plan");
        bool copy_first = plan.steps.size() >= 2u &&
                          plan.steps[0].pass == NativeRtBvh8Pass::Copy &&
                          plan.steps[0].is_indirect &&
                          plan.steps[0].indirect_args_va ==
                              req.src_as_va + offsetof(NativeRtBvh8AccelHeader, copy_dispatch_size) &&
                          plan.steps[1].pass == NativeRtBvh8Pass::Update;
        M4B_CHECK(copy_first, "out-of-place refit copies metadata before update");
    }

    {
        NativeRtBvh8BuildRequest build = planner_base_blas_req(4096u, NativeRtBuildMode::Build);
        NativeRtBvh8DispatchPlan build_plan{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(build, bundle, build_plan) ==
                      NativeRtBvh8Status::Ok,
                  "4096-triangle build plan");
        NativeRtBvh8BuildRequest compact = planner_base_blas_req(4096u, NativeRtBuildMode::Compact);
        compact.src_as_va = 0x0000000100000000ull;
        compact.dst_as_va = 0x0000000150000000ull;
        NativeRtBvh8MemoryPlan mem{};
        compact.dst_as_capacity = build_plan.memory.compacted_min_bytes;
        M4B_CHECK(build_plan.memory.compacted_min_bytes < build_plan.memory.result_bytes &&
                      native_rt_bvh8_plan_memory(compact, mem) == NativeRtBvh8Status::BufferTooSmall,
                  "compact rejects lower-bound-only dst capacity");
        compact.dst_as_capacity = build_plan.memory.result_bytes;
        M4B_CHECK(native_rt_bvh8_plan_memory(compact, mem) == NativeRtBvh8Status::Ok,
                  "compact accepts full upper-bound dst capacity");
        M4B_CHECK(build_plan.memory.batch_compress_triangles &&
                      !build_plan.memory.pair_compress_triangles &&
                      build_plan.memory.hw_leaf_count == 2048u,
                  "static triangle BLAS uses RADV batch compression");
        M4B_CHECK(build_plan.memory.scratch_ir_internal_offset -
                          build_plan.memory.scratch_ir_offset ==
                      4096ull * kNativeRtBvh8IrTriangleNodeBytes,
                  "triangle IR leaf stride 68B (HAS_QUADS absent)");
        bool saw_pair = false, saw_prefix = false, saw_compact = false, saw_retry = false;
        for (const auto &s : build_plan.steps) {
            saw_pair |= (s.pass == NativeRtBvh8Pass::PairTriangles);
            saw_prefix |= (s.pass == NativeRtBvh8Pass::IdPrefixSum);
            saw_compact |= (s.pass == NativeRtBvh8Pass::EncodeCompact);
            saw_retry |= (s.pass == NativeRtBvh8Pass::EncodeCompactRetry);
        }
        M4B_CHECK(!saw_pair && !saw_prefix && saw_compact && saw_retry,
                  "no late pair passes; batch encode compact + retry scheduled");
        NativeRtBvh8DispatchPlan compact_plan{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(compact, bundle, compact_plan) ==
                      NativeRtBvh8Status::Ok && compact_plan.steps.size() == 1u &&
                      compact_plan.steps[0].pass == NativeRtBvh8Pass::Copy &&
                      compact_plan.steps[0].is_indirect &&
                      compact_plan.steps[0].indirect_args_va ==
                          compact.src_as_va + offsetof(NativeRtBvh8AccelHeader, copy_dispatch_size),
                  "compact copy uses RADV copy_dispatch_size indirect args");
    }

    /* ALLOW_REFIT static triangle BLAS must match RADV's PAIR_COMPRESS build flag
     * and the baked EncodePair entry: pair layout, no late batch compact/retry passes. */
    {
        NativeRtBvh8BuildRequest req = planner_base_blas_req(4096u, NativeRtBuildMode::Build);
        req.usage_flags = NATIVE_RT_USAGE_ALLOW_REFIT;
        NativeRtBvh8DispatchPlan plan{};
        M4B_CHECK(native_rt_bvh8_build_dispatch_plan(req, bundle, plan) == NativeRtBvh8Status::Ok,
                  "ALLOW_REFIT triangle BLAS plan");
        bool saw_pair = false, saw_prefix = false, saw_encode_pair = false;
        bool saw_compact = false, saw_retry = false;
        for (const auto &s : plan.steps) {
            saw_pair |= (s.pass == NativeRtBvh8Pass::PairTriangles);
            saw_prefix |= (s.pass == NativeRtBvh8Pass::IdPrefixSum);
            saw_encode_pair |= (s.pass == NativeRtBvh8Pass::EncodePair);
            saw_compact |= (s.pass == NativeRtBvh8Pass::EncodeCompact);
            saw_retry |= (s.pass == NativeRtBvh8Pass::EncodeCompactRetry);
        }
        M4B_CHECK(!plan.memory.batch_compress_triangles &&
                      plan.memory.pair_compress_triangles &&
                      saw_encode_pair && !saw_compact && !saw_retry &&
                      !saw_pair && !saw_prefix,
                  "ALLOW_REFIT triangle BLAS aligns with baked pair encode");
    }

    ++g_pass;
    return true;
}

/* Build a pure-NIR compute ray-query traversal shader using Mesa's real
 * nir_rq_initialize / nir_rq_proceed / nir_rq_load intrinsics so
 * gm_mesa_lower_ray_queries_gfx12 emits real GFX12 image_bvh8_intersect_ray
 * (+ ds_bvh_stack_push8_pop1_rtn_b32 for HW LDS, or MLAS scratch stack). */
nir_shader *build_ray_query_shader(const nir_shader_compiler_options *nir_opts,
                                   bool allow_mlas) {
    nir_builder b = nir_builder_init_simple_shader(
        MESA_SHADER_COMPUTE, nir_opts,
        allow_mlas ? "gm_m4b_rq_mlas_live" : "gm_m4b_rq_hw_lds_live");
    b.shader->info.internal = true;
    b.shader->info.workgroup_size[0] = 64;
    b.shader->info.workgroup_size[1] = 1;
    b.shader->info.workgroup_size[2] = 1;
    b.shader->info.ray_queries = 1;
    b.shader->info.num_ssbos = 3;

    auto slot_va = [&](uint32_t slot) -> nir_def * {
        nir_def *bufs = nir_load_user_data_amd(&b);
        return nir_pack_64_2x32(
            &b, nir_load_global(&b, 2, 32,
                                nir_iadd_imm(&b, nir_pack_64_2x32(&b, bufs), int(slot * 8u)),
                                .align_mul = 8));
    };
    (void)slot_va;

    /* s[2:3] (arg_index = 1 in gm_mesa_build_gfx12_compute_args) carries spec.tier2_heap_va. */
    nir_def *args_va = nir_pack_64_2x32(&b, nir_load_scalar_arg_amd(&b, 2u, .base = 1u));
    nir_def *as_va = nir_pack_64_2x32(
        &b, nir_load_global(&b, 2, 32, args_va, .align_mul = 8));
    nir_def *rays_va = nir_pack_64_2x32(
        &b, nir_load_global(&b, 2, 32, nir_iadd_imm(&b, args_va, 8), .align_mul = 8));
    nir_def *out_va = nir_pack_64_2x32(
        &b, nir_load_global(&b, 2, 32, nir_iadd_imm(&b, args_va, 16), .align_mul = 8));
    nir_def *ray_count = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, args_va, 24), .align_mul = 4);

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_push_if(&b, nir_ult(&b, gid, ray_count));

    nir_def *ray_addr = nir_iadd(&b, rays_va, nir_u2u64(&b, nir_ishl_imm(&b, gid, 5u)));
    nir_def *ot = nir_load_global(&b, 4, 32, ray_addr, .align_mul = 16);
    nir_def *dt = nir_load_global(&b, 4, 32, nir_iadd_imm(&b, ray_addr, 16), .align_mul = 16);
    nir_def *orig = nir_channels(&b, ot, 0x7u);
    nir_def *tmin = nir_channel(&b, ot, 3u);
    nir_def *dir = nir_channels(&b, dt, 0x7u);
    nir_def *tmax = nir_channel(&b, dt, 3u);

    nir_variable *rq_var = nir_local_variable_create(b.impl, glsl_uint_type(), "rq");
    rq_var->data.ray_query = 1;
    nir_deref_instr *rq = nir_build_deref_var(&b, rq_var);

    nir_rq_initialize(&b, &rq->def, as_va, nir_imm_int(&b, 1u), nir_imm_int(&b, 0xFFu),
                      orig, tmin, dir, tmax);
    nir_loop *lp = nir_push_loop(&b);
    {
        nir_def *proceed = nir_rq_proceed(&b, 1u, &rq->def);
        nir_if *done = nir_push_if(&b, nir_inot(&b, proceed));
        nir_jump(&b, nir_jump_break);
        nir_pop_if(&b, done);
    }
    nir_pop_loop(&b, lp);

    nir_def *hit_type = nir_rq_load(&b, 1, 32, &rq->def, .committed = true,
                                    .ray_query_value = nir_ray_query_value_intersection_type);
    nir_def *is_hit = nir_ine_imm(&b, hit_type, 0u);
    nir_def *prim_id = nir_rq_load(&b, 1, 32, &rq->def, .committed = true,
                                   .ray_query_value = nir_ray_query_value_intersection_primitive_index);
    nir_def *hit_t = nir_rq_load(&b, 1, 32, &rq->def, .committed = true,
                                 .ray_query_value = nir_ray_query_value_intersection_t);
    nir_def *bary = nir_rq_load(&b, 2, 32, &rq->def, .committed = true,
                                .ray_query_value = nir_ray_query_value_intersection_barycentrics);

    nir_def *out_addr = nir_iadd(&b, out_va, nir_u2u64(&b, nir_ishl_imm(&b, gid, 5u)));
    nir_def *res_lo = nir_vec4(&b,
                               nir_b2i32(&b, is_hit),
                               nir_bcsel(&b, is_hit, prim_id, nir_imm_int(&b, -1)),
                               nir_bcsel(&b, is_hit, hit_t, nir_imm_float(&b, -1.0f)),
                               nir_bcsel(&b, is_hit, nir_channel(&b, bary, 0), nir_imm_float(&b, 0.0f)));
    nir_def *res_hi = nir_vec4(&b,
                               nir_bcsel(&b, is_hit, nir_channel(&b, bary, 1), nir_imm_float(&b, 0.0f)),
                               nir_imm_int(&b, 0), nir_imm_int(&b, 0), nir_imm_int(&b, 0));
    nir_store_global(&b, res_lo, out_addr, .write_mask = 0xF, .align_mul = 16);
    nir_store_global(&b, res_hi, nir_iadd_imm(&b, out_addr, 16), .write_mask = 0xF, .align_mul = 16);

    nir_pop_if(&b, nullptr);
    return b.shader;
}

gm_aco_compiled_shader compile_rq_shader(const struct radeon_info &rad_info,
                                         bool allow_mlas) {
    nir_shader_compiler_options nir_opts = {};
    ac_nir_set_options(&rad_info.compiler_info, false, &nir_opts);
    nir_shader *nir = build_ray_query_shader(&nir_opts, allow_mlas);

    gm_gfx12_compute_args gargs = {};
    gm_mesa_build_gfx12_compute_args(nir, &rad_info, false, &gargs);
    if (gargs.tier2_heap_va.arg_index != 1u) {
        ralloc_free(nir);
        gm_aco_compiled_shader bad{};
        bad.error = "unexpected tier2_heap_va arg_index (expected 1)";
        return bad;
    }

    gm_aco_compute_compile_options copts{};
    copts.family = rad_info.family;
    copts.requires_simdgroup_32 = false;
    copts.gfx12_cs_divergent_wave32 = false;
    copts.gfx12_cs_private_stack_opt = true;
    copts.record_asm = true;
    copts.rt_opts.stack_mode = allow_mlas ? GM_GFX12_RT_STACK_SW_MLAS : GM_GFX12_RT_STACK_HW_LDS;
    copts.rt_opts.allow_multi_level = allow_mlas;
    copts.rt_opts.max_mlas_levels = allow_mlas ? 3u : 1u;
    copts.rt_opts.force_scratch_stack = allow_mlas;

    gm_aco_compiled_shader res = gm_mesa_compile_compute_nir(nir, &rad_info, &gargs.ac, copts);
    ralloc_free(nir);
    res.num_user_sgprs = gargs.num_user_sgprs;
    res.inline_buffer_mask = 0u;
    res.uses_tg_size_sgpr = gargs.uses_tg_size_sgpr;
    return res;
}

/* Compile small inline-switch IFT/VFT caller (0 s_swappc_b64) and large
 * ACO indirect-call caller (s_swappc_b64 via 64B NativeRtFnTableGpuEntry). */
gm_aco_compiled_shader compile_ft_caller(const struct radeon_info &rad_info,
                                         bool indirect_large,
                                         bool is_ift,
                                         uint32_t slot_count) {
    nir_shader_compiler_options nir_opts = {};
    ac_nir_set_options(&rad_info.compiler_info, false, &nir_opts);
    nir_builder b = nir_builder_init_simple_shader(
        MESA_SHADER_COMPUTE, &nir_opts,
        indirect_large ? "gm_m4b_ft_indirect_caller" : "gm_m4b_ft_inline_caller");
    b.shader->info.internal = true;
    b.shader->info.workgroup_size[0] = 64;
    b.shader->info.workgroup_size[1] = 1;
    b.shader->info.workgroup_size[2] = 1;
    b.shader->info.num_ssbos = 2;

    /* s[2:3] (arg_index = 1 in gm_mesa_build_gfx12_compute_args) carries spec.tier2_heap_va. */
    nir_def *pc_va = nir_pack_64_2x32(&b, nir_load_scalar_arg_amd(&b, 2u, .base = 1u));
    nir_def *table_va = nir_pack_64_2x32(&b, nir_load_global(&b, 2, 32, pc_va, .align_mul = 8));
    nir_def *slots_va = nir_pack_64_2x32(&b, nir_load_global(&b, 2, 32, nir_iadd_imm(&b, pc_va, 8), .align_mul = 8));
    nir_def *out_va = nir_pack_64_2x32(&b, nir_load_global(&b, 2, 32, nir_iadd_imm(&b, pc_va, 16), .align_mul = 8));
    nir_def *count = nir_load_global(&b, 1, 32, nir_iadd_imm(&b, pc_va, 24), .align_mul = 4);

    nir_def *gid = nir_channel(&b, nir_load_global_invocation_id(&b, 32), 0);
    nir_push_if(&b, nir_ult(&b, gid, count));
    nir_def *slot = nir_load_global(&b, 1, 32, nir_iadd(&b, slots_va, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2u))),
                                    .align_mul = 4);
    nir_def *ret_val = nullptr;
    if (!indirect_large) {
        /* Small-table inline switch (<= 4 slots, zero indirect call overhead). */
        nir_def *r = nir_imm_int(&b, 0);
        r = nir_bcsel(&b, nir_ieq_imm(&b, slot, 0), nir_iadd_imm(&b, gid, 100), r);
        r = nir_bcsel(&b, nir_ieq_imm(&b, slot, 1), nir_iadd_imm(&b, gid, 200), r);
        r = nir_bcsel(&b, nir_ieq_imm(&b, slot, 2), nir_iadd_imm(&b, gid, 300), r);
        r = nir_bcsel(&b, nir_ieq_imm(&b, slot, 3), nir_iadd_imm(&b, gid, 400), r);
        ret_val = r;
    } else {
        ret_val = gm_mesa_emit_rt_table_indirect_call(
            &b, table_va, slot, slot_count, is_ift, {gid}, 1u, 32u, 0u);
    }
    nir_store_global(&b, ret_val, nir_iadd(&b, out_va, nir_u2u64(&b, nir_ishl_imm(&b, gid, 2u))),
                     .write_mask = 1, .align_mul = 4);
    nir_pop_if(&b, nullptr);

    gm_gfx12_compute_args gargs = {};
    gm_mesa_build_gfx12_compute_args(b.shader, &rad_info, false, &gargs);
    if (gargs.tier2_heap_va.arg_index != 1u) {
        ralloc_free(b.shader);
        gm_aco_compiled_shader bad{};
        bad.error = "unexpected tier2_heap_va arg_index (expected 1)";
        return bad;
    }
    gm_aco_compute_compile_options copts{};
    copts.family = rad_info.family;
    copts.record_asm = true;
    gm_aco_compiled_shader res = gm_mesa_compile_compute_nir(b.shader, &rad_info, &gargs.ac, copts);
    ralloc_free(b.shader);
    res.num_user_sgprs = gargs.num_user_sgprs;
    res.inline_buffer_mask = 0u;
    res.uses_tg_size_sgpr = gargs.uses_tg_size_sgpr;
    return res;
}

/* Compile a standalone GFX12 RT callee matching compile_ft_caller(indirect_large=true). */
gm_aco_compiled_shader compile_rt_table_callee(const struct radeon_info &rad_info,
                                               bool is_ift,
                                               unsigned wave_size) {
    nir_shader_compiler_options nir_opts = {};
    ac_nir_set_options(&rad_info.compiler_info, false, &nir_opts);
    const std::vector<gm_rt_param_spec> payload = {{1u, 32u, false}};
    const gm_gfx12_rt_callee_abi abi =
        is_ift ? GM_GFX12_RT_CALLEE_ABI_TRAVERSAL : GM_GFX12_RT_CALLEE_ABI_RT_RECURSIVE;
    nir_shader *nir = gm_mesa_create_rt_table_callee_nir(
        &nir_opts, "gm_m4b_rt_callee_live", is_ift, payload, 1u, 32u, abi);
    if (!nir) {
        gm_aco_compiled_shader bad{};
        bad.error = "gm_mesa_create_rt_table_callee_nir returned null";
        return bad;
    }

    nir_function_impl *cimpl = nullptr;
    nir_foreach_function_impl (it, nir) { cimpl = it; break; }
    nir_builder b = nir_builder_create(cimpl);
    b.cursor = nir_after_block(nir_start_block(b.impl));

    nir_def *arg_va = nir_load_param(&b, ACO_NIR_CALL_SYSTEM_ARG_COUNT + 0u);
    nir_def *slot = nir_load_param(&b, ACO_NIR_CALL_SYSTEM_ARG_COUNT + 1u);
    nir_def *gid = nir_load_param(&b, ACO_NIR_CALL_SYSTEM_ARG_COUNT + 2u);

    /* Guard arg_va != 0 because caller wave EXEC may include invalid/OOB lanes when any_valid=true. */
    nir_def *zero_bias = nir_imm_int(&b, 0);
    nir_def *has_arg = nir_ine_imm(&b, arg_va, 0);
    nir_push_if(&b, has_arg);
    nir_def *loaded_bias = nir_load_global(
        &b, 1, 32, arg_va, .access = ACCESS_NON_WRITEABLE, .align_mul = 4u);
    nir_pop_if(&b, nullptr);
    nir_def *bias = nir_if_phi(&b, loaded_bias, zero_bias);

    nir_def *ret = nir_iadd(
        &b,
        nir_iadd(&b, nir_imul_imm(&b, slot, 1000), nir_imul_imm(&b, gid, 7)),
        nir_iadd_imm(&b, bias, 0x1337));

    const unsigned ret_idx = ACO_NIR_CALL_SYSTEM_ARG_COUNT + 2u + 1u;
    gm_mesa_emit_rt_callee_return(&b, ret, ret_idx);

    gm_aco_rt_callee_compile_options copts{};
    copts.family = rad_info.family;
    copts.abi = abi;
    copts.wave_size = wave_size;
    copts.record_asm = true;
    gm_aco_compiled_shader res = gm_mesa_compile_rt_callee_nir(nir, &rad_info, copts);
    ralloc_free(nir);
    return res;
}

bool run_m4b_compile_checks(const struct radeon_info &rad_info) {
    std::printf("\n=== M4b OFFLINE NIR/ACO ISA CHECKS (GFX12) ===\n");
    {
        auto c_hw = compile_rq_shader(rad_info, false);
        M4B_CHECK(c_hw.ok && c_hw.rt.used_hw_lds_stack && !c_hw.rt.used_sw_mlas_stack,
                  "HW LDS stack RQ compile");
        M4B_CHECK(has_insn(c_hw.disasm, "image_bvh8_intersect_ray") &&
                      has_insn(c_hw.disasm, "ds_bvh_stack_push8_pop1_rtn_b32"),
                  "HW LDS stack emits image_bvh8_intersect_ray + ds_bvh_stack_push8_pop1_rtn_b32");
        std::printf("M4b_COMPILE_HW_LDS  : PASS | w%u vgpr=%u lds=%u dw=%zu\n",
                    c_hw.wave_size, c_hw.config.num_vgprs, c_hw.config.lds_size, c_hw.code.size());
        ++g_pass;
    }
    {
        auto c_mlas = compile_rq_shader(rad_info, true);
        const bool odd256 = c_mlas.rt.scratch_odd_stride_bytes > 0u &&
                            (c_mlas.rt.scratch_odd_stride_bytes % 256u) == 0u &&
                            (((c_mlas.rt.scratch_odd_stride_bytes / 256u) & 1u) == 1u);
        M4B_CHECK(c_mlas.ok && c_mlas.rt.used_sw_mlas_stack && !c_mlas.rt.used_hw_lds_stack && odd256,
                  "MLAS scratch stack RQ compile + 256B odd stride");
        M4B_CHECK(has_insn(c_mlas.disasm, "image_bvh8_intersect_ray") &&
                      !has_insn(c_mlas.disasm, "ds_bvh_stack"),
                  "MLAS emits image_bvh8_intersect_ray and ZERO ds_bvh_stack");
        std::printf("M4b_COMPILE_MLAS    : PASS | w%u vgpr=%u scratch_odd=%u dw=%zu\n",
                    c_mlas.wave_size, c_mlas.config.num_vgprs, c_mlas.rt.scratch_odd_stride_bytes,
                    c_mlas.code.size());
        ++g_pass;
    }
    {
        auto c_inl = compile_ft_caller(rad_info, false, false, 4u);
        M4B_CHECK(c_inl.ok && c_inl.rt.indirect_call_count == 0u && !has_insn(c_inl.disasm, "s_swappc_b64"),
                  "small VFT inline switch emits zero s_swappc_b64");
        auto c_ind = compile_ft_caller(rad_info, true, false, 16u);
        M4B_CHECK(c_ind.ok && c_ind.rt.indirect_call_count == 1u && has_insn(c_ind.disasm, "s_swappc_b64"),
                  "large VFT indirect call emits s_swappc_b64");
        std::printf("M4b_COMPILE_FT_DUAL : PASS | inline_calls=%u indirect_calls=%u s_swappc_b64=1\n",
                    c_inl.rt.indirect_call_count, c_ind.rt.indirect_call_count);
        ++g_pass;
        auto c_cal = compile_rt_table_callee(rad_info, false, c_ind.wave_size);
        M4B_CHECK(c_cal.ok && c_cal.wave_size == c_ind.wave_size &&
                      has_insn(c_cal.disasm, "s_setpc_b64") && !has_insn(c_cal.disasm, "s_endpgm"),
                  "standalone RT callee emits s_setpc_b64 (matching caller wave_size, no s_endpgm)");
        std::printf("M4b_COMPILE_CALLEE  : PASS | w%u vgpr=%u scratch=%u dw=%zu s_setpc_b64=1\n",
                    c_cal.wave_size, c_cal.config.num_vgprs, c_cal.config.scratch_bytes_per_wave,
                    c_cal.code.size());
        ++g_pass;
    }
    return true;
}

bool run_m4b_live_suite(gm::native::NativeComputeRunner &runner,
                        const std::string &bvh8_bundle_path) {
    using namespace gm::native;
    std::string err;
    const struct radeon_info rad = *runner.radeon_info();

    M4B_CHECK(run_m4b_compile_checks(rad), "offline RT ISA checks");

    /* 1. Build a real 4-triangle GFX12 BVH8 ON-GPU from zero-SPIR-V bvh8_gfx12.gmnirb1 */
    std::printf("\n=== M4b LIVE RX 9060 XT BVH8 BUILD + TRAVERSAL ===\n");
    Gmnirb1Bundle bundle;
    const auto bst = bundle.load_from_file(bvh8_bundle_path, 0ull);
    M4B_CHECK(bst == Gmnirb1Status::Ok, gmnirb1_status_name(bst));
    const uint64_t wire_abi = gmnirb1_compute_wire_abi_hash(bundle.mesa_commit());
    M4B_CHECK(wire_abi != 0ull && bundle.mesa_abi_hash() == wire_abi,
              "bvh8_gfx12.gmnirb1 must match deterministic cross-OS wire ABI hash");

    auto load_pass = [&](NativeRtBvh8Pass pass, NativeCompiledKernel &out_k) -> bool {
        const Gmnirb1EntryView *v = nullptr;
        if (native_rt_bvh8_select_bundle_entry(bundle, pass, &v) != NativeRtBvh8Status::Ok || !v)
            return false;
        gm_aco_compiled_shader cs;
        if (!compile_bvh8_entry(rad, v, cs, err))
            return false;
        return upload_aco_shader(runner, v->name, cs, out_k, err);
    };

    NativeCompiledKernel k_leaf{}, k_lbvh{}, k_genir{}, k_enc{}, k_enc_tri{}, k_enc_retry{}, k_hdr{};
    M4B_CHECK(load_pass(NativeRtBvh8Pass::Leaf, k_leaf), err.c_str());
    M4B_CHECK(load_pass(NativeRtBvh8Pass::LbvhMain, k_lbvh), err.c_str());
    M4B_CHECK(load_pass(NativeRtBvh8Pass::LbvhGenerateIr, k_genir), err.c_str());
    M4B_CHECK(load_pass(NativeRtBvh8Pass::Encode, k_enc), err.c_str());
    M4B_CHECK(load_pass(NativeRtBvh8Pass::EncodeCompact, k_enc_tri), err.c_str());
    M4B_CHECK(load_pass(NativeRtBvh8Pass::EncodeCompactRetry, k_enc_retry), err.c_str());
    M4B_CHECK(load_pass(NativeRtBvh8Pass::HeaderInit, k_hdr), err.c_str());

    static constexpr uint32_t kTris = 4u;
    static constexpr Tri3 kScene[kTris] = {
        {{{-1.0f, -1.0f, 5.0f}, { 2.0f, -1.0f, 5.0f}, {-1.0f,  2.0f, 5.0f}}},
        {{{ 3.0f, -1.0f, 7.0f}, { 5.0f, -1.0f, 7.0f}, { 3.0f,  1.0f, 7.0f}}},
        {{{-4.0f, -1.0f, 6.0f}, {-2.0f, -1.0f, 6.0f}, {-3.0f,  1.5f, 6.0f}}},
        {{{-0.5f, -0.5f, 3.0f}, { 0.5f, -0.5f, 3.0f}, { 0.0f,  0.5f, 3.0f}}},
    };

    NativeBuffer b_verts{}, b_ir{}, b_hdr{}, b_ids{}, b_sorted_ids{}, b_nodeinfo{}, b_as{}, b_pc{};
    M4B_CHECK(runner.alloc_buffer(kTris * 36u, true, b_verts, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(4096u, true, b_ir, err), err.c_str());
    /* b_hdr holds vk_ir_header (108B) + triangle encode tasks (kTris * 68B) + retry indices. */
    M4B_CHECK(runner.alloc_buffer(8192u, true, b_hdr, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(256u, true, b_ids, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(256u, true, b_sorted_ids, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(1024u, true, b_nodeinfo, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(16384u, true, b_as, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(4096u, true, b_pc, err), err.c_str());

    std::memcpy(b_verts.cpu, kScene, sizeof(kScene));
    std::memset(b_ir.cpu, 0, 4096u);
    std::memset(b_hdr.cpu, 0, 8192u);
    std::memset(b_ids.cpu, 0xFF, 256u);
    std::memset(b_sorted_ids.cpu, 0xFF, 256u);
    std::memset(b_nodeinfo.cpu, 0, 1024u);
    std::memset(b_as.cpu, 0, 16384u);

    /* Match Mesa radv_acceleration_structure.c:606-621 vk_ir_header init for GFX12 BVH8. */
    Bvh8VkIrHeader ir_hdr{};
    const int32_t epi = to_emulated_float(std::numeric_limits<float>::infinity());
    const int32_t eni = to_emulated_float(-std::numeric_limits<float>::infinity());
    for (int a = 0; a < 3; ++a) { ir_hdr.min_bounds[a] = epi; ir_hdr.max_bounds[a] = eni; }
    ir_hdr.dispatch_size_y = 1u;
    ir_hdr.dispatch_size_z = 1u;
    ir_hdr.dst_node_offset = kRadvGfx12BoxNodeBytes; /* root box lives at bvh_offset + 0..127 */
    ir_hdr.dst_leaf_node_offset = 0u;
    ir_hdr.driver_internal[0] = 0u; ir_hdr.driver_internal[1] = 1u; ir_hdr.driver_internal[2] = 1u;
    ir_hdr.driver_internal[3] = 0u; ir_hdr.driver_internal[4] = 1u; ir_hdr.driver_internal[5] = 1u;
    std::memcpy(b_hdr.cpu, &ir_hdr, sizeof(ir_hdr));

    auto *pc_bytes = static_cast<uint8_t *>(b_pc.cpu);
    Bvh8LeafArgs la{};
    la.bvh = b_ir.gpu_va; la.header = b_hdr.gpu_va; la.ids = b_ids.gpu_va;
    la.geom_data.data = b_verts.gpu_va; la.geom_data.geometry_id = (1u << 31u) | 0u;
    la.geom_data.geometry_type = 0u; la.geom_data.stride = 12u;
    la.geom_data.vertex_format = 106u; la.geom_data.index_format = 1000165000u;
    std::memcpy(pc_bytes + 0u, &la, sizeof(la));

    const uint32_t internal_base = kTris * kVkIrTriangleNodeBytes;
    Bvh8LbvhMainArgs lma{b_ir.gpu_va, b_sorted_ids.gpu_va, b_nodeinfo.gpu_va, b_hdr.gpu_va,
                         internal_base, 0u};
    std::memcpy(pc_bytes + 256u, &lma, sizeof(lma));

    Bvh8LbvhGenIrArgs lga{b_ir.gpu_va, b_nodeinfo.gpu_va, b_hdr.gpu_va, internal_base, 0u};
    std::memcpy(pc_bytes + 512u, &lga, sizeof(lga));

    constexpr uint32_t kBvhOffset = 256u;
    constexpr uint32_t kLeafNodeOffsetsOffset = 192u;
    Bvh8EncodeGfx12Args ea{b_ir.gpu_va, b_as.gpu_va, b_hdr.gpu_va,
                           kBvhOffset, kLeafNodeOffsetsOffset, kTris, 0u};
    std::memcpy(pc_bytes + 768u, &ea, sizeof(ea));

    Bvh8EncodeTrianglesGfx12Args eta{b_ir.gpu_va, b_as.gpu_va, b_hdr.gpu_va,
                                     kBvhOffset, kLeafNodeOffsetsOffset,
                                     kTris * kRadvTriangleEncodeTaskBytes, 0u};
    std::memcpy(pc_bytes + 1536u, &eta, sizeof(eta));

    /* radv_acceleration_structure.c:1063: internal_nodes_offset is relative to bvh_offset (128B). */
    Bvh8HeaderInitData hi{b_hdr.gpu_va, b_as.gpu_va, kBvhOffset, kRadvGfx12BoxNodeBytes,
                          kTris, 1u, 0u, 1u, kLeafNodeOffsetsOffset, 0u};
    std::memcpy(pc_bytes + 1024u, &hi, sizeof(hi));
    const uint64_t hdr_arr_va = b_pc.gpu_va + 1024u;
    std::memcpy(pc_bytes + 1280u, &hdr_arr_va, sizeof(hdr_arr_va));

    auto run_step = [&](const NativeCompiledKernel &k, uint64_t pc_va, uint32_t tx, uint32_t gx) -> bool {
        NativeDispatchSpec ds{};
        ds.kernel = &k;
        ds.threads[0] = tx; ds.threads[1] = 1u; ds.threads[2] = 1u;
        ds.groups[0] = gx; ds.groups[1] = 1u; ds.groups[2] = 1u;
        ds.tier2_heap_va = pc_va;
        auto r = runner.run_dispatches({ds});
        if (!r.ok || !r.used_umq) { err = r.error; return false; }
        return true;
    };

    /* 1a. leaf.h has no global_id bounds check -> exact unaligned dispatch of kTris threads. */
    M4B_CHECK(run_step(k_leaf, b_pc.gpu_va + 0u, kTris, 1u), err.c_str());
    std::memcpy(&ir_hdr, b_hdr.cpu, sizeof(ir_hdr));
    M4B_CHECK(ir_hdr.active_leaf_count == kTris, "k_leaf active_leaf_count == kTris");

    /* Pack GPU-generated uint32_t leaf IDs into sorted key32_id_pair[] for lbvh_main. */
    const auto *leaf_ids = static_cast<const uint32_t *>(b_ids.cpu);
    auto *sorted_pairs = static_cast<Bvh8Key32IdPair *>(b_sorted_ids.cpu);
    for (uint32_t i = 0u; i < kTris; ++i) {
        M4B_CHECK(leaf_ids[i] == i * kVkIrTriangleNodeBytes, "k_leaf packed IR leaf ID exact");
        sorted_pairs[i].id = leaf_ids[i];
        sorted_pairs[i].key = i;
    }

    /* 1b. lbvh_main + lbvh_generate_ir */
    M4B_CHECK(run_step(k_lbvh,  b_pc.gpu_va + 256u, 64u, 1u), err.c_str());
    M4B_CHECK(run_step(k_genir, b_pc.gpu_va + 512u, 64u, 1u), err.c_str());
    std::memcpy(&ir_hdr, b_hdr.cpu, sizeof(ir_hdr));
    M4B_CHECK(ir_hdr.ir_internal_node_count == kTris - 1u,
              "k_genir ir_internal_node_count == kTris - 1");

    /* 1c. encode_gfx12 (emits box nodes + triangle compression tasks in b_hdr + 108) */
    M4B_CHECK(run_step(k_enc, b_pc.gpu_va + 768u, 64u, 1u), err.c_str());
    std::memcpy(&ir_hdr, b_hdr.cpu, sizeof(ir_hdr));
    const uint32_t enc_tri_invocs = ir_hdr.driver_internal[0];
    M4B_CHECK(enc_tri_invocs > 0u && enc_tri_invocs <= 64u && (enc_tri_invocs % 8u) == 0u,
              "k_enc emitted valid triangle compression task invocations");

    /* 1d. encode_triangles_gfx12 (unaligned exact task invocations; optional retry pass) */
    M4B_CHECK(run_step(k_enc_tri, b_pc.gpu_va + 1536u, enc_tri_invocs, 1u), err.c_str());
    std::memcpy(&ir_hdr, b_hdr.cpu, sizeof(ir_hdr));
    const uint32_t retry_invocs = ir_hdr.driver_internal[3];
    if (retry_invocs > 0u) {
        M4B_CHECK(retry_invocs <= 64u && (retry_invocs % 8u) == 0u,
                  "encode_triangles_gfx12 retry invocations valid");
        M4B_CHECK(run_step(k_enc_retry, b_pc.gpu_va + 1536u, retry_invocs, 1u), err.c_str());
        std::memcpy(&ir_hdr, b_hdr.cpu, sizeof(ir_hdr));
    }

    /* 1e. header.comp has no global_id bounds check -> exact 1-thread unaligned dispatch. */
    M4B_CHECK(run_step(k_hdr, b_pc.gpu_va + 1280u, 1u, 1u), err.c_str());
    const uint32_t hdr_bvh_off = *static_cast<const uint32_t *>(b_as.cpu);
    M4B_CHECK(hdr_bvh_off == kBvhOffset, "AS header bvh_offset == 256");
    std::printf("M4b_LIVE_BVH8_BUILD : PASS | umq=1 | tris=%u ir_nodes=%u dst_off=%u tri_inv=%u retry=%u bvh_off=%u\n",
                kTris, ir_hdr.ir_internal_node_count, ir_hdr.dst_node_offset,
                enc_tri_invocs, retry_invocs, hdr_bvh_off);
    ++g_pass;

    /* 2. Trace 8 deterministic test rays (hits + closest-hit occlusion + misses) */
    static constexpr uint32_t kRays = 8u;
    const RayInput rays[kRays] = {
        {{ 0.0f,  0.0f, 0.0f}, 0.001f, { 0.0f,  0.0f, 1.0f}, 100.0f}, /* hits tri 3 @ t=3 (in front of tri 0 @ t=5) */
        {{ 1.0f, -0.5f, 0.0f}, 0.001f, { 0.0f,  0.0f, 1.0f}, 100.0f}, /* hits tri 0 @ t=5 */
        {{ 3.5f, -0.5f, 0.0f}, 0.001f, { 0.0f,  0.0f, 1.0f}, 100.0f}, /* hits tri 1 @ t=7 */
        {{-3.0f,  0.0f, 0.0f}, 0.001f, { 0.0f,  0.0f, 1.0f}, 100.0f}, /* hits tri 2 @ t=6 */
        {{10.0f, 10.0f, 0.0f}, 0.001f, { 0.0f,  0.0f, 1.0f}, 100.0f}, /* miss */
        {{ 0.0f,  0.0f, 0.0f}, 0.001f, { 0.0f,  0.0f,-1.0f}, 100.0f}, /* miss (backward) */
        {{ 0.0f,  0.0f, 0.0f}, 4.0f,   { 0.0f,  0.0f, 1.0f}, 100.0f}, /* tmin skips tri 3, hits tri 0 @ t=5 */
        {{ 0.0f,  0.0f, 0.0f}, 0.001f, { 0.0f,  0.0f, 1.0f},   2.0f}, /* tmax misses everything */
    };
    RayOutput ref_out[kRays] = {};
    for (uint32_t ri = 0; ri < kRays; ++ri) {
        float best_t = rays[ri].tmax;
        for (uint32_t ti = 0; ti < kTris; ++ti) {
            float t = 0.0f, u = 0.0f, v = 0.0f;
            if (cpu_ray_tri(rays[ri], kScene[ti], t, u, v) && t < best_t) {
                best_t = t;
                ref_out[ri].hit = 1u; ref_out[ri].prim_id = ti;
                ref_out[ri].t = t; ref_out[ri].u = u; ref_out[ri].v = v;
            }
        }
    }

    NativeBuffer b_rays{}, b_out{}, b_tpc{};
    M4B_CHECK(runner.alloc_buffer(sizeof(rays), true, b_rays, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(sizeof(ref_out), true, b_out, err), err.c_str());
    M4B_CHECK(runner.alloc_buffer(64u, true, b_tpc, err), err.c_str());
    std::memcpy(b_rays.cpu, rays, sizeof(rays));
    /* gm_mesa_lower_ray_queries_gfx12 reads header.bvh_offset at as_va + 0 and adds it. */
    struct TracePc { uint64_t as_va; uint64_t rays_va; uint64_t out_va; uint32_t count; uint32_t pad; };
    TracePc tpc{b_as.gpu_va, b_rays.gpu_va, b_out.gpu_va, kRays, 0u};
    std::memcpy(b_tpc.cpu, &tpc, sizeof(tpc));

    for (bool allow_mlas : {false, true}) {
        auto cs = compile_rq_shader(rad, allow_mlas);
        NativeCompiledKernel k_tr{};
        M4B_CHECK(upload_aco_shader(runner, allow_mlas ? "rq_mlas" : "rq_hw_lds", cs, k_tr, err), err.c_str());
        std::memset(b_out.cpu, 0, sizeof(ref_out));
        M4B_CHECK(run_step(k_tr, b_tpc.gpu_va, 64u, 1u), err.c_str());

        const auto *got = static_cast<const RayOutput *>(b_out.cpu);
        uint32_t mismatches = 0u;
        for (uint32_t ri = 0; ri < kRays; ++ri) {
            bool bad = (got[ri].hit != ref_out[ri].hit);
            if (!bad && got[ri].hit) {
                bad = (got[ri].prim_id != ref_out[ri].prim_id ||
                       std::fabs(got[ri].t - ref_out[ri].t) > 1e-3f ||
                       std::fabs(got[ri].u - ref_out[ri].u) > 1e-3f ||
                       std::fabs(got[ri].v - ref_out[ri].v) > 1e-3f);
            }
            if (bad) {
                ++mismatches;
                std::fprintf(stderr,
                             "  ray[%u] mismatch (%s): got(hit=%u prim=%u t=%.4f uv=%.4f,%.4f) "
                             "ref(hit=%u prim=%u t=%.4f uv=%.4f,%.4f)\n",
                             ri, allow_mlas ? "MLAS" : "HW_LDS",
                             got[ri].hit, got[ri].prim_id, got[ri].t, got[ri].u, got[ri].v,
                             ref_out[ri].hit, ref_out[ri].prim_id, ref_out[ri].t, ref_out[ri].u, ref_out[ri].v);
            }
        }
        M4B_CHECK(mismatches == 0u, allow_mlas ? "MLAS ray query exact" : "HW LDS ray query exact");
        std::printf("M4b_LIVE_%-10s : PASS | umq=1 | rays=%u mismatches=0 scratch_odd=%u\n",
                    allow_mlas ? "MLAS" : "BVH8_HWLDS", kRays, cs.rt.scratch_odd_stride_bytes);
        ++g_pass;
    }

    runner.free_buffer(b_verts); runner.free_buffer(b_ir); runner.free_buffer(b_hdr);
    runner.free_buffer(b_ids); runner.free_buffer(b_sorted_ids); runner.free_buffer(b_nodeinfo);
    runner.free_buffer(b_as); runner.free_buffer(b_pc);
    runner.free_buffer(b_rays); runner.free_buffer(b_out); runner.free_buffer(b_tpc);

    /* 3a. Small-table inline dispatch verification */
    {
        auto cs_inl = compile_ft_caller(rad, false, false, 4u);
        NativeCompiledKernel k_inl{};
        M4B_CHECK(upload_aco_shader(runner, "ft_inline", cs_inl, k_inl, err), err.c_str());
        constexpr uint32_t kN = 8u;
        const uint32_t slots[kN] = {0u, 1u, 2u, 3u, 4u, 99u, 2u, 0u};
        NativeBuffer bs{}, bo{}, bp{};
        M4B_CHECK(runner.alloc_buffer(sizeof(slots), true, bs, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(kN * 4u, true, bo, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(64u, true, bp, err), err.c_str());
        std::memcpy(bs.cpu, slots, sizeof(slots));
        std::memset(bo.cpu, 0xFF, kN * 4u);
        struct FtPc { uint64_t tbl; uint64_t sl; uint64_t out; uint32_t cnt; uint32_t pad; };
        FtPc pc{0ull, bs.gpu_va, bo.gpu_va, kN, 0u};
        std::memcpy(bp.cpu, &pc, sizeof(pc));
        M4B_CHECK(run_step(k_inl, bp.gpu_va, 64u, 1u), err.c_str());
        const auto *out_p = static_cast<const uint32_t *>(bo.cpu);
        for (uint32_t i = 0; i < kN; ++i) {
            const uint32_t exp = (slots[i] < 4u) ? (i + (slots[i] + 1u) * 100u) : 0u;
            M4B_CHECK(out_p[i] == exp, "inline FT dispatch + OOB guard");
        }
        runner.free_buffer(bs); runner.free_buffer(bo); runner.free_buffer(bp);
        std::printf("M4b_LIVE_FT_INLINE  : PASS | umq=1 | slots=4 oob_guard=1 s_swappc_b64=0\n");
        ++g_pass;
    }

    /* 3b. Large 16-slot ACO s_swappc_b64 caller live fail-closed guard verification
     * (unbound null / unaligned / non-canonical / flag=0 / OOB slots must never fault). */
    {
        auto cs_ind = compile_ft_caller(rad, true, false, 16u);
        NativeCompiledKernel k_ind{};
        M4B_CHECK(upload_aco_shader(runner, "ft_indirect_guard", cs_ind, k_ind, err), err.c_str());
        constexpr uint32_t kSlots = 16u;
        constexpr uint32_t kN = 8u;
        const uint32_t slots[kN] = {0u, 1u, 2u, 3u, 15u, 16u, 99u, 0xFFFFFFFFu};
        NativeBuffer bt{}, bs{}, bo{}, bp{};
        M4B_CHECK(runner.alloc_buffer(kSlots * 64u, true, bt, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(sizeof(slots), true, bs, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(kN * 4u, true, bo, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(64u, true, bp, err), err.c_str());
        std::memset(bt.cpu, 0, kSlots * 64u);
        auto *ent = static_cast<uint8_t *>(bt.cpu);
        /* Slot 1: unaligned VA (must fail 256B align check); Slot 2: non-canonical high bits;
         * Slot 3: valid aligned VA but sflags=0 (unbound); others: null. */
        uint64_t bad_align = 0x10000104ull;
        uint32_t valid_flag = 1u;
        std::memcpy(ent + 1u * 64u + 0u, &bad_align, 8u);
        std::memcpy(ent + 1u * 64u + 48u, &valid_flag, 4u);
        uint64_t bad_canon = 0x1234000100000100ull;
        std::memcpy(ent + 2u * 64u + 0u, &bad_canon, 8u);
        std::memcpy(ent + 2u * 64u + 48u, &valid_flag, 4u);
        uint64_t unbound_va = 0x10000100ull;
        std::memcpy(ent + 3u * 64u + 0u, &unbound_va, 8u);
        std::memcpy(bs.cpu, slots, sizeof(slots));
        std::memset(bo.cpu, 0xFF, kN * 4u);
        struct FtPc { uint64_t tbl; uint64_t sl; uint64_t out; uint32_t cnt; uint32_t pad; };
        FtPc pc{bt.gpu_va, bs.gpu_va, bo.gpu_va, kN, 0u};
        std::memcpy(bp.cpu, &pc, sizeof(pc));
        M4B_CHECK(run_step(k_ind, bp.gpu_va, 64u, 1u), err.c_str());
        const auto *out_p = static_cast<const uint32_t *>(bo.cpu);
        for (uint32_t i = 0; i < kN; ++i) {
            M4B_CHECK(out_p[i] == 0u, "indirect s_swappc_b64 fail-closed guard returns 0");
        }
        runner.free_buffer(bt); runner.free_buffer(bs); runner.free_buffer(bo); runner.free_buffer(bp);
        std::printf("M4b_LIVE_FT_INDIRECT: PASS | umq=1 | slots=16 s_swappc_b64=1 fail_closed_guards=1\n");
        ++g_pass;
    }

    /* 3c. Live RX 9060 XT s_swappc_b64 remote jump into a standalone ACO-compiled RT callee
     * uploaded to an executable GPU VA BO (uniform wave + mixed valid/invalid/OOB wave). */
    {
        auto cs_caller = compile_ft_caller(rad, true, false, 16u);
        M4B_CHECK(cs_caller.ok && has_insn(cs_caller.disasm, "s_swappc_b64"),
                  "caller emits s_swappc_b64");
        auto cs_callee = compile_rt_table_callee(rad, false, cs_caller.wave_size);
        M4B_CHECK(cs_callee.ok && cs_callee.wave_size == cs_caller.wave_size &&
                      has_insn(cs_callee.disasm, "s_setpc_b64") &&
                      !has_insn(cs_callee.disasm, "s_endpgm"),
                  "standalone callee emits s_setpc_b64");

        /* Count s_swappc_b64 occurrences in caller disassembly. */
        uint32_t swappc_count = 0u;
        for (size_t pos = 0; (pos = cs_caller.disasm.find("s_swappc_b64", pos)) != std::string::npos;
             pos += 12u) {
            ++swappc_count;
        }
        M4B_CHECK(swappc_count >= 1u, "caller s_swappc_b64 count >= 1");

        /* Ensure caller's COMPUTE_TMPRING_SIZE covers callee scratch frame if non-zero. */
        if (cs_callee.config.scratch_bytes_per_wave > 0u) {
            cs_caller.config.scratch_bytes_per_wave =
                std::max(cs_caller.config.scratch_bytes_per_wave,
                         cs_caller.config.scratch_bytes_per_wave +
                             cs_callee.config.scratch_bytes_per_wave);
        }

        NativeCompiledKernel k_caller{}, k_callee{};
        M4B_CHECK(upload_aco_shader(runner, "rt_caller_swappc", cs_caller, k_caller, err),
                  err.c_str());
        M4B_CHECK(upload_aco_shader(runner, "rt_callee_standalone", cs_callee, k_callee, err),
                  err.c_str());
        M4B_CHECK(k_callee.code_va != 0ull && (k_callee.code_va & 0xFFull) == 0ull &&
                      (k_callee.code_va >> 48) == 0ull,
                  "callee GPU VA is canonical and 256B-aligned");

        constexpr uint32_t kSlots = 16u;
        constexpr uint32_t kN = 8u;
        constexpr uint32_t kValidSlot = 5u;
        constexpr uint32_t kBias = 42u;
        NativeBuffer bt{}, barg{}, bs{}, bo{}, bp{};
        M4B_CHECK(runner.alloc_buffer(kSlots * 64u, true, bt, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(64u, true, barg, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(kN * 4u, true, bs, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(kN * 4u, true, bo, err), err.c_str());
        M4B_CHECK(runner.alloc_buffer(64u, true, bp, err), err.c_str());

        std::memcpy(barg.cpu, &kBias, sizeof(kBias));
        std::memset(bt.cpu, 0, kSlots * 64u);
        auto *ent = static_cast<uint8_t *>(bt.cpu);
        uint32_t valid_flag = 1u;
        /* Slot 5: REAL standalone callee GPU VA + arg_va + valid flag. */
        std::memcpy(ent + kValidSlot * 64u + 0u, &k_callee.code_va, 8u);
        std::memcpy(ent + kValidSlot * 64u + 8u, &barg.gpu_va, 8u);
        std::memcpy(ent + kValidSlot * 64u + 48u, &valid_flag, 4u);
        /* Slot 1: unaligned VA; Slot 2: non-canonical VA; Slot 3: sflags=0. */
        uint64_t bad_align = k_callee.code_va + 4ull;
        std::memcpy(ent + 1u * 64u + 0u, &bad_align, 8u);
        std::memcpy(ent + 1u * 64u + 48u, &valid_flag, 4u);
        uint64_t bad_canon = 0x1234000000000000ull | k_callee.code_va;
        std::memcpy(ent + 2u * 64u + 0u, &bad_canon, 8u);
        std::memcpy(ent + 2u * 64u + 48u, &valid_flag, 4u);
        std::memcpy(ent + 3u * 64u + 0u, &k_callee.code_va, 8u);

        struct FtPc { uint64_t tbl; uint64_t sl; uint64_t out; uint32_t cnt; uint32_t pad; };
        FtPc pc{bt.gpu_va, bs.gpu_va, bo.gpu_va, kN, 0u};
        std::memcpy(bp.cpu, &pc, sizeof(pc));

        uint32_t mismatches = 0u;
        /* Pass A: uniform valid wave (all 8 lanes jump to slot 5). */
        const uint32_t uniform_slots[kN] = {5u, 5u, 5u, 5u, 5u, 5u, 5u, 5u};
        std::memcpy(bs.cpu, uniform_slots, sizeof(uniform_slots));
        std::memset(bo.cpu, 0xCC, kN * 4u);
        M4B_CHECK(run_step(k_caller, bp.gpu_va, 64u, 1u), err.c_str());
        const auto *out_a = static_cast<const uint32_t *>(bo.cpu);
        for (uint32_t i = 0; i < kN; ++i) {
            const uint32_t exp = kValidSlot * 1000u + i * 7u + kBias + 0x1337u;
            if (out_a[i] != exp) {
                ++mismatches;
                std::fprintf(stderr, "  swappc uniform[%u]: got=0x%x exp=0x%x\n", i, out_a[i], exp);
            }
        }
        /* Pass B: mixed valid + invalid/unaligned/non-canonical/unbound/OOB wave. */
        const uint32_t mixed_slots[kN] = {5u, 0u, 1u, 2u, 3u, 5u, 16u, 99u};
        std::memcpy(bs.cpu, mixed_slots, sizeof(mixed_slots));
        std::memset(bo.cpu, 0xCC, kN * 4u);
        M4B_CHECK(run_step(k_caller, bp.gpu_va, 64u, 1u), err.c_str());
        const auto *out_b = static_cast<const uint32_t *>(bo.cpu);
        for (uint32_t i = 0; i < kN; ++i) {
            const uint32_t exp =
                (mixed_slots[i] == kValidSlot)
                    ? (kValidSlot * 1000u + i * 7u + kBias + 0x1337u)
                    : 0u;
            if (out_b[i] != exp) {
                ++mismatches;
                std::fprintf(stderr, "  swappc mixed[%u] (slot=%u): got=0x%x exp=0x%x\n",
                             i, mixed_slots[i], out_b[i], exp);
            }
        }

        runner.free_buffer(bt); runner.free_buffer(barg);
        runner.free_buffer(bs); runner.free_buffer(bo); runner.free_buffer(bp);
        M4B_CHECK(mismatches == 0u, "M4b_LIVE_RT_CALLEE_SWAPPC exact callee-computed values");
        std::printf("M4b_LIVE_RT_CALLEE_SWAPPC: PASS | umq=1 | callee_va=0x%llx s_swappc_b64=%u "
                    "mismatches=0 uniform+mixed=1\n",
                    (unsigned long long)k_callee.code_va, swappc_count);
        ++g_pass;
    }

    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string bvh8_bundle;
    bool compile_only = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bvh8-bundle") == 0 && i + 1 < argc)
            bvh8_bundle = argv[++i];
        else if (std::strcmp(argv[i], "--compile-only") == 0)
            compile_only = true;
    }

    if (compile_only) {
        struct radeon_info rad = {};
        nir_shader_compiler_options nopts = {};
        if (!gm_mesa_init_gfx12_target(CHIP_GFX1200, &rad, &nopts)) {
            std::fprintf(stderr, "gm_mesa_init_gfx12_target failed\n");
            return 1;
        }
        const bool ok = run_m4b_planner_regressions() && run_m4b_compile_checks(rad);
        std::printf("\nLIVE_M4B_RT_SUMMARY (compile-only): pass=%d fail=%d\n", g_pass, g_fail);
        return (ok && g_fail == 0) ? 0 : 1;
    }

    if (bvh8_bundle.empty()) {
        std::fprintf(stderr, "Usage: %s --bvh8-bundle PATH [--compile-only]\n", argv[0]);
        return 2;
    }

    gm::native::NativeComputeRunner runner;
    std::string err;
    if (!runner.init(err)) {
        std::fprintf(stderr, "runner.init failed: %s\n", err.c_str());
        return 1;
    }
    const bool ok = run_m4b_planner_regressions() && run_m4b_live_suite(runner, bvh8_bundle);
    runner.shutdown();
    std::printf("\nLIVE_M4B_RT_SUMMARY: pass=%d fail=%d\n", g_pass, g_fail);
    return (ok && g_fail == 0) ? 0 : 1;
}
