/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_ai_fx.cpp - Linux/macOS ASan+UBSan host regression suite for
 * pure-native GFX12 GMNIRB1 serialized-NIR bundles, MLX/MPS WMMA recognizers &
 * planners across all 6 RDNA 4 SKUs, Metal 4 tensor/allocator/indirect helpers,
 * and garnet-fx MLFG/Denoiser dispatch planners (zero Vulkan, zero SPIR-V).
 */
#include "native/gm_native_ai_wmma.h"
#include "native/gm_native_fsr3_layout.h"
#include "native/gm_native_fx_runner.h"
#include "native/gm_native_mtl4.h"
#include "native/gm_native_nir_bundle.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define EXPECT(cond, msg)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                 \
            ++g_fail;                                                                              \
            return;                                                                                \
        }                                                                                          \
    } while (0)

gm_native_gpu_profile_t make_sku_profile(uint32_t gc_version, uint32_t cu_count) {
    gm_native_gpu_profile_t p = {};
    p.is_gfx12 = true;
    p.gc_version = gc_version;
    p.num_cu = cu_count;
    p.num_se = (cu_count > 32u) ? 4u : 2u;
    p.max_se = p.num_se;
    return p;
}

constexpr uint64_t kAiWmmaMatBytes = 64ull * 64ull * 2ull;

bool init_ai_wmma_plan_inputs(gm::native::NativeWmmaKernelMatch &match,
                              gm_native_gpu_profile_t &profile,
                              gm::native::NativeMlxGemmParams &gp,
                              gm::native::NativeWmmaDispatchInput &in) {
    using namespace gm::native;
    NativeWmmaFcFlags fcs{};
    fcs.has_explicit_fcs = true;
    NativeAirBufferSlotSummary slots{};
    slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    match = {};
    const bool matched = native_ai_wmma_match_mlx(
        "steel_gemm_fused_nt_float16_float16_bm64_bn64_bk16", fcs, slots, match);
    profile = make_sku_profile(1200u, 32u);
    gp = {};
    gp.m = 64; gp.n = 64; gp.k = 64;
    gp.lda = 64; gp.ldb = 64; gp.ldd = 64;
    gp.tiles_m = 4; gp.tiles_n = 4;
    gp.batch_ndim = 0;
    in = {};
    in.params_ptr = reinterpret_cast<const uint8_t *>(&gp);
    in.params_len = sizeof(gp);
    in.orig_grid_z = 1u;
    in.a_va = 0x10000000ull; in.a_len = kAiWmmaMatBytes;
    in.b_va = 0x20000000ull; in.b_len = kAiWmmaMatBytes;
    in.d_va = 0x30000000ull; in.d_len = kAiWmmaMatBytes;
    return matched;
}

void test_gmnirb1_cross_os_wire_abi_fingerprint() {
    using namespace gm::native;

    /* Exact golden cross-OS LP64-LE wire-format ABI hash for Mesa 27 commit 6f710eefeb64.
     * Independent of OS preprocessor defines (HAVE_LINUX_*, HAVE_AMDGPU_DARWIN) and Debug/Release. */
    constexpr uint64_t kGolden = 0x95000DEE2B8BC279ull;

    const std::string c_short = "6f710eefeb64";
    const std::string c_full = "6f710eefeb64557308b4e72cf53841be4510c399";
    const std::string c_upper_ws = "  6F710EEFEB64\t\n";

    EXPECT(gmnirb1_normalize_mesa_commit(c_short) == "6f710eefeb64", "normalize short sha");
    EXPECT(gmnirb1_normalize_mesa_commit(c_full) == "6f710eefeb64", "normalize full sha");
    EXPECT(gmnirb1_normalize_mesa_commit(c_upper_ws) == "6f710eefeb64", "normalize upper+ws sha");
    EXPECT(gmnirb1_normalize_mesa_commit("   ").empty(), "empty commit rejected");

    const uint64_t h_short = gmnirb1_compute_wire_abi_hash(c_short);
    const uint64_t h_full = gmnirb1_compute_wire_abi_hash(c_full);
    const uint64_t h_upper = gmnirb1_compute_wire_abi_hash(c_upper_ws);
    EXPECT(h_short == kGolden, "golden wire ABI hash matches independent SHA-256 vector");
    EXPECT(h_full == kGolden && h_upper == kGolden, "normalized SHAs produce identical wire ABI hash");

    /* Fail-closed: empty commit returns 0; any commit, NIR wire version, or Stage Table ABI drift changes hash */
    EXPECT(gmnirb1_compute_wire_abi_hash("") == 0u, "empty commit hash is 0 sentinel");
    EXPECT(gmnirb1_compute_wire_abi_hash("6f710eefeb65") != kGolden, "Mesa commit change drifts hash");
    EXPECT(gmnirb1_compute_wire_abi_hash(c_short, kGmnirb1NirWireVersion + 1u, kGmnirb1Gfx12StageTableAbiVer) != kGolden,
           "NIR wire version change drifts hash");
    EXPECT(gmnirb1_compute_wire_abi_hash(c_short, kGmnirb1NirWireVersion, kGmnirb1Gfx12StageTableAbiVer + 1u) != kGolden,
           "Stage Table ABI version change drifts hash");

    /* Builder rejects unset (0) ABI hash; legacy host-define hashes fail closed against wire ABI */
    {
        Gmnirb1Builder zero_b(0u, c_short);
        Gmnirb1EntryInput e;
        e.name = "probe";
        e.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
        e.nir_bytes = {0x4E, 0x49, 0x52, 0x01};
        EXPECT(zero_b.add_entry(e) == Gmnirb1Status::Ok, "add probe");
        std::vector<uint8_t> out;
        EXPECT(zero_b.finalize(out) == Gmnirb1Status::InvalidArg, "finalize rejects abi_hash == 0");

        Gmnirb1Builder valid_b(h_full, c_full);
        EXPECT(valid_b.add_entry(e) == Gmnirb1Status::Ok, "add probe to valid bundle");
        EXPECT(valid_b.finalize(out) == Gmnirb1Status::Ok, "finalize valid wire-ABI bundle");

        Gmnirb1Bundle ok_loaded;
        EXPECT(ok_loaded.load_from_bytes(out, h_short) == Gmnirb1Status::Ok, "cross-SHA wire ABI loads");
        EXPECT(ok_loaded.mesa_commit() == "6f710eefeb64", "stored commit is normalized");
        Gmnirb1Bundle auto_loaded;
        EXPECT(auto_loaded.load_from_bytes(out, 0u) == Gmnirb1Status::Ok,
               "expected=0 still verifies commit-derived wire ABI hash");
        /* Stale v1 Stage Table ABI bundle must fail closed on default production load. */
        Gmnirb1Builder stale_b(0x034D8F7670A16AC5ull, c_short);
        EXPECT(stale_b.add_entry(e) == Gmnirb1Status::Ok, "add probe to stale bundle");
        std::vector<uint8_t> stale_out;
        EXPECT(stale_b.finalize(stale_out) == Gmnirb1Status::Ok, "finalize stale v1 bundle");
        Gmnirb1Bundle stale_loaded;
        EXPECT(stale_loaded.load_from_bytes(std::move(stale_out), 0u) ==
                   Gmnirb1Status::AbiMismatch,
               "stale v1 bundle rejected with expected=0");

        /* Simulated Linux Release vs macOS Release GARNET_MESA_ABI_HASH mismatch must fail closed */
        Gmnirb1Bundle bad_linux;
        EXPECT(bad_linux.load_from_bytes(out, 0xDE6024E0690B3CF2ull) == Gmnirb1Status::AbiMismatch,
               "reject legacy Linux Release host-define hash");
        Gmnirb1Bundle bad_macos;
        EXPECT(bad_macos.load_from_bytes(out, 0xD993790FDD435CC3ull) == Gmnirb1Status::AbiMismatch,
               "reject legacy macOS Release host-define hash");
        Gmnirb1Bundle bad_commit;
        EXPECT(bad_commit.load_from_bytes(out, gmnirb1_compute_wire_abi_hash("6f710eefeb65")) ==
                   Gmnirb1Status::AbiMismatch,
               "reject different Mesa commit wire hash");
    }

    ++g_pass;
    std::printf("[PASS] test_gmnirb1_cross_os_wire_abi_fingerprint\n");
}

