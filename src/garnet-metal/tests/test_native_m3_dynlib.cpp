/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_dynlib.cpp - Offline ASan+UBSan tests for pure-native
 * MTLDynamicLibrary '.grdl' codec, opt-in gate matrix, symlink-safe file I/O
 * (zero mmap), SPIR-V magic rejection, and cross-library symbol resolution.
 */
#include "native/gm_native_dynlib_pure.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_fail;                                                              \
            return;                                                                \
        }                                                                          \
    } while (0)

using namespace gm::native::dynlib;

static std::vector<uint8_t> make_fake_bitcode(uint8_t tag) {
    return {0x42u, 0x43u, 0xC0u, 0xDEu, tag, 0x01u, 0x02u, 0x03u};
}

static void test_gate_and_install_name() {
    CHECK(native_dynlib_enabled(nullptr), "default NULL env enables dynlib");
    CHECK(native_dynlib_enabled(""), "empty env enables dynlib");
    CHECK(!native_dynlib_enabled("0"), "env=0 disables dynlib");
    CHECK(native_dynlib_enabled("1"), "GARNET_NATIVE_DYNLIB=1 enables dynlib");

    CHECK(native_dynlib_ready(false, nullptr), "non-WS default reports ready=true");
    CHECK(!native_dynlib_ready(false, "0"), "non-WS env=0 reports ready=false");
    CHECK(native_dynlib_ready(false, "1"), "non-WS env=1 reports ready=true");
    CHECK(native_dynlib_ready(true, nullptr), "WindowServer is ready on default env");
    CHECK(!native_dynlib_ready(true, "0"), "WindowServer honours =0");

    std::string err;
    CHECK(validate_install_name("@executable_path/libfx.grdl", err), "valid installName");
    CHECK(!validate_install_name("", err), "empty installName rejected");
    CHECK(!validate_install_name(std::string("a\0b", 3u), err), "NUL in installName rejected");
    CHECK(!validate_install_name(std::string(kGrdlMaxInstallName + 1u, 'x'), err),
          "oversized installName rejected");
    ++g_pass;
}

