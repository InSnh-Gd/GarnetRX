/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_nir_baker.cpp - Build-time-only offline serialized-NIR baker producing
 * zero-SPIR-V GMNIRB1 bundles for Garnet's pure-native GFX12 runtime.
 *
 * Generates all canonical Class A (Metal 4 indirect/arg-summary) and Class B
 * (MLX WMMA GEMM across FP16/BF16/INT8/UINT8/FP8 E4M3/FP8 E5M2, MPS Conv2D,
 * MLFG WMMA, Spatial/Temporal Denoise) shaders directly via Mesa nir_builder
 * and nir_serialize, with strict self-audit guaranteeing zero SPIR-V magic bytes.
 */
#include "gm_mesa_aco_bridge.h"
#include "gm_nir_meta_compute.h"
#include "gm_native_nir_bundle.h"

#include <cstdio>
#include <cstring>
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

bool bake_nir(gm::native::Gmnirb1Builder &builder,
              const std::string &name,
              gm::native::Gmnirb1ShaderKind kind,
              uint64_t variant_key,
              uint32_t flags,
              nir_shader *nir) {
    if (!nir) {
        std::fprintf(stderr, "ERROR: null nir_shader for %s\n", name.c_str());
        return false;
    }
    std::vector<uint8_t> bytes;
    std::string err;
    const bool ok = gm_mesa_serialize_nir(nir, /*strip=*/true, bytes, err);
    gm::native::Gmnirb1EntryInput in;
    in.name = name;
    in.kind = kind;
    in.variant_key = variant_key;
    in.workgroup_size[0] = nir->info.workgroup_size[0];
    in.workgroup_size[1] = nir->info.workgroup_size[1];
    in.workgroup_size[2] = nir->info.workgroup_size[2];
    in.flags = flags;
    in.num_ssbos = nir->info.num_ssbos;
    in.nir_bytes = std::move(bytes);
    ralloc_free(nir);

    if (!ok) {
        std::fprintf(stderr, "ERROR: serialize failed for %s: %s\n", name.c_str(), err.c_str());
        return false;
    }
    const auto st = builder.add_entry(in);
    if (st != gm::native::Gmnirb1Status::Ok) {
        std::fprintf(stderr, "ERROR: add_entry(%s) failed: %s\n",
                     name.c_str(), gm::native::gmnirb1_status_name(st));
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    std::string out_path;
    std::string mesa_commit = GARNET_MESA_COMMIT;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--out") == 0)
            out_path = argv[++i];
        else if (std::strcmp(argv[i], "--mesa-commit") == 0)
            mesa_commit = argv[++i];
    }
    if (out_path.empty()) {
        std::fprintf(stderr, "Usage: %s --out <bundle.gmnirb1> [--mesa-commit <sha>]\n", argv[0]);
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

    /* Class A: Metal 4 pure nir_builder helpers */
    if (!bake_nir(builder, "mtl4_indirect_threads", gm::native::Gmnirb1ShaderKind::ClassA_Mtl4,
                  1u, gm::native::GMNIRB1_FLAG_NONE,
                  gm_meta_build_mtl4_indirect_threads_nir(&nir_opts))) {
        return 1;
    }
    if (!bake_nir(builder, "arg_summary", gm::native::Gmnirb1ShaderKind::ClassA_Mtl4,
                  2u, gm::native::GMNIRB1_FLAG_NONE,
                  gm_meta_build_arg_summary_nir(&nir_opts))) {
        return 1;
    }

    /* Class B: MLX WMMA 64x64 GEMM across all 6 GFX12 dtypes x {NN,NT,TN,TT} x {aligned,general} */
    struct DtSpec { gm_wmma_gemm_dtype dt; const char *tag; uint32_t extra_flags; };
    static constexpr DtSpec kDts[] = {
        {GM_WMMA_DTYPE_FP16, "f16", 0u},
        {GM_WMMA_DTYPE_BF16, "bf16", 0u},
        {GM_WMMA_DTYPE_INT8, "i8", 0u},
        {GM_WMMA_DTYPE_UINT8, "u8", 0u},
        {GM_WMMA_DTYPE_FP8_E4M3, "fp8_e4m3", gm::native::GMNIRB1_FLAG_FP8_INPUT},
        {GM_WMMA_DTYPE_FP8_E5M2, "fp8_e5m2", gm::native::GMNIRB1_FLAG_FP8_INPUT},
    };
    const uint32_t wmma_flags = gm::native::GMNIRB1_FLAG_REQUIRE_WAVE32 | gm::native::GMNIRB1_FLAG_USES_WMMA;
    for (const auto &d : kDts) {
        for (int ta = 0; ta <= 1; ++ta) {
            for (int tb = 0; tb <= 1; ++tb) {
                for (int aligned = 0; aligned <= 1; ++aligned) {
                    if (ta && aligned)
                        continue; /* aligned vectorized fast path targets NN & NT */
                    gm_mlx_wmma_nir_key key{};
                    key.dtype = d.dt;
                    key.trans_a = (ta != 0);
                    key.trans_b = (tb != 0);
                    key.aligned_64x64x32 = (aligned != 0);
                    const char *lay = (!ta && !tb) ? "nn" : (!ta && tb) ? "nt" : (ta && !tb) ? "tn" : "tt";
                    std::string ename = std::string("mlx_gemm_") + d.tag + "_" + lay +
                                        (aligned ? "_aligned" : "_general");
                    const uint64_t vkey = (static_cast<uint64_t>(d.dt) << 8u) |
                                          (static_cast<uint64_t>(ta) << 2u) |
                                          (static_cast<uint64_t>(tb) << 1u) |
                                          static_cast<uint64_t>(aligned);
                    if (!bake_nir(builder, ename, gm::native::Gmnirb1ShaderKind::ClassB_AiWmma,
                                  vkey, wmma_flags | d.extra_flags,
                                  gm_meta_build_mlx_gemm_wmma_nir(&nir_opts, key))) {
                        return 1;
                    }
                    if (!ta && aligned) {
                        key.tile_128x128 = true;
                        std::string ename128 = std::string("mlx_gemm_") + d.tag + "_" + lay + "_128x128";
                        const uint64_t vkey128 = vkey | (1ull << 16u);
                        if (!bake_nir(builder, ename128, gm::native::Gmnirb1ShaderKind::ClassB_AiWmma,
                                      vkey128, wmma_flags | d.extra_flags,
                                      gm_meta_build_mlx_gemm_wmma_nir(&nir_opts, key))) {
                            return 1;
                        }
                    }
                }
            }
        }
    }

    /* Class B: MPS Conv2D WMMA variants (FP16/BF16 x identity/relu/bias+relu/f32) */
    struct MpsSpec { bool bf16; uint32_t mode; const char *name; uint32_t extra; };
    static constexpr MpsSpec kMps[] = {
        {false, 0u, "mps_conv2d_wmma_f16", 0u},
        {false, 1u, "mps_conv2d_wmma_f16_relu", gm::native::GMNIRB1_FLAG_APPLY_RELU},
        {false, 3u, "mps_conv2d_wmma_f16_bias_relu",
         gm::native::GMNIRB1_FLAG_HAS_BIAS | gm::native::GMNIRB1_FLAG_APPLY_RELU},
        {false, 4u, "mps_conv2d_wmma_f16_f32", 0u},
        {true,  0u, "mps_conv2d_wmma_bf16", 0u},
        {true,  3u, "mps_conv2d_wmma_bf16_bias_relu",
         gm::native::GMNIRB1_FLAG_HAS_BIAS | gm::native::GMNIRB1_FLAG_APPLY_RELU},
    };
    for (const auto &m : kMps) {
        if (!bake_nir(builder, m.name, gm::native::Gmnirb1ShaderKind::ClassB_Mps,
                      (static_cast<uint64_t>(m.bf16) << 8u) | m.mode,
                      wmma_flags | m.extra,
                      gm_meta_build_mps_conv2d_wmma_nir(&nir_opts, m.bf16, m.mode))) {
            return 1;
        }
    }

    /* Class B: garnet-fx / MetalFX compute shaders (MLFG WMMA + Spatial/Temporal Denoise) */
    if (!bake_nir(builder, "mlfg_wmma_block_f16", gm::native::Gmnirb1ShaderKind::ClassB_Fx,
                  1u, wmma_flags, gm_meta_build_mlfg_wmma_block_nir(&nir_opts, false))) {
        return 1;
    }
    if (!bake_nir(builder, "mlfg_wmma_block_fp8", gm::native::Gmnirb1ShaderKind::ClassB_Fx,
                  2u, wmma_flags | gm::native::GMNIRB1_FLAG_FP8_INPUT,
                  gm_meta_build_mlfg_wmma_block_nir(&nir_opts, true))) {
        return 1;
    }
    if (!bake_nir(builder, "spatial_denoise", gm::native::Gmnirb1ShaderKind::ClassB_Fx,
                  3u, gm::native::GMNIRB1_FLAG_NONE, gm_meta_build_spatial_denoise_nir(&nir_opts))) {
        return 1;
    }
    if (!bake_nir(builder, "temporal_denoise", gm::native::Gmnirb1ShaderKind::ClassB_Fx,
                  4u, gm::native::GMNIRB1_FLAG_NONE, gm_meta_build_temporal_denoise_nir(&nir_opts))) {
        return 1;
    }

    std::vector<uint8_t> bundle_bytes;
    const auto fst = builder.finalize(bundle_bytes);
    if (fst != gm::native::Gmnirb1Status::Ok) {
        std::fprintf(stderr, "ERROR: Gmnirb1Builder::finalize failed: %s\n",
                     gm::native::gmnirb1_status_name(fst));
        return 1;
    }

    /* Strict self-audit: zero SPIR-V magic anywhere in bundle + full load round-trip */
    if (gm::native::gmnirb1_contains_spirv_magic(bundle_bytes.data(), bundle_bytes.size())) {
        std::fprintf(stderr, "FATAL: SPIR-V magic detected in baked GMNIRB1 bundle!\n");
        return 1;
    }
    gm::native::Gmnirb1Bundle verify;
    const auto vst = verify.load_from_bytes(bundle_bytes, wire_abi_hash);
    if (vst != gm::native::Gmnirb1Status::Ok || verify.entries().size() != builder.entry_count()) {
        std::fprintf(stderr, "FATAL: GMNIRB1 self-verify failed: %s\n",
                     gm::native::gmnirb1_status_name(vst));
        return 1;
    }

    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs || !ofs.write(reinterpret_cast<const char *>(bundle_bytes.data()),
                           static_cast<std::streamsize>(bundle_bytes.size()))) {
        std::fprintf(stderr, "ERROR: failed to write %s\n", out_path.c_str());
        return 1;
    }
    std::printf("GMNIRB1 BAKED: %s | entries=%zu | bytes=%zu | abi=0x%016llx | host_struct_abi=0x%016llx | commit=%s | spirv_magic=0\n",
                out_path.c_str(), builder.entry_count(), bundle_bytes.size(),
                static_cast<unsigned long long>(wire_abi_hash),
                static_cast<unsigned long long>(snap.abi_hash),
                norm_commit.c_str());
    return 0;
}