void test_gmnirb1_container_and_fail_closed() {
    using namespace gm::native;

    const uint64_t kAbi = gmnirb1_compute_wire_abi_hash("6f710eefeb64");
    Gmnirb1Builder b(kAbi, "6f710eefeb64");

    /* 1. Reject SPIR-V magic in payload (both LE and BE) */
    Gmnirb1EntryInput bad_spv_le;
    bad_spv_le.name = "bad_le";
    bad_spv_le.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
    bad_spv_le.nir_bytes = {0x00, 0x03, 0x02, 0x23, 0x07, 0x99};
    EXPECT(b.add_entry(bad_spv_le) == Gmnirb1Status::ForbiddenSpirvMagic, "LE SPIR-V must be rejected");

    Gmnirb1EntryInput bad_spv_be;
    bad_spv_be.name = "bad_be";
    bad_spv_be.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
    bad_spv_be.nir_bytes = {0x07, 0x23, 0x02, 0x03};
    EXPECT(b.add_entry(bad_spv_be) == Gmnirb1Status::ForbiddenSpirvMagic, "BE SPIR-V must be rejected");

    /* 2. Add valid serialized-NIR-like payloads */
    Gmnirb1EntryInput e1;
    e1.name = "mtl4_indirect_threads";
    e1.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
    e1.variant_key = 1u;
    e1.workgroup_size[0] = 1u; e1.workgroup_size[1] = 1u; e1.workgroup_size[2] = 1u;
    e1.num_ssbos = 1u;
    e1.nir_bytes = {0x4E, 0x49, 0x52, 0x01, 0x10, 0x20, 0x30, 0x40};
    EXPECT(b.add_entry(e1) == Gmnirb1Status::Ok, "add e1");
    EXPECT(b.add_entry(e1) == Gmnirb1Status::DuplicateEntry, "duplicate rejected");

    Gmnirb1EntryInput e2;
    e2.name = "mlx_gemm_f16_nt_aligned";
    e2.kind = Gmnirb1ShaderKind::ClassB_AiWmma;
    e2.variant_key = 0x103u;
    e2.workgroup_size[0] = 128u; e2.workgroup_size[1] = 1u; e2.workgroup_size[2] = 1u;
    e2.flags = GMNIRB1_FLAG_REQUIRE_WAVE32 | GMNIRB1_FLAG_USES_WMMA;
    e2.num_ssbos = 4u;
    e2.nir_bytes = {0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44, 0x55};
    EXPECT(b.add_entry(e2) == Gmnirb1Status::Ok, "add e2");

    std::vector<uint8_t> raw;
    EXPECT(b.finalize(raw) == Gmnirb1Status::Ok, "finalize");
    EXPECT(!gmnirb1_contains_spirv_magic(raw.data(), raw.size()), "bundle has 0 SPIR-V magic");

    /* 3. Round-trip load */
    Gmnirb1Bundle loaded;
    EXPECT(loaded.load_from_bytes(raw, kAbi) == Gmnirb1Status::Ok, "load valid");
    EXPECT(loaded.is_loaded(), "is_loaded");
    EXPECT(loaded.mesa_abi_hash() == kAbi, "abi hash");
    EXPECT(loaded.mesa_commit() == "6f710eefeb64", "mesa commit");
    const auto *v2 = loaded.find("mlx_gemm_f16_nt_aligned");
    EXPECT(v2 != nullptr && v2->nir_size == e2.nir_bytes.size(), "find e2");
    EXPECT(std::memcmp(v2->nir_data, e2.nir_bytes.data(), e2.nir_bytes.size()) == 0, "payload match");

    /* 4. ABI drift fail-closed */
    Gmnirb1Bundle wrong_abi;
    EXPECT(wrong_abi.load_from_bytes(raw, kAbi ^ 1ull) == Gmnirb1Status::AbiMismatch, "abi mismatch");

    /* 5. Tamper detection */
    std::vector<uint8_t> tampered = raw;
    tampered.back() ^= 0xFFu;
    Gmnirb1Bundle bad_hash;
    EXPECT(bad_hash.load_from_bytes(tampered, kAbi) == Gmnirb1Status::CorruptHash, "tamper caught");

    /* 6. Truncation rejection */
    std::vector<uint8_t> trunc(raw.begin(), raw.begin() + 64);
    EXPECT(bad_hash.load_from_bytes(trunc, kAbi) == Gmnirb1Status::TruncatedOrOverflow, "trunc caught");

    /* 7. File load + symlink O_NOFOLLOW rejection */
    const char *tmp_env = std::getenv("TMPDIR");
    std::string dir = (tmp_env && tmp_env[0]) ? std::string(tmp_env) : "/tmp";
    std::string fpath = dir + "/test_gmnirb1_" + std::to_string(::getpid()) + ".bin";
    std::string spath = dir + "/test_gmnirb1_" + std::to_string(::getpid()) + ".sym";
    {
        std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char *>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }
    Gmnirb1Bundle from_file;
    EXPECT(from_file.load_from_file(fpath, kAbi) == Gmnirb1Status::Ok, "load_from_file");
    EXPECT(Gmnirb1Bundle::probe_file_header(fpath, 0ull) == Gmnirb1Status::Ok, "probe_file_header ok (any abi)");
    EXPECT(Gmnirb1Bundle::probe_file_header(fpath, kAbi) == Gmnirb1Status::Ok, "probe_file_header ok (exact abi)");
    EXPECT(Gmnirb1Bundle::probe_file_header(fpath, kAbi ^ 1ull) == Gmnirb1Status::AbiMismatch, "probe_file_header abi mismatch");
    EXPECT(Gmnirb1Bundle::probe_file_header(fpath + ".missing", 0ull) == Gmnirb1Status::IoError, "probe_file_header missing");
    ::unlink(spath.c_str());
    if (::symlink(fpath.c_str(), spath.c_str()) == 0) {
        Gmnirb1Bundle from_sym;
        EXPECT(from_sym.load_from_file(spath, kAbi) == Gmnirb1Status::SymlinkRefused, "symlink refused");
        EXPECT(Gmnirb1Bundle::probe_file_header(spath, kAbi) == Gmnirb1Status::SymlinkRefused, "probe symlink refused");
        ::unlink(spath.c_str());
    }
    ::unlink(fpath.c_str());

    ++g_pass;
    std::printf("[PASS] test_gmnirb1_container_and_fail_closed\n");
}

void test_ai_wmma_recognizers_and_all_6_rdna4_skus() {
    using namespace gm::native;

    /* Policy checks */
    EXPECT(native_ai_wmma_enabled(false, nullptr), "default ON outside WS");
    EXPECT(native_ai_wmma_enabled(false, "1"), "explicit 1 ON");
    EXPECT(!native_ai_wmma_enabled(false, "0"), "GARNET_MLX_WMMA=0 disables");
    EXPECT(!native_ai_wmma_enabled(true, "1"), "WindowServer always OFF");

    /* MLX recognizer */
    NativeWmmaFcFlags fcs{};
    fcs.has_explicit_fcs = true;
    NativeAirBufferSlotSummary mlx_slots{};
    mlx_slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);

    NativeWmmaKernelMatch m{};
    EXPECT(native_ai_wmma_match_mlx("steel_gemm_fused_nt_float16_float16_bm64_bn64_bk16_wm2_wn2",
                                    fcs, mlx_slots, m), "match MLX NT FP16");
    EXPECT(m.eligible && !m.is_mps && m.dtype == NativeWmmaDtype::Fp16 && !m.trans_a && m.trans_b, "NT FP16 fields");

    EXPECT(native_ai_wmma_match_mlx("steel_gemm_fused_nn_bfloat16_bfloat16_bm64_bn64_bk32",
                                    fcs, mlx_slots, m), "match MLX NN BF16");
    EXPECT(m.dtype == NativeWmmaDtype::Bf16 && !m.trans_a && !m.trans_b, "NN BF16 fields");

    /* Fail-closed rejections */
    NativeWmmaFcFlags bad_fc = fcs;
    bad_fc.do_axpby = true;
    EXPECT(!native_ai_wmma_match_mlx("steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16",
                                     bad_fc, mlx_slots, m), "reject do_axpby");
    EXPECT(!native_ai_wmma_match_mlx("steel_gemm_fused_nn_float32_float32_bm64_bn64_bk16",
                                     fcs, mlx_slots, m), "reject fp32");
    NativeAirBufferSlotSummary bad_slots = mlx_slots;
    bad_slots.buffer_slot_mask |= (1u << 2u);
    EXPECT(!native_ai_wmma_match_mlx("steel_gemm_fused_nn_float16_float16_bm64_bn64_bk16",
                                     fcs, bad_slots, m), "reject extra slot 2");

    /* MPS recognizer */
    NativeAirBufferSlotSummary mps_slots{};
    mps_slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 3u) | (1u << 4u);
    NativeWmmaKernelMatch mps_m{};
    EXPECT(native_ai_wmma_match_mps("mps_conv2d_f16_bias_relu", mps_slots, mps_m), "match MPS conv2d");
    EXPECT(mps_m.is_mps && mps_m.has_bias && mps_m.apply_relu, "MPS flags");
    EXPECT(native_ai_wmma_bundle_name(mps_m, false) == "mps_conv2d_wmma_f16_bias_relu", "MPS bundle name");
    for (unsigned flags = 0; flags < 8; ++flags) {
        mps_slots.buffer_slot_mask = (flags & 2u) ? 0x1fu : 0x0fu;
        const std::string suffix = std::string((flags & 2u) ? "_bias" : "") +
                                   ((flags & 1u) ? "_relu" : "");
        const std::string name = "mps_conv2d_bf16" + suffix + ((flags & 4u) ? "_out_f32" : "");
        EXPECT(native_ai_wmma_match_mps(name, mps_slots, mps_m), "match MPS epilogue");
        EXPECT(native_ai_wmma_bundle_name(mps_m, false) ==
                   "mps_conv2d_wmma_bf16" + suffix + ((flags & 4u) ? "_f32" : ""),
               "MPS bundle keys distinguish bias, ReLU and output precision");
    }
    EXPECT(!native_ai_wmma_match_mps("mps_conv2d_bf16", mps_slots, mps_m), "reject extra MPS slot");
    EXPECT(!native_ai_wmma_match_mps("mps_conv2d_bf16_bias_relu6", mps_slots, mps_m), "reject unsupported activation");
    EXPECT(!native_ai_wmma_match_mps("other_mps_conv2d_bf16_bias", mps_slots, mps_m), "reject lookalike kernel");

    /* Verify dispatch planning across ALL 6 RDNA 4 SKUs (Navi 48 + Navi 44) */
    struct SkuDef { const char *name; uint32_t family; uint32_t cus; };
    static constexpr SkuDef kSkus[6] = {
        {"RX 9070 XT",       1201u, 64u},
        {"RX 9070",          1201u, 56u},
        {"RX 9070 GRE",      1201u, 48u},
        {"RX 9060 XT 16GB",  1200u, 32u},
        {"RX 9060 XT 8GB",   1200u, 32u},
        {"RX 9060",          1200u, 28u},
    };
    EXPECT(native_ai_wmma_match_mlx("steel_gemm_fused_nt_float16_float16_bm64_bn64_bk16",
                                    fcs, mlx_slots, m), "re-match NT FP16");

    NativeMlxGemmParams gp{};
    gp.m = 2048; gp.n = 2048; gp.k = 2048;
    gp.lda = 2048; gp.ldb = 2048; gp.ldd = 2048;
    gp.tiles_m = 32; gp.tiles_n = 32;
    gp.batch_ndim = 0;

    NativeWmmaDispatchInput din{};
    din.params_ptr = reinterpret_cast<const uint8_t *>(&gp);
    din.params_len = sizeof(gp);
    din.orig_grid_z = 1u;
    const uint64_t mat_bytes = 2048ull * 2048ull * 2ull;
    din.a_va = 0x10000000ull; din.a_len = mat_bytes;
    din.b_va = 0x20000000ull; din.b_len = mat_bytes;
    din.d_va = 0x30000000ull; din.d_len = mat_bytes;

    for (const auto &sku : kSkus) {
        gm_native_gpu_profile_t prof = make_sku_profile(sku.family, sku.cus);
        NativeWmmaDispatchPlan plan{};
        EXPECT(native_ai_wmma_plan_dispatch(m, prof, din, plan), sku.name);
        EXPECT(plan.aligned_64x64x32 && plan.tile_128x128, "2048^3 selects 128x128 fast path");
        EXPECT(plan.bundle_entry_name == "mlx_gemm_f16_nt_128x128", "128x128 bundle name");
        EXPECT(plan.groups[0] == 16u && plan.groups[1] == 16u && plan.groups[2] == 1u, "16x16x1 grid");
        EXPECT(plan.threads[0] == 256u, "256 threads/WG");
    }

    /* 64x64 aligned shape selects 64x64 4-wave aligned path */
    {
        NativeMlxGemmParams gp64 = gp;
        gp64.m = 64; gp64.n = 64; gp64.k = 64;
        gp64.lda = 64; gp64.ldb = 64; gp64.ldd = 64;
        NativeWmmaDispatchInput din64 = din;
        din64.params_ptr = reinterpret_cast<const uint8_t *>(&gp64);
        NativeWmmaDispatchPlan p64{};
        gm_native_gpu_profile_t prof9060_64 = make_sku_profile(1200u, 32u);
        EXPECT(native_ai_wmma_plan_dispatch(m, prof9060_64, din64, p64), "64^3 aligned plan");
        EXPECT(p64.aligned_64x64x32 && !p64.tile_128x128, "64^3 uses 64x64 tile");
        EXPECT(p64.bundle_entry_name == "mlx_gemm_f16_nt_aligned" && p64.threads[0] == 128u, "64^3 entry");
    }

    /* Fail-closed: aliasing D with A/B and OOB buffer length */
    gm_native_gpu_profile_t prof9060 = make_sku_profile(1200u, 32u);
    NativeWmmaDispatchPlan bad_plan{};
    NativeWmmaDispatchInput alias_in = din;
    alias_in.d_aliases_a_or_b = true;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof9060, alias_in, bad_plan), "reject aliasing");
    NativeWmmaDispatchInput short_in = din;
    short_in.d_len = mat_bytes - 2u;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof9060, short_in, bad_plan), "reject short buffer");

    ++g_pass;
    std::printf("[PASS] test_ai_wmma_recognizers_and_all_6_rdna4_skus\n");
}