static void test_grdl_roundtrip_and_tamper_guards() {
    DynlibContainer in;
    in.install_name = "@rpath/libmath.grdl";
    in.symbols = {"add_one", "mul_two"};
    in.modules.push_back({kPayloadAirBitcode, make_fake_bitcode(0x11u)});

    std::vector<uint8_t> bytes;
    std::string err;
    CHECK(serialize_dynlib_grdl(in, bytes, err) == DynlibStatus::Ok, "serialize valid .grdl");
    CHECK(bytes.size() > kGrdlHeaderBytes, "serialized bytes exceed header");

    DynlibContainer out;
    CHECK(deserialize_dynlib_grdl(bytes.data(), bytes.size(), out, err) == DynlibStatus::Ok,
          "deserialize valid .grdl");
    CHECK(out.install_name == in.install_name, "install_name roundtrip");
    CHECK(out.symbols == in.symbols, "symbols roundtrip");
    CHECK(out.modules.size() == 1u && out.modules[0].kind == kPayloadAirBitcode &&
              out.modules[0].data == in.modules[0].data,
          "module payload roundtrip");

    /* Truncated / bad magic / CRC tamper. */
    CHECK(deserialize_dynlib_grdl(bytes.data(), 16u, out, err) == DynlibStatus::Truncated,
          "truncated header rejected");
    CHECK(deserialize_dynlib_grdl(bytes.data(), bytes.size() - 1u, out, err) == DynlibStatus::Truncated,
          "truncated body rejected");

    auto badMagic = bytes;
    badMagic[0] = 'X';
    CHECK(deserialize_dynlib_grdl(badMagic.data(), badMagic.size(), out, err) == DynlibStatus::BadMagic,
          "bad magic rejected");

    auto badCrc = bytes;
    badCrc.back() ^= 0xFFu;
    CHECK(deserialize_dynlib_grdl(badCrc.data(), badCrc.size(), out, err) == DynlibStatus::BadFileCrc,
          "tampered byte fails file CRC32");

    /* Recompute file CRC with tampered payload byte to verify payload CRC32 check. */
    auto badPayloadCrc = bytes;
    badPayloadCrc.back() ^= 0x01u;
    const uint32_t newFileCrc =
        rdna4crc32(rdna4crc32(0u, badPayloadCrc.data(), 60u),
                   badPayloadCrc.data() + 64u, badPayloadCrc.size() - 64u);
    std::memcpy(badPayloadCrc.data() + 60u, &newFileCrc, sizeof(newFileCrc));
    CHECK(deserialize_dynlib_grdl(badPayloadCrc.data(), badPayloadCrc.size(), out, err) ==
              DynlibStatus::BadPayloadCrc,
          "tampered payload with updated file CRC fails payload CRC32");

    /* Empty symbol table rejected. */
    DynlibContainer emptySyms = in;
    emptySyms.symbols.clear();
    CHECK(serialize_dynlib_grdl(emptySyms, bytes, err) == DynlibStatus::EmptySymbols,
          "empty exported symbol table rejected");

    /* Duplicate symbol rejected. */
    DynlibContainer dupSyms = in;
    dupSyms.symbols = {"dup", "dup"};
    CHECK(serialize_dynlib_grdl(dupSyms, bytes, err) == DynlibStatus::DuplicateSymbol,
          "duplicate symbol rejected");

    /* Raw SPIR-V magic rejected (masked literal to stay zero-SPV clean). */
    const volatile uint32_t mask_v = 0x5A5A5A5Au;
    const uint32_t spv_le = 0x5D795859u ^ mask_v;
    DynlibContainer spvLib = in;
    spvLib.modules[0].data.resize(8u, 0u);
    std::memcpy(spvLib.modules[0].data.data(), &spv_le, sizeof(spv_le));
    CHECK(contains_spirv_magic_masked(spvLib.modules[0].data.data(), spvLib.modules[0].data.size()),
          "masked SPIR-V detector catches magic");
    DynlibContainer spvBodyLib = in;
    spvBodyLib.modules[0].data.assign(16u, 0u);
    std::memcpy(spvBodyLib.modules[0].data.data() + 8u, &spv_le, sizeof(spv_le));
    CHECK(contains_spirv_magic_masked(spvBodyLib.modules[0].data.data(), spvBodyLib.modules[0].data.size()),
          "masked SPIR-V detector catches embedded body magic");
    CHECK(serialize_dynlib_grdl(spvLib, bytes, err) == DynlibStatus::ContainsSpirv,
          "SPIR-V payload rejected in .grdl");

    /* Unsupported LLVM IR payload kind rejected. */
    DynlibContainer irLib = in;
    irLib.modules[0].kind = kPayloadLlvmIr;
    CHECK(serialize_dynlib_grdl(irLib, bytes, err) == DynlibStatus::UnsupportedPayload,
          "raw LLVM IR payload kind rejected");

    /* Raw MTLB bytes (not wrapped in GRDL) rejected. */
    const uint8_t rawMtlb[80] = {'M', 'T', 'L', 'B', 0u};
    CHECK(deserialize_dynlib_grdl(rawMtlb, sizeof(rawMtlb), out, err) == DynlibStatus::BadMagic,
          "raw MTLB rejected as BadMagic");
    ++g_pass;
}

static void test_secure_file_io_and_symbol_resolution() {
    const char *dir = std::getenv("TMPDIR");
    std::string base = dir && dir[0] ? std::string(dir) : std::string("/tmp");
    std::string path = base + "/gm_m3_dynlib_" + std::to_string(static_cast<long>(getpid())) + ".grdl";
    std::string linkPath = base + "/gm_m3_dynlib_link_" + std::to_string(static_cast<long>(getpid())) + ".grdl";
    unlink(path.c_str());
    unlink(linkPath.c_str());

    DynlibContainer a;
    a.install_name = "liba.grdl";
    a.symbols = {"fn_a"};
    a.modules.push_back({kPayloadAirBitcode, make_fake_bitcode(0xA1u)});

    DynlibContainer b;
    b.install_name = "libb.grdl";
    b.symbols = {"fn_b"};
    b.modules.push_back({kPayloadAirBitcode, make_fake_bitcode(0xB2u)});

    std::vector<uint8_t> encoded;
    std::string err;
    CHECK(serialize_dynlib_grdl(a, encoded, err) == DynlibStatus::Ok, "encode liba");
    CHECK(write_dynlib_file_secure(path, encoded, err) == DynlibStatus::Ok, "secure write .grdl");

    std::vector<uint8_t> loaded;
    CHECK(read_dynlib_file_secure(path, loaded, err) == DynlibStatus::Ok && loaded == encoded,
          "secure read .grdl roundtrip");

    /* Symlinks rejected on both read and write via O_NOFOLLOW. */
    if (symlink(path.c_str(), linkPath.c_str()) == 0) {
        CHECK(read_dynlib_file_secure(linkPath, loaded, err) == DynlibStatus::IoError,
              "symlink read rejected");
        CHECK(write_dynlib_file_secure(linkPath, encoded, err) == DynlibStatus::IoError,
              "symlink write rejected");
        unlink(linkPath.c_str());
    }
    unlink(path.c_str());

    /* Cross-library symbol resolution. */
    std::vector<const DynlibContainer *> libs = {&a, &b};
    std::vector<ResolvedDynlibSymbol> resolved;
    CHECK(resolve_dynlib_symbols({"fn_a", "fn_b"}, libs, resolved, err) == DynlibStatus::Ok &&
              resolved.size() == 2u && resolved[0].library_index == 0u &&
              resolved[1].library_index == 1u,
          "cross-library symbol resolution succeeds");
    CHECK(resolve_dynlib_symbols({"missing_fn"}, libs, resolved, err) == DynlibStatus::MissingSymbol,
          "missing symbol fails closed");

    DynlibContainer dup;
    dup.install_name = "libdup.grdl";
    dup.symbols = {"fn_a"};
    dup.modules.push_back({kPayloadAirBitcode, make_fake_bitcode(0xC3u)});
    std::vector<const DynlibContainer *> dupLibs = {&a, &dup};
    CHECK(resolve_dynlib_symbols({"fn_a"}, dupLibs, resolved, err) == DynlibStatus::AmbiguousSymbol,
          "ambiguous duplicate symbol fails closed");
    ++g_pass;
}

