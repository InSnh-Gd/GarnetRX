/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_tess.cpp - Host ASan+UBSan+LSan regression tests for GEO-002:
 * Decision 4 GARNET_NATIVE_TESS opt-in gate, tessellation descriptor checks,
 * factor scale NaN/Inf/negative rejection, factor buffer alignment/overflow,
 * drawPatches/drawIndexedPatches bounds, and GFX12 tess ring/reg encoding.
 */
#include "native/gm_native_mesh_tess.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

using namespace gm::native;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", msg);
    }
}

void test_decision4_gate() {
    check(!native_tess_enabled(nullptr) || std::getenv("GARNET_NATIVE_TESS") != nullptr,
          "default env unset disables tessellation");
    check(!native_tess_enabled(""), "empty env disables tessellation");
    check(!native_tess_enabled("0"), "env=0 disables tessellation");
    check(!native_tess_enabled("true"), "env=true disables tessellation");
    check(!native_tess_enabled("1 "), "env='1 ' disables tessellation");
    check(native_tess_enabled("1"), "exact env=1 enables tessellation");
    check(native_tess_ready(false, "1"), "non-WS with env=1 ready");
    check(!native_tess_ready(true, "1"), "WindowServer with env=1 always disabled");
}

void test_descriptor_and_scale() {
    TessDescriptorValidationInput in{};
    std::string err;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::Ok,
          "default maxTessellationFactor=16 accepted");
    in.max_tess_factor = 0u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "maxTessellationFactor=0 rejected");
    in.max_tess_factor = 65u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "maxTessellationFactor=65 rejected");
    in.max_tess_factor = 64u;
    in.factor_format = 1u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "non-Half factor_format rejected");
    in.factor_format = 0u;
    in.cp_index_type = 3u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid cp_index_type rejected");
    in.cp_index_type = 1u;
    in.step_function = 4u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid step_function rejected");
    in.step_function = 1u;
    in.winding = 2u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid winding rejected");
    in.winding = 1u;
    in.partition_mode = 4u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "invalid partition_mode rejected");
    in.partition_mode = 2u;
    in.input_control_points = 33u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::InvalidTessConfig,
          "input_control_points=33 rejected");
    in.input_control_points = 32u;
    check(validate_tess_descriptor_params(in, &err) == MeshTessStatus::Ok,
          "valid boundary tess descriptor accepted");

    check(validate_tess_factor_scale(0.0f, &err) == MeshTessStatus::Ok, "scale 0.0 valid");
    check(validate_tess_factor_scale(1.0f, &err) == MeshTessStatus::Ok, "scale 1.0 valid");
    check(validate_tess_factor_scale(-0.5f, &err) == MeshTessStatus::InvalidTessConfig,
          "negative scale rejected");
    check(validate_tess_factor_scale(std::numeric_limits<float>::quiet_NaN(), &err) ==
              MeshTessStatus::InvalidTessConfig,
          "NaN scale rejected");
    check(validate_tess_factor_scale(std::numeric_limits<float>::infinity(), &err) ==
              MeshTessStatus::InvalidTessConfig,
          "Inf scale rejected");
}

void test_factor_buffer_and_draw_patches() {
    std::string err;
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 16u, 16u, &err) ==
              MeshTessStatus::Ok,
          "valid aligned tess factor buffer accepted");
    check(validate_tess_factor_buffer_binding(0ull, 256u, 0u, 0u, &err) ==
              MeshTessStatus::InvalidArg,
          "null tess factor buffer VA rejected");
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 260u, 0u, &err) ==
              MeshTessStatus::InvalidArg,
          "tess factor offset > length rejected");
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 2u, 0u, &err) ==
              MeshTessStatus::MisalignedAddress,
          "unaligned tess factor offset rejected");
    check(validate_tess_factor_buffer_binding(0x100000ull, 256u, 0u, 6u, &err) ==
              MeshTessStatus::MisalignedAddress,
          "unaligned tess factor instanceStride rejected");
    check(validate_tess_factor_buffer_binding(UINT64_MAX - 7ull, 64u, 8u, 0u, &err) ==
              MeshTessStatus::InvalidArg,
          "tess factor VA+offset overflow rejected");

    TessDrawPatchesValidationInput d{};
    d.control_points_per_patch = 4u;
    d.patch_start = 0u;
    d.patch_count = 4u;
    d.instance_count = 2u;
    d.base_instance = 0u;
    d.has_patch_index_buffer = true;
    d.patch_index_va = 0x200000ull;
    d.patch_index_len = 64u;
    d.patch_index_offset = 0u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::Ok, "valid drawPatches accepted");

    d.control_points_per_patch = 0u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidTessConfig,
          "0 control points rejected");
    d.control_points_per_patch = 33u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidTessConfig,
          "33 control points rejected");
    d.control_points_per_patch = 4u;

    d.patch_start = 0x100000001ull;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "64-bit patchStart > UINT32_MAX rejected");
    d.patch_start = 0u;

    d.patch_index_len = 12u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "patchIndexBuffer too small rejected");
    d.patch_index_len = 64u;

    d.indexed_control_points = true;
    d.cp_index_va = 0x300000ull;
    d.cp_index_len = 32u;
    d.cp_index_offset = 0u;
    d.cp_index_stride = 2u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::Ok,
          "valid drawIndexedPatches accepted");
    d.cp_index_offset = 1u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::MisalignedAddress,
          "misaligned cp_index_offset rejected");
    d.cp_index_offset = 0u;
    d.has_patch_index_buffer = false;
    d.cp_index_len = 16u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "controlPointIndexBuffer too small for direct patch range rejected");
    d.has_patch_index_buffer = true;
    d.cp_index_len = 6u;
    check(validate_draw_patches_args(d, &err) == MeshTessStatus::InvalidArg,
          "controlPointIndexBuffer smaller than one patch rejected with patchIndexBuffer");
}

void test_ring_layout_and_encoded_regs() {
    gm_native_gpu_profile_t prof{};
    check(gm_native_gpu_profile_from_geometry(&prof, 0x0C0000u, 2u, 32u),
          "gpu profile from geometry OK");
    MeshTessRingLayoutRequest rreq{};
    MeshTessRingLayout rings{};
    std::string err;
    check(derive_mesh_tess_ring_layout(&prof, rreq, rings, &err) == MeshTessStatus::Ok,
          "derive_mesh_tess_ring_layout OK");
    check(rings.tess_factor_total_bytes > 0u && rings.tess_offchip_total_bytes > 0u,
          "tess factor and offchip ring sizes non-zero");

    TessPipelineConfig cfg{};
    cfg.domain = TessDomain::Tri;
    cfg.partition_mode = TessPartitionMode::Integer;
    cfg.output_winding = TessOutputWinding::TriangleCcw;
    cfg.input_control_points = 3u;
    cfg.output_control_points = 3u;
    cfg.min_tess_factor = 1.0f;
    cfg.max_tess_factor = 16.0f;
    TessEncodedRegs regs{};
    check(encode_tess_pipeline_regs(&prof, cfg, regs, &err) == MeshTessStatus::Ok,
          "encode_tess_pipeline_regs OK");
    check(regs.valid && regs.patches_per_tg > 0u, "encoded tess registers valid");
}

} // namespace

int main() {
    test_decision4_gate();
    test_descriptor_and_scale();
    test_factor_buffer_and_draw_patches();
    test_ring_layout_and_encoded_regs();
    std::printf("test_native_m3_tess: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