void test_ai_wmma_specialization_names() {
    using namespace gm::native;
    NativeWmmaKernelMatch match{};
    NativeAirBufferSlotSummary slots{};
    slots.buffer_slot_mask = 0x1bu;
    const std::string base = "steel_gemm_fused_nn_float16_float16_bm64_bn64_bk32_wm2_wn2";
    const std::string dense = "_has_batch_n_use_out_source_n_do_axpby_n_align_M_t_align_N_n_align_K_t";
    EXPECT(native_ai_wmma_match_mlx(base + dense, {}, slots, match), "accept specialized MLX dense GEMM");
    for (const auto *suffix : {"_extra", "_has_batch_t_use_out_source_n_do_axpby_n_align_M_t_align_N_n_align_K_t",
                               "_has_batch_n_use_out_source_n_do_axpby_t_align_M_t_align_N_n_align_K_t"}) {
        EXPECT(!native_ai_wmma_match_mlx(base + suffix, {}, slots, match) && !match.eligible,
               "reject unsupported or fused MLX specialization");
    }
    ++g_pass;
    std::printf("[PASS] test_ai_wmma_specialization_names\n");
}

void test_ai_wmma_plan_va_overflow() {
    using namespace gm::native;
    NativeWmmaKernelMatch m{};
    gm_native_gpu_profile_t prof{};
    NativeMlxGemmParams gp{};
    NativeWmmaDispatchInput in{};
    EXPECT(init_ai_wmma_plan_inputs(m, prof, gp, in), "init WMMA plan fixture");
    NativeWmmaDispatchPlan plan{};
    EXPECT(native_ai_wmma_plan_dispatch(m, prof, in, plan), "valid WMMA plan");

    NativeWmmaDispatchInput bad = in;
    bad.a_va = std::numeric_limits<uint64_t>::max() - 8ull;
    bad.a_off = 16ull;
    bad.a_len = bad.a_off + kAiWmmaMatBytes;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, bad, plan), "reject VA + offset wraparound");

    bad = in;
    bad.a_va = std::numeric_limits<uint64_t>::max() - 16ull;
    bad.a_off = 0ull;
    bad.a_len = kAiWmmaMatBytes;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, bad, plan), "reject last-byte VA overflow");

    bad = in;
    bad.a_va = 1ull << 36;
    bad.a_len = 1ull << 34;
    gp.lda = 1 << 26;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, bad, plan), "reject overflowing 32-bit byte offset");
    gp.lda = 64;
    bad.a_va++;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, bad, plan), "reject unaligned half address");

    ++g_pass;
    std::printf("[PASS] test_ai_wmma_plan_va_overflow\n");
}

void test_ai_wmma_plan_overlap_with_offsets() {
    using namespace gm::native;
    NativeWmmaKernelMatch m{};
    gm_native_gpu_profile_t prof{};
    NativeMlxGemmParams gp{};
    NativeWmmaDispatchInput in{};
    EXPECT(init_ai_wmma_plan_inputs(m, prof, gp, in), "init WMMA plan fixture");
    NativeWmmaDispatchPlan plan{};
    constexpr uint64_t kBacking = 2ull * kAiWmmaMatBytes;
    constexpr uint64_t kSharedVa = 0x40000000ull;

    NativeWmmaDispatchInput overlap = in;
    overlap.a_va = kSharedVa; overlap.a_off = 0ull; overlap.a_len = kBacking;
    overlap.d_va = kSharedVa; overlap.d_off = 4096ull; overlap.d_len = kBacking;
    overlap.d_aliases_a_or_b = false;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, overlap, plan),
           "reject overlapping A/D views of one backing");

    overlap = in;
    overlap.b_va = kSharedVa; overlap.b_off = 0ull; overlap.b_len = kBacking;
    overlap.d_va = kSharedVa; overlap.d_off = 4096ull; overlap.d_len = kBacking;
    overlap.d_aliases_a_or_b = false;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, overlap, plan),
           "reject overlapping B/D views of one backing");

    overlap = in;
    overlap.a_va = kSharedVa; overlap.a_off = 0ull; overlap.a_len = kAiWmmaMatBytes;
    overlap.d_va = kSharedVa + 4096ull; overlap.d_off = 0ull; overlap.d_len = kAiWmmaMatBytes;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, overlap, plan),
           "reject overlapping numeric VA ranges");

    ++g_pass;
    std::printf("[PASS] test_ai_wmma_plan_overlap_with_offsets\n");
}

void test_ai_wmma_plan_same_backing_alias_flag() {
    using namespace gm::native;
    NativeWmmaKernelMatch m{};
    gm_native_gpu_profile_t prof{};
    NativeMlxGemmParams gp{};
    NativeWmmaDispatchInput in{};
    EXPECT(init_ai_wmma_plan_inputs(m, prof, gp, in), "init WMMA plan fixture");
    NativeWmmaDispatchPlan plan{};
    constexpr uint64_t kBacking = 2ull * kAiWmmaMatBytes;
    constexpr uint64_t kSharedVa = 0x40000000ull;

    NativeWmmaDispatchInput disjoint = in;
    disjoint.a_va = kSharedVa; disjoint.a_off = 0ull; disjoint.a_len = kBacking;
    disjoint.d_va = kSharedVa; disjoint.d_off = kAiWmmaMatBytes; disjoint.d_len = kBacking;
    disjoint.d_aliases_a_or_b = false;
    EXPECT(native_ai_wmma_plan_dispatch(m, prof, disjoint, plan),
           "accept disjoint A/D views of one backing when not flagged as aliasing");
    EXPECT(plan.aligned_64x64x32 && !plan.tile_128x128 &&
           plan.bundle_entry_name == "mlx_gemm_f16_nt_aligned" &&
           plan.a_effective_va == kSharedVa &&
           plan.d_effective_va == kSharedVa + kAiWmmaMatBytes,
           "disjoint same-backing views preserve aligned path");
    disjoint.d_aliases_a_or_b = true;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, disjoint, plan),
           "reject explicit alias flag even for disjoint same-backing views");

    ++g_pass;
    std::printf("[PASS] test_ai_wmma_plan_same_backing_alias_flag\n");
}

void test_ai_wmma_plan_batch_stride() {
    using namespace gm::native;
    NativeWmmaKernelMatch m{};
    gm_native_gpu_profile_t prof{};
    NativeMlxGemmParams gp{};
    NativeWmmaDispatchInput in{};
    EXPECT(init_ai_wmma_plan_inputs(m, prof, gp, in), "init WMMA plan fixture");
    NativeWmmaDispatchPlan plan{};

    NativeMlxGemmParams gp_batch = gp;
    gp_batch.batch_ndim = 1;
    gp_batch.batch_stride_a = 4096;
    gp_batch.batch_stride_b = 4096;
    gp_batch.batch_stride_d = 4096;
    NativeWmmaDispatchInput batch = in;
    batch.params_ptr = reinterpret_cast<const uint8_t *>(&gp_batch);
    batch.orig_grid_z = 2u;
    batch.a_len = 2ull * kAiWmmaMatBytes;
    batch.b_len = 2ull * kAiWmmaMatBytes;
    batch.d_len = 2ull * kAiWmmaMatBytes;

    EXPECT(native_ai_wmma_plan_dispatch(m, prof, batch, plan),
           "accept disjoint batched WMMA plan");
    EXPECT(plan.groups[2] == 2u && plan.push.batch_stride_d == 4096u,
           "batched WMMA plan fields");

    gp_batch.batch_stride_d = 4095;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, batch, plan),
           "reject overlapping batched D slices");

    gp_batch.batch_stride_d = 4096;
    gp_batch.batch_stride_a = -1;
    EXPECT(!native_ai_wmma_plan_dispatch(m, prof, batch, plan),
           "reject negative batch stride");

    gp_batch.batch_stride_a = 4097;
    batch.a_len = 2ull * kAiWmmaMatBytes + 2ull;
    EXPECT(native_ai_wmma_plan_dispatch(m, prof, batch, plan) && !plan.aligned_64x64x32,
           "non-vector-aligned second batch requires the general path");

    ++g_pass;
    std::printf("[PASS] test_ai_wmma_plan_batch_stride\n");
}

