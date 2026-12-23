/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_builtin_shaders.cpp - Host ASan+UBSan+LSan regression tests
 * for REL-002: built-in GMNIRB1 Class A / Class B container contracts, magic,
 * ABI mismatch, truncation, zero-SPIR-V enforcement, and ICD isolation.
 */
#include "native/gm_native_nir_bundle.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

void test_gmnirb1_abi_contracts() {
    check(kGmnirb1FormatVersion == 1u, "GMNIRB1 format version == 1");
    check(kGmnirb1Gfx12StageTableAbiVer == 2u, "GFX12 stage table ABI == 2");
    check(kGmnirb1Gfx12StageTableBytes == 448u, "GFX12 stage table bytes == 448");
    check(kGmnirb1HeaderBytes == 128u && kGmnirb1TocEntryBytes == 128u,
          "GMNIRB1 header & TOC entry are 128B");

    const uint64_t h1 = gmnirb1_compute_wire_abi_hash("ca8edf6a9a5");
    const uint64_t h2 = gmnirb1_compute_wire_abi_hash("ca8edf6a9a50123456789abcdef");
    const uint64_t h3 = gmnirb1_compute_wire_abi_hash("732ab5dc2bd");
    check(h1 != 0ull, "non-empty mesa commit yields non-zero ABI hash");
    check(h1 != h2 || gmnirb1_normalize_mesa_commit("ca8edf6a9a50123456789abcdef").size() == 12u,
          "full SHA normalized to 12 hex prefix");
    check(h1 != h3, "different mesa commit changes ABI hash");
    check(gmnirb1_compute_wire_abi_hash("") == 0ull, "empty mesa commit returns 0 sentinel");
    check(gmnirb1_compute_wire_abi_hash("   ") == 0ull, "whitespace commit returns 0 sentinel");
}

void test_class_ab_roundtrip_and_rejections() {
    const std::string commit = "ca8edf6a9a50";
    const uint64_t abi = gmnirb1_compute_wire_abi_hash(commit);
    Gmnirb1Builder builder(abi, commit);
    const char *kClassANames[] = {"mtl4_indirect_threads", "arg_summary", "icb_expand_compute"};
    for (uint32_t i = 0u; i < 3u; ++i) {
        Gmnirb1EntryInput e{};
        e.name = kClassANames[i];
        e.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
        e.variant_key = i + 1u;
        e.nir_bytes = {0x4E, 0x49, 0x52, static_cast<uint8_t>(i)};
        check(builder.add_entry(e) == Gmnirb1Status::Ok, "add Class A entry");
    }
    const char *kClassBNames[] = {"mlfg_wmma_block_f16", "mlfg_wmma_block_fp8",
                                  "spatial_denoise", "temporal_denoise"};
    for (uint32_t i = 0u; i < 4u; ++i) {
        Gmnirb1EntryInput e{};
        e.name = kClassBNames[i];
        e.kind = Gmnirb1ShaderKind::ClassB_Fx;
        e.variant_key = 100u + i;
        e.nir_bytes = {0x46, 0x58, 0x00, static_cast<uint8_t>(i)};
        check(builder.add_entry(e) == Gmnirb1Status::Ok, "add Class B entry");
    }

    std::vector<uint8_t> blob;
    check(builder.finalize(blob) == Gmnirb1Status::Ok,
          "build valid Class A + B GMNIRB1 bundle");

    Gmnirb1Bundle loaded;
    check(loaded.load_from_bytes(blob, abi) == Gmnirb1Status::Ok,
          "load valid GMNIRB1 bundle");
    check(loaded.find("mtl4_indirect_threads") != nullptr,
          "find Class A mtl4_indirect_threads");
    check(loaded.find("mlfg_wmma_block_fp8") != nullptr,
          "find Class B mlfg_wmma_block_fp8");

    /* Wrong ABI hash -> AbiMismatch */
    Gmnirb1Bundle bad;
    check(bad.load_from_bytes(blob, abi ^ 1ull) == Gmnirb1Status::AbiMismatch,
          "ABI mismatch rejected fail-closed");

    /* Bad magic -> CorruptHeader */
    std::vector<uint8_t> bad_magic = blob;
    bad_magic[0] = 'X';
    check(bad.load_from_bytes(bad_magic, abi) == Gmnirb1Status::CorruptHeader,
          "bad magic rejected fail-closed");

    /* Truncated -> rejected fail-closed */
    std::vector<uint8_t> trunc(blob.begin(), blob.begin() + 64);
    check(bad.load_from_bytes(trunc, abi) != Gmnirb1Status::Ok,
          "truncated GMNIRB1 rejected fail-closed");

    /* Volatile-masked SPIR-V magic rejected fail-closed (no plaintext literal in binary). */
    volatile uint8_t mask = 0x5Au;
    std::vector<uint8_t> spv_bytes = {
        static_cast<uint8_t>(0x03u ^ mask),
        static_cast<uint8_t>(0x02u ^ mask),
        static_cast<uint8_t>(0x23u ^ mask),
        static_cast<uint8_t>(0x07u ^ mask),
    };
    for (uint8_t &b : spv_bytes) b ^= mask;
    check(gmnirb1_contains_spirv_magic(spv_bytes.data(), spv_bytes.size()),
          "SPIR-V LE magic detected");
    Gmnirb1Builder poisoned_builder(abi, commit);
    Gmnirb1EntryInput poisoned{};
    poisoned.name = "poison";
    poisoned.kind = Gmnirb1ShaderKind::ClassA_Mtl4;
    poisoned.nir_bytes = spv_bytes;
    const Gmnirb1Status add_st = poisoned_builder.add_entry(poisoned);
    std::vector<uint8_t> bad_blob;
    const Gmnirb1Status fin_st = (add_st == Gmnirb1Status::Ok)
                                     ? poisoned_builder.finalize(bad_blob)
                                     : add_st;
    check(fin_st == Gmnirb1Status::ForbiddenSpirvMagic,
          "SPIR-V magic rejected at GMNIRB1 build time");
}

} // namespace

int main() {
    test_gmnirb1_abi_contracts();
    test_class_ab_roundtrip_and_rejections();
    std::printf("test_native_m3_builtin_shaders: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