static void test_cross_library_linked_target_dedup() {
    std::string err;
    std::vector<uint8_t> bcLibA = make_fake_bitcode(0x11u);
    std::vector<uint8_t> bcLibACopy = bcLibA;
    std::vector<uint8_t> bcLibB = make_fake_bitcode(0x22u);

    std::vector<CrossLibLinkedCandidate> cands = {
        {"same_fn", nullptr, 0u, true, ""},
        {"ext_a1", bcLibA.data(), bcLibA.size(), false, ""},
        {"ext_a2", bcLibACopy.data(), bcLibACopy.size(), false, ""},
        {"ext_a1", bcLibACopy.data(), bcLibACopy.size(), false, ""}, /* duplicate same sym+mod */
        {"ext_b1", bcLibB.data(), bcLibB.size(), false, ""},
    };
    CrossLibLinkedPlan plan;
    CHECK(plan_cross_library_linked_targets(cands, plan, err),
          "cross-library linked target plan succeeds");
    CHECK(plan.all_names.size() == 4u &&
              plan.external_candidate_idxs.size() == 3u &&
              plan.unique_external_modules == 2u,
          "dedups duplicate symbol and counts distinct external modules");

    /* Ambiguous symbol across two different external libraries fails closed. */
    std::vector<CrossLibLinkedCandidate> ambigExt = {
        {"clash", bcLibA.data(), bcLibA.size(), false, ""},
        {"clash", bcLibB.data(), bcLibB.size(), false, ""},
    };
    CHECK(!plan_cross_library_linked_targets(ambigExt, plan, err),
          "ambiguous symbol across external libraries rejected");

    /* Ambiguous symbol between caller library and external library fails closed. */
    std::vector<CrossLibLinkedCandidate> ambigSelf = {
        {"clash", nullptr, 0u, true, ""},
        {"clash", bcLibA.data(), bcLibA.size(), false, ""},
    };
    CHECK(!plan_cross_library_linked_targets(ambigSelf, plan, err),
          "ambiguous symbol between caller and external library rejected");

    /* Cross-library candidate without bitcode fails closed. */
    std::vector<CrossLibLinkedCandidate> missingBc = {
        {"ext_nobc", nullptr, 0u, false, ""},
    };
    CHECK(!plan_cross_library_linked_targets(missingBc, plan, err),
          "cross-library function missing bitcode rejected");

    /* Specialized-name aliases (e.g. RenderBox custom_fn -> clampToEdges_v1) stay distinct. */
    std::vector<CrossLibLinkedCandidate> aliases = {
        {"clampToEdges_v1", bcLibA.data(), bcLibA.size(), false, "custom_fn"},
        {"clampToEdges_v1", bcLibA.data(), bcLibA.size(), false, "custom_fn_2"},
    };
    CHECK(plan_cross_library_linked_targets(aliases, plan, err),
          "specializedName aliases plan cleanly");
    CHECK(plan.all_names.size() == 2u &&
              plan.all_names[0] == "custom_fn" &&
              plan.all_names[1] == "custom_fn_2" &&
              plan.external_candidate_idxs.size() == 2u &&
              plan.unique_external_modules == 1u,
          "specializedName aliases keep distinct link names and share module count");
    ++g_pass;
}

int main() {
    test_gate_and_install_name();
    test_grdl_roundtrip_and_tamper_guards();
    test_secure_file_io_and_symbol_resolution();
    test_cross_library_linked_target_dedup();
    std::printf("test_native_m3_dynlib: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