void test_ai_wmma_plan_bias_bounds() {
    using namespace gm::native;
    NativeWmmaKernelMatch m{};
    gm_native_gpu_profile_t prof{};
    NativeMlxGemmParams gp{};
    NativeWmmaDispatchInput in{};
    EXPECT(init_ai_wmma_plan_inputs(m, prof, gp, in), "init WMMA plan fixture");
    NativeAirBufferSlotSummary mps_slots{};
    mps_slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 3u) | (1u << 4u);
    NativeWmmaKernelMatch mps_m{};
    EXPECT(native_ai_wmma_match_mps("mps_conv2d_f16_bias_relu", mps_slots, mps_m),
           "match MPS bias kernel");
    EXPECT(mps_m.has_bias, "MPS kernel exposes bias");
    NativeWmmaDispatchPlan plan{};

    in.bias_va = 0x50000000ull;
    in.bias_len = 256ull;
    EXPECT(native_ai_wmma_plan_dispatch(mps_m, prof, in, plan), "accept valid MPS bias plan");
    EXPECT(plan.bias_effective_va == in.bias_va, "bias effective VA");

    in.bias_va = std::numeric_limits<uint64_t>::max() - 128ull;
    in.bias_len = 256ull;
    EXPECT(!native_ai_wmma_plan_dispatch(mps_m, prof, in, plan), "reject bias address overflow");

    in.bias_va = 0x30001000ull;
    in.bias_len = 256ull;
    EXPECT(!native_ai_wmma_plan_dispatch(mps_m, prof, in, plan), "reject bias overlapping D");

    in.bias_va = 0x50000002ull;
    EXPECT(!native_ai_wmma_plan_dispatch(mps_m, prof, in, plan), "reject unaligned float bias");

    ++g_pass;
    std::printf("[PASS] test_ai_wmma_plan_bias_bounds\n");
}

void test_mtl4_tensor_allocator_and_indirect() {
    using namespace gm::native;

    /* 1. 2D row-major FP16 tensor descriptor */
    const uint64_t ext2[2] = {64u, 32u};
    NativeTensorGpuDescriptor desc{};
    EXPECT(native_mtl4_build_tensor_descriptor(2u, ext2, nullptr, 16u, 0x40000000ull, 64u * 32u * 2u, desc),
           "2D fp16 tensor");
    EXPECT(desc.rank == 2u && desc.element_bytes == 2u, "rank/eb");
    EXPECT(desc.extents[0] == 64u && desc.extents[1] == 32u, "extents");
    EXPECT(desc.byte_strides[0] == 64u && desc.byte_strides[1] == 2u, "row-major byte strides");
    /* Reject too-small backing buffer & misaligned VA */
    EXPECT(!native_mtl4_build_tensor_descriptor(2u, ext2, nullptr, 16u, 0x40000000ull, 64u * 32u * 2u - 1u, desc),
           "reject short tensor buf");
    EXPECT(!native_mtl4_build_tensor_descriptor(2u, ext2, nullptr, 16u, 0x40000001ull, 64u * 32u * 2u, desc),
           "reject unaligned tensor VA");

    /* 2. Packed 4-bit tensor */
    const uint64_t ext4[2] = {16u, 32u};
    EXPECT(native_mtl4_build_tensor_descriptor(2u, ext4, nullptr, 4u, 0x50000000ull, 16u * 16u, desc),
           "4-bit packed tensor");
    EXPECT(desc.element_bytes == 0u && desc.byte_strides[0] == 16u, "4-bit stride");

    /* 3. Command allocator & argument table */
    NativeMtl4CommandAllocator alloc;
    EXPECT(alloc.init(0x60000000ull, 4096u), "init allocator");
    uint64_t va0 = 0, off0 = 0, va1 = 0, off1 = 0;
    EXPECT(alloc.allocate(32u, 16u, va0, off0) && va0 == 0x60000000ull && off0 == 0u, "alloc 0");
    EXPECT(alloc.allocate(272u, 64u, va1, off1) && off1 == 64u && va1 == 0x60000040ull, "alloc 1 aligned 64");
    EXPECT(!alloc.allocate(4096u, 16u, va1, off1), "OOM fail-closed");
    alloc.reset();
    EXPECT(alloc.used_bytes() == 0u, "reset");

    NativeMtl4ArgumentTable tbl;
    EXPECT(tbl.set_address(0u, va0) && tbl.set_address(2u, va1), "bind slots");
    EXPECT(!tbl.set_address(31u, va0), "slot 31 reserved");
    EXPECT(tbl.bound_mask() == ((1u << 0u) | (1u << 2u)), "bound mask");
    auto vas = tbl.export_buffer_vas(3u);
    EXPECT(vas.size() == 3u && vas[0] == va0 && vas[1] == 0u && vas[2] == va1, "export vas");

    /* 4. Class A mtl4_indirect_threads plan + reference math */
    const uint32_t ov[3] = {64u, 0u, 1u};
    NativeMtl4IndirectExpandPlan plan{};
    EXPECT(native_mtl4_plan_indirect_threads_expand(0x70000000ull, 0x70000100ull, ov, plan), "plan indirect");
    EXPECT(plan.bundle_entry_name == "mtl4_indirect_threads" && plan.threads[0] == 1u, "plan fields");
    EXPECT(!native_mtl4_plan_indirect_threads_expand(0x70000001ull, 0x70000100ull, ov, plan), "reject unaligned src");

    NativeMtl4DispatchThreadsIndirectArgs src{};
    src.threads_per_grid[0] = 1000u; src.threads_per_grid[1] = 17u; src.threads_per_grid[2] = 0u;
    src.threads_per_threadgroup[0] = 32u; src.threads_per_threadgroup[1] = 8u; src.threads_per_threadgroup[2] = 1u;
    auto cmd = native_mtl4_eval_indirect_threads_ref(src, ov);
    /* X: ceil(1000/64)=16 (override 64); Y: ceil(17/8)=3 (fallback local 8); Z: 0 (grid 0) */
    EXPECT(cmd.groups_x == 16u && cmd.groups_y == 3u && cmd.groups_z == 0u, "indirect ceil-div math");

    ++g_pass;
    std::printf("[PASS] test_mtl4_tensor_allocator_and_indirect\n");
}

void test_fx_runner_planners() {
    using namespace gm::native;

    gm_native_gpu_profile_t prof = make_sku_profile(1200u, 32u);
    NativeFxDispatchPlan plan{};

    NativeMlfgWmmaParams mlfg{};
    mlfg.width = 1920u; mlfg.height = 1080u;
    mlfg.layer_flags = 1u; mlfg.dequant_scale = 0.0625f;
    EXPECT(native_fx_plan_mlfg_wmma_block(prof, mlfg, false, plan), "MLFG FP16 plan");
    EXPECT(plan.bundle_entry_name == "mlfg_wmma_block_f16" && plan.require_wave32 &&
           plan.threads[0] == 32u && plan.groups[0] == (1920u * 1080u) / 16u &&
           plan.mlfg_pc.num_tiles == plan.groups[0], "MLFG FP16 grid + PC num_tiles");
    EXPECT(native_fx_plan_mlfg_wmma_block(prof, mlfg, true, plan), "MLFG FP8 plan");
    EXPECT(plan.bundle_entry_name == "mlfg_wmma_block_fp8", "MLFG FP8 entry");
    mlfg.layer_flags = 4u;
    EXPECT(!native_fx_plan_mlfg_wmma_block(prof, mlfg, false, plan), "reject unknown layer_flags");

    NativeSpatialDenoiseParams sp{};
    sp.width = 3840u; sp.height = 2160u; sp.flags = 0u; sp.luma_sigma = 0.25f;
    EXPECT(native_fx_plan_spatial_denoise(sp, plan), "spatial denoise plan");
    EXPECT(plan.bundle_entry_name == "spatial_denoise" && plan.groups[0] == 480u && plan.groups[1] == 270u,
           "4K spatial grid");
    sp.luma_sigma = -1.0f;
    EXPECT(!native_fx_plan_spatial_denoise(sp, plan), "reject non-positive sigma");

    NativeTemporalDenoiseParams tp{};
    tp.width = 1920u; tp.height = 1080u; tp.alpha = 0.15f; tp.reset = 0u;
    EXPECT(native_fx_plan_temporal_denoise(tp, plan), "temporal denoise plan");
    EXPECT(plan.bundle_entry_name == "temporal_denoise" && plan.groups[0] == 240u && plan.groups[1] == 135u,
           "1080p temporal grid");
    tp.alpha = 1.5f;
    EXPECT(!native_fx_plan_temporal_denoise(tp, plan), "reject alpha > 1");

    ++g_pass;
    std::printf("[PASS] test_fx_runner_planners\n");
}

void test_fsr3_zero_spirv_layout_and_planner() {
    using namespace gm::native;

    /* 1. Key selection bounds & subgroup policy across all 3 FSR 3.1.6 effects */
    NativeFsr3Selection sel{};
    NativeFsr3Selection bad_sel{};
    EXPECT(native_fsr3_select(NativeFsr3Effect::Upscaler, 0u, 0xC0u, sel), "select upscaler half1 wave64");
    EXPECT(sel.nir_entry_name == "fsr3:u:0:c0" && sel.meta_entry_name == "fsr3m:u:0:c0" &&
           sel.required_subgroup_size == 64u && sel.nir_entry_name.size() < 48u, "upscaler key");
    EXPECT(!native_fsr3_select(NativeFsr3Effect::Upscaler, 11u, 0u, bad_sel), "reject pass 11");
    EXPECT(!native_fsr3_select(NativeFsr3Effect::Upscaler, 0u, 0x100u, bad_sel), "reject bad opt bit");

    NativeFsr3Selection of_sel{};
    EXPECT(native_fsr3_select(NativeFsr3Effect::OpticalFlow, 4u, 0x03u, of_sel), "select opticalflow search");
    EXPECT(of_sel.nir_entry_name == "fsr3:o:4:03" && of_sel.required_subgroup_size == 64u, "of key");
    EXPECT(!native_fsr3_select(NativeFsr3Effect::OpticalFlow, 7u, 0u, bad_sel), "reject of pass 7");

    NativeFsr3Selection fi_sel{};
    EXPECT(native_fsr3_select(NativeFsr3Effect::Interpolation, 9u, 0x1Du, fi_sel), "select interp pass 9");
    EXPECT(fi_sel.nir_entry_name == "fsr3:i:9:1d" && fi_sel.required_subgroup_size == 64u, "fi key");
    EXPECT(!native_fsr3_select(NativeFsr3Effect::Interpolation, 0u, 0x02u, bad_sel), "reject reserved fi bit 1");

    /* 2. GMFL1 layout encode/decode round-trip + zero-SPIR-V + fail-closed corruption */
    NativeFsr3Layout lay{};
    lay.local_size[0] = 8u; lay.local_size[1] = 8u; lay.local_size[2] = 1u;
    lay.required_subgroup_size = 64u;
    lay.binding_count = 3u;
    lay.bindings[0].slot = 0u;
    lay.bindings[0].kind = NativeFsr3DescKind::UniformBuffer;
    lay.bindings[0].constant_bytes = 256u;
    std::snprintf(lay.bindings[0].name, sizeof(lay.bindings[0].name), "cbFSR3Upscaler");
    lay.bindings[1].slot = 1u;
    lay.bindings[1].kind = NativeFsr3DescKind::SampledImage;
    std::snprintf(lay.bindings[1].name, sizeof(lay.bindings[1].name), "r_input_color_jittered");
    lay.bindings[2].slot = 64u;
    lay.bindings[2].kind = NativeFsr3DescKind::StorageImage;
    lay.bindings[2].storage_format = NativeFsr3ImageFormat::Rgba16f;
    std::snprintf(lay.bindings[2].name, sizeof(lay.bindings[2].name), "rw_upscaled_output");

    std::vector<uint8_t> meta_bytes;
    EXPECT(native_fsr3_encode_layout(lay, meta_bytes), "encode GMFL1");
    EXPECT(!gmnirb1_contains_spirv_magic(meta_bytes.data(), meta_bytes.size()), "zero SPIR-V in GMFL1");

    NativeFsr3Layout decoded{};
    EXPECT(native_fsr3_decode_layout(meta_bytes.data(), meta_bytes.size(), decoded), "decode GMFL1");
    EXPECT(decoded.local_size[0] == 8u && decoded.local_size[1] == 8u && decoded.required_subgroup_size == 64u &&
           decoded.binding_count == 3u && decoded.bindings[2].slot == 64u &&
           decoded.bindings[2].storage_format == NativeFsr3ImageFormat::Rgba16f &&
           std::string(decoded.bindings[0].name) == "cbFSR3Upscaler", "decoded layout parity");

    /* Truncated / bad-magic GMFL1 fails closed */
    EXPECT(!native_fsr3_decode_layout(meta_bytes.data(), meta_bytes.size() - 1u, decoded), "reject truncated GMFL1");
    std::vector<uint8_t> bad_magic = meta_bytes;
    bad_magic[0] = 'X';
    EXPECT(!native_fsr3_decode_layout(bad_magic.data(), bad_magic.size(), decoded), "reject bad GMFL1 magic");

    /* 3. End-to-end GMNIRB1 bundle with ClassB_Fx NIR + ClassB_FxMeta layout + optical_search_wave override */
    const uint64_t kFsrAbi = gmnirb1_compute_wire_abi_hash("6f710eefeb64557308b4e72cf53841be4510c399");
    Gmnirb1Builder b(kFsrAbi, "6f710eefeb64557308b4e72cf53841be4510c399");
    Gmnirb1EntryInput nir_in{};
    nir_in.name = of_sel.nir_entry_name;
    nir_in.kind = Gmnirb1ShaderKind::ClassB_Fx;
    nir_in.variant_key = of_sel.variant_key;
    nir_in.workgroup_size[0] = 8u; nir_in.workgroup_size[1] = 8u; nir_in.workgroup_size[2] = 1u;
    nir_in.flags = GMNIRB1_FLAG_REQUIRE_WAVE64;
    nir_in.nir_bytes = {'N', 'I', 'R', 'F', 'S', 'R', '3', 1, 2, 3};
    EXPECT(b.add_entry(nir_in) == Gmnirb1Status::Ok, "add ClassB_Fx NIR");

    Gmnirb1EntryInput meta_in{};
    meta_in.name = of_sel.meta_entry_name;
    meta_in.kind = Gmnirb1ShaderKind::ClassB_FxMeta;
    meta_in.variant_key = of_sel.variant_key;
    meta_in.workgroup_size[0] = 8u; meta_in.workgroup_size[1] = 8u; meta_in.workgroup_size[2] = 1u;
    meta_in.nir_bytes = meta_bytes;
    EXPECT(b.add_entry(meta_in) == Gmnirb1Status::Ok, "add ClassB_FxMeta");

    std::vector<uint8_t> blob;
    EXPECT(b.finalize(blob) == Gmnirb1Status::Ok, "finalize fsr3 bundle");
    EXPECT(!gmnirb1_contains_spirv_magic(blob.data(), blob.size()), "zero SPIR-V in fsr3 bundle");

    Gmnirb1Bundle loaded;
    EXPECT(loaded.load_from_bytes(blob, kFsrAbi) == Gmnirb1Status::Ok, "load fsr3 bundle");

    const uint32_t groups[3] = {120u, 68u, 1u};
    NativeFsr3DispatchPlan plan{};
    EXPECT(native_fsr3_plan_dispatch(loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, groups, 0u, plan),
           "plan OF pass 4 wave64 default");
    EXPECT(plan.required_subgroup_size == 64u && plan.nir_entry != nullptr &&
           plan.layout.binding_count == 3u && plan.groups[0] == 120u, "plan wave64 fields");

    /* optical_search_wave = 32 and 64 overrides on OpticalFlow pass 4 */
    EXPECT(native_fsr3_plan_dispatch(loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, groups, 32u, plan),
           "plan OF pass 4 wave32 override");
    EXPECT(plan.required_subgroup_size == 32u, "optical_search_wave=32 honored");
    EXPECT(native_fsr3_plan_dispatch(loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, groups, 64u, plan),
           "plan OF pass 4 wave64 override");
    EXPECT(plan.required_subgroup_size == 64u, "optical_search_wave=64 honored");

    /* Fail-closed: conflicting WAVE32|WAVE64 flags & TOC/GMFL1 workgroup mismatch */
    {
        Gmnirb1Builder b_bad(kFsrAbi, "6f710eefeb64");
        Gmnirb1EntryInput bad_nir = nir_in;
        bad_nir.flags = GMNIRB1_FLAG_REQUIRE_WAVE32 | GMNIRB1_FLAG_REQUIRE_WAVE64;
        EXPECT(b_bad.add_entry(bad_nir) == Gmnirb1Status::Ok, "add conflicting flags nir");
        EXPECT(b_bad.add_entry(meta_in) == Gmnirb1Status::Ok, "add meta for conflicting flags");
        std::vector<uint8_t> bad_blob;
        EXPECT(b_bad.finalize(bad_blob) == Gmnirb1Status::Ok, "finalize conflicting flags");
        Gmnirb1Bundle bad_loaded;
        EXPECT(bad_loaded.load_from_bytes(bad_blob, kFsrAbi) == Gmnirb1Status::Ok, "load conflicting flags");
        EXPECT(!native_fsr3_plan_dispatch(bad_loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, groups, 0u, plan),
               "reject conflicting WAVE32|WAVE64 flags");

        Gmnirb1Builder b_wg(kFsrAbi, "6f710eefeb64");
        Gmnirb1EntryInput wg_nir = nir_in;
        wg_nir.workgroup_size[0] = 16u;
        EXPECT(b_wg.add_entry(wg_nir) == Gmnirb1Status::Ok, "add mismatched wg nir");
        EXPECT(b_wg.add_entry(meta_in) == Gmnirb1Status::Ok, "add meta for mismatched wg");
        std::vector<uint8_t> wg_blob;
        EXPECT(b_wg.finalize(wg_blob) == Gmnirb1Status::Ok, "finalize mismatched wg");
        Gmnirb1Bundle wg_loaded;
        EXPECT(wg_loaded.load_from_bytes(wg_blob, kFsrAbi) == Gmnirb1Status::Ok, "load mismatched wg");
        EXPECT(!native_fsr3_plan_dispatch(wg_loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, groups, 0u, plan),
               "reject TOC vs GMFL1 workgroup mismatch");
    }

    /* Reject zero groups & invalid optical_search_wave */
    const uint32_t bad_groups[3] = {0u, 68u, 1u};
    EXPECT(!native_fsr3_plan_dispatch(loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, bad_groups, 0u, plan),
           "reject zero groups");
    EXPECT(!native_fsr3_plan_dispatch(loaded, NativeFsr3Effect::OpticalFlow, 4u, 0x03u, groups, 16u, plan),
           "reject invalid wave size");

    ++g_pass;
    std::printf("[PASS] test_fsr3_zero_spirv_layout_and_planner\n");
}

void test_fx_temporal_reset_and_param_bounds() {
    using namespace gm::native;
    NativeSpatialDenoiseParams sp{};
    NativeFxDispatchPlan plan{};
    sp.width = 64u; sp.height = 64u; sp.luma_sigma = 0.1f;
    EXPECT(native_fx_plan_spatial_denoise(sp, plan), "valid spatial denoise");
    sp.width = 0u;
    EXPECT(!native_fx_plan_spatial_denoise(sp, plan), "reject zero width spatial denoise");
    sp.width = 64u; sp.luma_sigma = -0.1f;
    EXPECT(!native_fx_plan_spatial_denoise(sp, plan), "reject negative luma_sigma");
    sp.luma_sigma = std::numeric_limits<float>::quiet_NaN();
    EXPECT(!native_fx_plan_spatial_denoise(sp, plan), "reject NaN luma_sigma");

    NativeTemporalDenoiseParams tp{};
    tp.width = 128u; tp.height = 72u; tp.alpha = 0.2f; tp.reset = 1u;
    EXPECT(native_fx_plan_temporal_denoise(tp, plan), "valid temporal denoise reset=1");
    tp.reset = 0u;
    EXPECT(native_fx_plan_temporal_denoise(tp, plan), "valid temporal denoise reset=0");
    tp.alpha = 1.5f;
    EXPECT(!native_fx_plan_temporal_denoise(tp, plan), "reject alpha > 1.0");
    tp.alpha = -0.1f;
    EXPECT(!native_fx_plan_temporal_denoise(tp, plan), "reject alpha < 0.0");
    tp.alpha = std::numeric_limits<float>::infinity();
    EXPECT(!native_fx_plan_temporal_denoise(tp, plan), "reject Inf alpha");

    /* Missing GMNIRB1 bundle entry lookup fails closed. */
    Gmnirb1Bundle empty;
    EXPECT(empty.find("missing_fx_shader") == nullptr,
           "missing GMNIRB1 entry returns nullptr");
    ++g_pass;
    std::printf("[PASS] test_fx_temporal_reset_and_param_bounds\n");
}

void test_mps_gemm_native_matching_and_planning() {
    using namespace gm::native;
    NativeAirBufferSlotSummary slots{};
    slots.buffer_slot_mask = 0x1fu;
    NativeWmmaKernelMatch match{};

    EXPECT(native_ai_wmma_match_mps_gemm("MatrixMultiplyNN", slots, match) &&
               match.eligible && match.is_mps_gemm && match.dtype == NativeWmmaDtype::Fp32 &&
               !match.trans_a && !match.trans_b && match.output_fp32,
           "match Apple FP32 MatrixMultiplyNN");
    EXPECT(native_ai_wmma_match_mps_gemm("MatrixMultiplyTT_unaligned", slots, match) &&
               match.dtype == NativeWmmaDtype::Fp32 && match.trans_a && match.trans_b,
           "match Apple FP32 MatrixMultiplyTT_unaligned");
    EXPECT(native_ai_wmma_match_mps_gemm("f16MatrixMultiplyNN_aligned", slots, match) &&
               match.dtype == NativeWmmaDtype::Fp16 && !match.output_fp32,
           "match Apple FP16 f16MatrixMultiplyNN_aligned");
    EXPECT(native_ai_wmma_match_mps_gemm("f1632MatrixMultiplyNT_aligned", slots, match) &&
               match.dtype == NativeWmmaDtype::Fp16 && !match.trans_a && match.trans_b &&
               match.output_fp32,
           "match Apple F1632 f1632MatrixMultiplyNT_aligned");
    EXPECT(native_ai_wmma_match_mps_gemm("bf16MatrixMultiplyTN", slots, match) &&
               match.dtype == NativeWmmaDtype::Bf16 && match.trans_a && !match.trans_b,
           "match Apple BF16 bf16MatrixMultiplyTN");
    EXPECT(native_ai_wmma_match_mps_gemm("i8MatrixMultiplyNN_aligned", slots, match) &&
               match.dtype == NativeWmmaDtype::Int8 && match.output_fp32,
           "match Apple INT8 i8MatrixMultiplyNN_aligned");
    EXPECT(!native_ai_wmma_match_mps_gemm("MatrixMultiplyA14X", slots, match),
           "reject non-standard Apple kernel");
    slots.texture_count = 1u;
    EXPECT(!native_ai_wmma_match_mps_gemm("MatrixMultiplyNN", slots, match),
           "reject kernel with textures");
    slots.texture_count = 0u;

    gm_native_gpu_profile_t prof = make_sku_profile(1200u, 32u);
    NativeMpsGemmParams mp{};
    mp.result_cols = 2048u;
    mp.result_rows = 2048u;
    mp.inner_dim = 2048u;
    mp.ldb_bytes = 2048u * 4u;
    mp.lda_bytes = 2048u * 4u;
    mp.ldc_bytes = 2048u * 4u;
    mp.ldd_bytes = 2048u * 4u;
    mp.alpha = 1.0f;
    mp.beta = 0.0f;

    NativeWmmaDispatchInput in{};
    in.params_ptr = reinterpret_cast<const uint8_t *>(&mp);
    in.params_len = sizeof(mp);
    in.orig_grid_x = 16u;
    in.orig_grid_y = 32u;
    in.orig_grid_z = 1u;
    in.a_va = 0x10000000ull; in.a_len = 2048ull * 2048ull * 4ull;
    in.b_va = 0x20000000ull; in.b_len = 2048ull * 2048ull * 4ull;
    in.d_va = 0x30000000ull; in.d_len = 2048ull * 2048ull * 4ull;

    EXPECT(native_ai_wmma_match_mps_gemm("MatrixMultiplyNN", slots, match), "re-match FP32 NN");
    NativeWmmaDispatchPlan plan{};
    EXPECT(native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in, plan), "plan FP32 2048^3");
    EXPECT(plan.tile_128x128 && plan.aligned_64x64x32 &&
               plan.bundle_entry_name == "mps_sgemm_fp32_nn_128x128" &&
               plan.groups[0] == 16u && plan.groups[1] == 16u && plan.groups[2] == 1u &&
               plan.threads[0] == 256u && plan.push.m == 2048u && plan.push.n == 2048u &&
               plan.push.k == 2048u && plan.push.lda == 2048u && plan.push.ldb == 2048u,
           "FP32 128x128 plan fields");

    /* Unaligned FP32 -> 64x64 general exact SGEMM */
    NativeMpsGemmParams mp_un = mp;
    mp_un.result_rows = 100u; mp_un.result_cols = 150u; mp_un.inner_dim = 45u;
    mp_un.lda_bytes = 45u * 4u; mp_un.ldb_bytes = 150u * 4u; mp_un.ldd_bytes = 150u * 4u;
    NativeWmmaDispatchInput in_un = in;
    in_un.params_ptr = reinterpret_cast<const uint8_t *>(&mp_un);
    EXPECT(native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in_un, plan), "plan unaligned FP32");
    EXPECT(!plan.tile_128x128 && !plan.aligned_64x64x32 &&
               plan.bundle_entry_name == "mps_sgemm_fp32_nn_general" &&
               plan.groups[0] == 3u && plan.groups[1] == 2u && plan.threads[0] == 256u,
           "FP32 64x64 general plan fields");

    /* FP16 2048^3 -> 128x128 WMMA */
    EXPECT(native_ai_wmma_match_mps_gemm("f16MatrixMultiplyNN_aligned", slots, match), "match FP16 NN");
    NativeMpsGemmParams mp16 = mp;
    mp16.lda_bytes = 2048u * 2u; mp16.ldb_bytes = 2048u * 2u; mp16.ldd_bytes = 2048u * 2u;
    NativeWmmaDispatchInput in16 = in;
    in16.params_ptr = reinterpret_cast<const uint8_t *>(&mp16);
    EXPECT(native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "plan FP16 2048^3");
    EXPECT(plan.tile_128x128 && plan.aligned_64x64x32 &&
               plan.bundle_entry_name == "mlx_gemm_f16_nn_128x128" &&
               plan.groups[0] == 16u && plan.groups[1] == 16u && plan.threads[0] == 256u,
           "FP16 128x128 WMMA plan fields");

    /* 64-CU Navi 48 occupancy scaling: 1024^3 (64 tiles < 128) uses 64x64; 2048^3 (256 >= 128) uses 128x128. */
    gm_native_gpu_profile_t prof64 = prof;
    prof64.num_cu = 64u;
    NativeMpsGemmParams mp1024 = mp16;
    mp1024.result_rows = 1024u; mp1024.result_cols = 1024u; mp1024.inner_dim = 1024u;
    mp1024.lda_bytes = 1024u * 2u; mp1024.ldb_bytes = 1024u * 2u; mp1024.ldd_bytes = 1024u * 2u;
    NativeWmmaDispatchInput in1024 = in16;
    in1024.params_ptr = reinterpret_cast<const uint8_t *>(&mp1024);
    EXPECT(native_ai_wmma_plan_mps_gemm_dispatch(match, prof64, in1024, plan), "plan 64-CU FP16 1024^3");
    EXPECT(!plan.tile_128x128 && plan.aligned_64x64x32, "64-CU 1024^3 selects 64x64 tile");
    EXPECT(native_ai_wmma_plan_mps_gemm_dispatch(match, prof64, in16, plan), "plan 64-CU FP16 2048^3");
    EXPECT(plan.tile_128x128 && plan.aligned_64x64x32, "64-CU 2048^3 selects 128x128 tile");

    /* Fail-closed checks: alpha != 1, beta != 0, M < 16, batch > 1, misaligned stride, aliasing */
    NativeMpsGemmParams mp_bad = mp16;
    mp_bad.alpha = 2.0f;
    in16.params_ptr = reinterpret_cast<const uint8_t *>(&mp_bad);
    EXPECT(!native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "reject alpha != 1");
    mp_bad = mp16; mp_bad.beta = 0.5f;
    EXPECT(!native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "reject beta != 0");
    mp_bad = mp16; mp_bad.result_rows = 8u;
    EXPECT(!native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "reject M < 16");
    mp_bad = mp16; mp_bad.lda_bytes = 2048u * 2u + 1u;
    EXPECT(!native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "reject odd byte stride");
    in16.params_ptr = reinterpret_cast<const uint8_t *>(&mp16);
    in16.orig_grid_z = 2u;
    EXPECT(!native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "reject batched z > 1");
    in16.orig_grid_z = 1u; in16.d_aliases_a_or_b = true;
    EXPECT(!native_ai_wmma_plan_mps_gemm_dispatch(match, prof, in16, plan), "reject aliasing");

    ++g_pass;
    std::printf("[PASS] test_mps_gemm_native_matching_and_planning\n");
}

void write_u32_le(uint8_t *buf, size_t off, uint32_t v) {
    std::memcpy(buf + off, &v, sizeof(v));
}

void write_i32_le(uint8_t *buf, size_t off, int32_t v) {
    std::memcpy(buf + off, &v, sizeof(v));
}

void test_mps_nhwc_conv2d_policy_and_planning() {
    using namespace gm::native;

    /* 1. Name matching (raw + Itanium-mangled) */
    EXPECT(native_ai_wmma_is_mps_conv2d_name("AMDConvolution::ndArrayConvolution2DAMD_NHWC"),
           "match raw MPS Conv2D NHWC name");
    EXPECT(native_ai_wmma_is_mps_conv2d_name("ndArrayConvolution2DAMD_NHWC"),
           "match base MPS Conv2D NHWC name");
    EXPECT(native_ai_wmma_is_mps_conv2d_name("_ZN14AMDConvolution28ndArrayConvolution2DAMD_NHWCEv"),
           "match Itanium-mangled MPS Conv2D NHWC name");
    EXPECT(native_ai_wmma_is_mps_conv2d_name("_ZN14AMDConvolution28ndArrayConvolution2DAMD_NHWCIffEET_v"),
           "match templated Itanium-mangled MPS Conv2D NHWC name");
    EXPECT(!native_ai_wmma_is_mps_conv2d_name("AMDConvolution::ndArrayConvolution2DAMD_NCHW"),
           "reject NCHW name");
    EXPECT(!native_ai_wmma_is_mps_conv2d_name("other_conv2d"), "reject unrelated kernel");

    /* 2. Policy & env kill-switches */
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, nullptr, nullptr) == NativeMpsConv2dMode::Fp32Split,
           "default ON 3-term BF16 split outside WS");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "", nullptr) == NativeMpsConv2dMode::Fp32Split,
           "empty env defaults to split");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "1", nullptr) == NativeMpsConv2dMode::Fp32Split,
           "GARNET_MPS_WMMA=1 selects split");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "split", nullptr) == NativeMpsConv2dMode::Fp32Split,
           "GARNET_MPS_WMMA=split selects split");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "2", nullptr) == NativeMpsConv2dMode::Bf16Fast,
           "GARNET_MPS_WMMA=2 selects 1-pass BF16");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "fast", nullptr) == NativeMpsConv2dMode::Bf16Fast,
           "GARNET_MPS_WMMA=fast selects 1-pass BF16");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "bf16", nullptr) == NativeMpsConv2dMode::Bf16Fast,
           "GARNET_MPS_WMMA=bf16 selects 1-pass BF16");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "0", nullptr) == NativeMpsConv2dMode::Off,
           "GARNET_MPS_WMMA=0 disables");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "off", nullptr) == NativeMpsConv2dMode::Off,
           "GARNET_MPS_WMMA=off disables");
    EXPECT(native_ai_wmma_mps_conv2d_mode(true, "1", nullptr) == NativeMpsConv2dMode::Off,
           "WindowServer always OFF");
    EXPECT(native_ai_wmma_mps_conv2d_mode(true, "2", nullptr) == NativeMpsConv2dMode::Off,
           "WindowServer always OFF even with bf16");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, nullptr, "exact") == NativeMpsConv2dMode::Off,
           "GARNET_MPS_FP32_MODE=exact disables split FP32 Conv2D");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "1", "exact") == NativeMpsConv2dMode::Off,
           "GARNET_MPS_FP32_MODE=exact overrides GARNET_MPS_WMMA=1");
    EXPECT(native_ai_wmma_mps_conv2d_mode(false, "bogus", nullptr) == NativeMpsConv2dMode::Off,
           "unknown env fails closed");

    /* 3. Valid dispatch planning: 3x3 IC=32 (path 1), 1x1 (path 0), 3x3 IC=3 (path 2), all epilogues */
    gm_native_gpu_profile_t prof = make_sku_profile(1200u, 32u);
    auto make_buf26 = [](uint32_t ic, uint32_t oc, uint32_t iw, uint32_t ih,
                         uint32_t ow, uint32_t oh, uint32_t kw, uint32_t kh,
                         uint32_t stride, int32_t pad, uint32_t tiles0, uint32_t tiles1) {
        std::vector<uint8_t> b(192u, 0u);
        write_u32_le(b.data(), 0u, ic);
        write_u32_le(b.data(), 4u, oc);
        write_u32_le(b.data(), 8u, ic);              /* src_stride_x */
        write_u32_le(b.data(), 12u, oc);             /* dst_stride_x */
        write_u32_le(b.data(), 16u, oc);             /* wt_stride_ic */
        write_u32_le(b.data(), 24u, iw);
        write_u32_le(b.data(), 28u, ih);
        write_u32_le(b.data(), 32u, ow);
        write_u32_le(b.data(), 36u, oh);
        write_u32_le(b.data(), 40u, kw);
        write_u32_le(b.data(), 44u, kh);
        write_u32_le(b.data(), 48u, ic * oc);        /* wt_stride_k */
        write_u32_le(b.data(), 52u, stride);
        write_i32_le(b.data(), 64u, pad);
        write_i32_le(b.data(), 68u, pad);
        write_u32_le(b.data(), 96u, ow * oh);        /* fastdiv_hw */
        write_u32_le(b.data(), 144u, tiles0);
        write_u32_le(b.data(), 160u, tiles1);
        return b;
    };
    auto make_buf23 = [](uint32_t oc, uint32_t ow, uint8_t epilogue) {
        std::vector<uint8_t> b(384u, 0u);
        write_u32_le(b.data(), 192u, 1u);            /* bias_stride_c */
        if (epilogue == 4u) {
            write_u32_le(b.data(), 272u, 1u);        /* res_stride_c */
            write_u32_le(b.data(), 276u, oc);        /* res_stride_x */
            write_u32_le(b.data(), 280u, ow * oc);   /* res_stride_y */
            write_u32_le(b.data(), 352u, 1u);        /* out_stride_c */
            write_u32_le(b.data(), 356u, oc);        /* out_stride_x */
            write_u32_le(b.data(), 360u, ow * oc);   /* out_stride_y */
        } else if (epilogue == 5u) {
            write_u32_le(b.data(), 32u, 1u);         /* res_stride_c */
            write_u32_le(b.data(), 36u, oc);         /* res_stride_x */
            write_u32_le(b.data(), 40u, ow * oc);    /* res_stride_y */
            write_u32_le(b.data(), 272u, 1u);        /* out_stride_c */
            write_u32_le(b.data(), 276u, oc);        /* out_stride_x */
            write_u32_le(b.data(), 280u, ow * oc);   /* out_stride_y */
        } else {
            write_u32_le(b.data(), 272u, 1u);
            write_u32_le(b.data(), 276u, oc);
            write_u32_le(b.data(), 280u, ow * oc);
        }
        return b;
    };

    /* 3a: 3x3 IC=32 OC=64 28x28 stride 1 pad -1 (path 1 = KxK IC%16==0) across all 7 epilogues */
    auto b26_kxk = make_buf26(32u, 64u, 28u, 28u, 28u, 28u, 3u, 3u, 1u, -1, 16u, 1u);
    for (uint8_t epi = 0u; epi <= 6u; ++epi) {
        NativeMpsConv2dProof proof{};
        proof.eligible = 1u;
        proof.conv_kind = static_cast<uint8_t>(NativeMpsConv2dKind::KxKStride1);
        proof.epilogue = epi;
        proof.has_buf23 = (epi != 0u) ? 1u : 0u;
        proof.uses_2d_tiles = 1u;
        proof.tile_n_shift = 5u; /* tileN=32 -> orig_grid_y = 64/32 = 2 */
        proof.src_slot = 29;
        proof.wt_slot = 28;
        proof.out_slot = (epi == 0u) ? 27 : ((epi == 4u) ? 4 : 3);
        proof.bias_slot = (epi == 0u) ? -1 : 2;
        proof.res_slot = (epi == 4u) ? 3 : ((epi == 5u) ? 0 : -1);
        proof.buf23_min_bytes = (epi == 0u) ? 0u : ((epi == 4u) ? 364u : 284u);

        auto b23 = make_buf23(64u, 28u, epi);
        NativeMpsConv2dDispatchInput cin{};
        cin.buf26 = b26_kxk.data(); cin.buf26_len = b26_kxk.size();
        cin.buf23 = (epi != 0u) ? b23.data() : nullptr;
        cin.buf23_len = (epi != 0u) ? b23.size() : 0u;
        cin.orig_grid_y = 2u; cin.orig_grid_z = 16u;
        cin.src_va = 0x10000000ull; cin.src_len = 28ull * 28ull * 32ull * 4ull;
        cin.wt_va  = 0x20000000ull; cin.wt_len  = 9ull * 32ull * 64ull * 4ull;
        cin.out_va = 0x30000000ull; cin.out_len = 28ull * 28ull * 64ull * 4ull;
        cin.bias_va = 0x40000000ull; cin.bias_len = 64ull * 4ull;
        cin.res_va  = 0x50000000ull; cin.res_len  = 28ull * 28ull * 64ull * 4ull;

        NativeMpsConv2dDispatchPlan plan{};
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, cin, plan),
               "plan KxK IC16 split epilogue");
        EXPECT(plan.split_bf16 && plan.conv_path == 1u && plan.epilogue == epi, "path1 split fields");
        EXPECT(plan.groups[0] == (28u * 28u + 63u) / 64u && plan.groups[1] == 1u && plan.groups[2] == 1u,
               "Conv2D grid dims");
        EXPECT(plan.threads[0] == 128u && plan.push.k_total == 9u * 32u && plan.push.m_total == 28u * 28u,
               "Conv2D PC k_total/m_total");
        EXPECT(plan.push.pad_off_x == -1 && plan.push.pad_off_y == -1, "signed pad offsets");
        EXPECT((plan.push.flags & 2u) != 0u && ((plan.push.flags >> 4u) & 0xFu) == epi, "PC flags");

        /* 1-pass BF16 mode */
        NativeMpsConv2dDispatchPlan fast_plan{};
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Bf16Fast, prof, cin, fast_plan),
               "plan KxK IC16 bf16 fast");
        EXPECT(!fast_plan.split_bf16 && (fast_plan.push.flags & 2u) == 0u, "bf16 fast flags");

        /* In-place 1:1 residual allowed for epilogues 4 & 5; offset aliasing rejected */
        if (epi == 4u || epi == 5u) {
            NativeMpsConv2dDispatchInput inp = cin;
            inp.res_va = cin.out_va; inp.res_off = cin.out_off; inp.res_len = cin.out_len;
            EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, inp, plan),
                   "allow exact 1:1 in-place residual");
            inp.res_off = 4u; inp.res_len = cin.out_len + 4u;
            EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, inp, plan),
                   "reject shifted residual overlap");
        }
    }

    /* 3b: 1x1 path (conv_path == 0) & general KxK IC=3 (conv_path == 2) */
    {
        auto b26_1x1 = make_buf26(64u, 128u, 14u, 14u, 14u, 14u, 1u, 1u, 1u, 0, 8u, 1u);
        NativeMpsConv2dProof p1{};
        p1.eligible = 1u; p1.conv_kind = 1u; p1.epilogue = 0u;
        p1.reads_fastdiv_hw = 1u; p1.reads_in_dims = 1u;
        p1.src_slot = 29; p1.wt_slot = 28; p1.out_slot = 27;
        NativeMpsConv2dDispatchInput cin{};
        cin.buf26 = b26_1x1.data(); cin.buf26_len = b26_1x1.size();
        cin.orig_grid_y = 4u; cin.orig_grid_z = 8u;
        cin.src_va = 0x10000000ull; cin.src_len = 14ull * 14ull * 64ull * 4ull;
        cin.wt_va  = 0x20000000ull; cin.wt_len  = 64ull * 128ull * 4ull;
        cin.out_va = 0x30000000ull; cin.out_len = 14ull * 14ull * 128ull * 4ull;
        NativeMpsConv2dDispatchPlan plan{};
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(p1, NativeMpsConv2dMode::Fp32Split, prof, cin, plan),
               "plan 1x1 path 0");
        EXPECT(plan.conv_path == 0u && plan.variant_name == "mps_nhwc_conv2d_split_p0_e0", "path 0 variant");

        auto b26_ic3 = make_buf26(3u, 32u, 224u, 224u, 112u, 112u, 3u, 3u, 2u, -1, 64u, 1u);
        NativeMpsConv2dProof p2{};
        p2.eligible = 1u; p2.conv_kind = 3u; p2.epilogue = 0u;
        p2.src_slot = 29; p2.wt_slot = 28; p2.out_slot = 27;
        NativeMpsConv2dDispatchInput cin2{};
        cin2.buf26 = b26_ic3.data(); cin2.buf26_len = b26_ic3.size();
        cin2.orig_grid_y = 1u; cin2.orig_grid_z = 64u;
        cin2.src_va = 0x10000000ull; cin2.src_len = 224ull * 224ull * 3ull * 4ull;
        cin2.wt_va  = 0x20000000ull; cin2.wt_len  = 9ull * 3ull * 32ull * 4ull;
        cin2.out_va = 0x30000000ull; cin2.out_len = 112ull * 112ull * 32ull * 4ull;
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(p2, NativeMpsConv2dMode::Fp32Split, prof, cin2, plan),
               "plan strided KxK IC=3 path 2");
        EXPECT(plan.conv_path == 2u && plan.push.stride_x == 2u && plan.push.stride_y == 2u &&
                   plan.push.k_total == 27u && plan.variant_name == "mps_nhwc_conv2d_split_p2_e0",
               "path 2 strided fields");
    }

    /* 4. Fail-closed rejections */
    {
        NativeMpsConv2dProof proof{};
        proof.eligible = 1u; proof.conv_kind = 2u; proof.epilogue = 1u;
        proof.has_buf23 = 1u; proof.uses_2d_tiles = 1u; proof.tile_n_shift = 5u;
        proof.src_slot = 29; proof.wt_slot = 28; proof.out_slot = 3; proof.bias_slot = 2;
        proof.buf23_min_bytes = 284u;
        auto b23 = make_buf23(64u, 28u, 1u);
        NativeMpsConv2dDispatchInput cin{};
        cin.buf26 = b26_kxk.data(); cin.buf26_len = b26_kxk.size();
        cin.buf23 = b23.data(); cin.buf23_len = b23.size();
        cin.orig_grid_y = 2u; cin.orig_grid_z = 16u;
        cin.src_va = 0x10000000ull; cin.src_len = 28ull * 28ull * 32ull * 4ull;
        cin.wt_va  = 0x20000000ull; cin.wt_len  = 9ull * 32ull * 64ull * 4ull;
        cin.out_va = 0x30000000ull; cin.out_len = 28ull * 28ull * 64ull * 4ull;
        cin.bias_va = 0x40000000ull; cin.bias_len = 64ull * 4ull;

        NativeMpsConv2dDispatchPlan plan{};
        /* Read-only output */
        auto bad = cin; bad.out_read_only = true;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject read-only output");
        /* tile_n_shift mismatch */
        bad = cin; bad.orig_grid_y = 3u;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject tile_n_shift grid_y mismatch");
        /* Batch N > 1 via orig_grid_z > tiles_0 */
        bad = cin; bad.orig_grid_z = 17u;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject batch N > 1 via orig_grid_z");
        /* Batch N > 1 via tiles_1 != 1 */
        auto b26_b2 = make_buf26(32u, 64u, 28u, 28u, 28u, 28u, 3u, 3u, 1u, -1, 16u, 2u);
        bad = cin; bad.buf26 = b26_b2.data();
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject batch N > 1 via tiles_1");
        /* Output aliasing src */
        bad = cin; bad.out_va = cin.src_va;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject output aliasing src");
        /* Non-injective broadcast output stride */
        auto b23_bad = b23;
        write_u32_le(b23_bad.data(), 272u, 0u);
        bad = cin; bad.buf23 = b23_bad.data();
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject non-injective output stride");
        /* Short buf23 */
        bad = cin; bad.buf23_len = 280u;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(proof, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject short buf23");
        /* Tiny layer profitability floor */
        auto b26_tiny = make_buf26(4u, 8u, 2u, 2u, 2u, 2u, 1u, 1u, 1u, 0, 1u, 1u);
        NativeMpsConv2dProof p_tiny{};
        p_tiny.eligible = 1u; p_tiny.conv_kind = 1u; p_tiny.epilogue = 0u;
        p_tiny.src_slot = 29; p_tiny.wt_slot = 28; p_tiny.out_slot = 27;
        bad = cin; bad.buf26 = b26_tiny.data(); bad.buf23 = nullptr; bad.buf23_len = 0u;
        bad.orig_grid_y = 1u; bad.orig_grid_z = 1u;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(p_tiny, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject tiny layer when !allow_small");
        bad.allow_small = true;
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(p_tiny, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "allow tiny layer when allow_small=true");
        /* Low-MAC 1x1 layer (m=256, oc=32, ic=32 -> 262K MACs): rejected for both split & 1-pass */
        auto b26_small = make_buf26(32u, 32u, 16u, 16u, 16u, 16u, 1u, 1u, 1u, 0, 8u, 1u);
        bad = cin; bad.allow_small = false;
        bad.buf26 = b26_small.data(); bad.buf23 = nullptr; bad.buf23_len = 0u;
        bad.orig_grid_y = 1u; bad.orig_grid_z = 8u;
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(p_tiny, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject low-MAC 262K layer for split");
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(p_tiny, NativeMpsConv2dMode::Bf16Fast, prof, bad, plan),
               "reject low-MAC 262K layer for bf16 fast");
        /* Medium-MAC 1x1 layer (m=256, oc=64, ic=32 -> 524K MACs): accepted for 1-pass BF16, rejected for split */
        auto b26_med = make_buf26(32u, 64u, 16u, 16u, 16u, 16u, 1u, 1u, 1u, 0, 8u, 1u);
        bad.buf26 = b26_med.data();
        EXPECT(!native_ai_wmma_plan_mps_conv2d_dispatch(p_tiny, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "reject 524K-MAC layer for 3-term split");
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(p_tiny, NativeMpsConv2dMode::Bf16Fast, prof, bad, plan),
               "accept 524K-MAC layer for 1-pass bf16");
        /* High-MAC oc=16 3x3 layer (m=400, oc=16, ic=64, 3x3 -> 3.69M MACs): accepted for both split & 1-pass */
        auto b26_oc16 = make_buf26(64u, 16u, 20u, 20u, 20u, 20u, 3u, 3u, 1u, -1, 16u, 1u);
        NativeMpsConv2dProof p_oc16{};
        p_oc16.eligible = 1u; p_oc16.conv_kind = 2u; p_oc16.epilogue = 0u;
        p_oc16.src_slot = 29; p_oc16.wt_slot = 28; p_oc16.out_slot = 27;
        bad = cin; bad.allow_small = false;
        bad.buf26 = b26_oc16.data(); bad.buf23 = nullptr; bad.buf23_len = 0u;
        bad.orig_grid_y = 1u; bad.orig_grid_z = 16u;
        bad.src_len = 20ull * 20ull * 64ull * 4ull;
        bad.wt_len  = 9ull * 64ull * 16ull * 4ull;
        bad.out_len = 20ull * 20ull * 16ull * 4ull;
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(p_oc16, NativeMpsConv2dMode::Fp32Split, prof, bad, plan),
               "accept high-MAC oc=16 3x3 layer for 3-term split");
        EXPECT(native_ai_wmma_plan_mps_conv2d_dispatch(p_oc16, NativeMpsConv2dMode::Bf16Fast, prof, bad, plan),
               "accept high-MAC oc=16 3x3 layer for 1-pass bf16");
    }

    ++g_pass;
    std::printf("[PASS] test_mps_nhwc_conv2d_policy_and_planning\n");
}

} // namespace

int main() {
    test_gmnirb1_container_and_fail_closed();
    test_gmnirb1_cross_os_wire_abi_fingerprint();
    test_ai_wmma_recognizers_and_all_6_rdna4_skus();
    test_ai_wmma_specialization_names();
    test_ai_wmma_plan_va_overflow();
    test_ai_wmma_plan_overlap_with_offsets();
    test_ai_wmma_plan_same_backing_alias_flag();
    test_ai_wmma_plan_batch_stride();
    test_ai_wmma_plan_bias_bounds();
    test_mtl4_tensor_allocator_and_indirect();
    test_fx_runner_planners();
    test_fsr3_zero_spirv_layout_and_planner();
    test_fx_temporal_reset_and_param_bounds();
    test_mps_gemm_native_matching_and_planning();
    test_mps_nhwc_conv2d_policy_and_planning();
    std::printf("Summary: %d passed, %d failed\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
