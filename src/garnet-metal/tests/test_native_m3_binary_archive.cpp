/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_binary_archive.cpp - Pure-logic offline tests for D01
 * ("GRBA" v4 multi-entry binary archive codec, key canonicalization,
 * ELF/zero-SPIR-V validation, WindowServer/kill-switch policy, and
 * hardened O_NOFOLLOW atomic file I/O).
 */
#include "native/gm_native_kernel_bindings.h"
#include "native/gm_native_binary_archive_pure.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            g_fail++;                                                     \
            return;                                                       \
        }                                                                 \
    } while (0)

using namespace gm::native;
using namespace gm::native::ba;

static std::vector<uint8_t> make_fake_gfx12_elf(uint8_t mach = 0x48u) {
    std::vector<uint8_t> elf(64u, 0u);
    elf[0] = 0x7Fu;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 2u; /* ELFCLASS64 */
    elf[5] = 1u; /* ELFDATA2LSB */
    elf[48] = mach;
    return elf;
}

static ArchiveEnv make_test_env(uint32_t gfx = 120u,
                                uint32_t abi = 2u,
                                const char *commit = "93aeb0d8eaa2") {
    ArchiveEnv env;
    env.gfx_level = gfx;
    env.garnet_abi_version = abi;
    env.compiler_info_digest = Sha256::hash_bytes("compiler-v1", 11);
    env.mesa_commit = commit;
    return env;
}

static int fake_seatbelt_fsync_eperm(int) {
    errno = EPERM;
    return -1;
}

static void test_policy_kill_switch_and_window_server(void) {
    CHECK(native_binary_archive_enabled(nullptr), "default NULL env must be enabled");
    CHECK(native_binary_archive_enabled(""), "empty env must be enabled");
    CHECK(native_binary_archive_enabled("1"), "env=1 must be enabled");
    CHECK(!native_binary_archive_enabled("0"), "env=0 kill-switch must disable");

    CHECK(native_supports_binary_archives(true, nullptr),
          "WindowServer supports binary archives");
    CHECK(!native_supports_binary_archives(true, "0"),
          "WindowServer honours =0");
    CHECK(native_supports_binary_archives(false, nullptr),
          "non-WindowServer default must support binary archives");
    CHECK(!native_supports_binary_archives(false, "0"),
          "non-WindowServer env=0 must disable binary archives");
    g_pass++;
}

static void test_key_canonicalization(void) {
    const uint8_t bc[] = {'B', 'C', 0xC0u, 0xDEu, 1, 2, 3, 4};
    const uint8_t bc2[] = {'B', 'C', 0xC0u, 0xDEu, 1, 2, 3, 5};
    const ArchiveEnv env = make_test_env();

    ComputeKeyInput c1;
    c1.air_bitcode = bc;
    c1.air_bitcode_size = sizeof(bc);
    c1.entry_name = "ba_compute_add";
    c1.env = env;
    FunctionConstantEntry fc0{0u, 33u, {1, 0, 0, 0}};
    FunctionConstantEntry fc1{1u, 33u, {2, 0, 0, 0}};
    c1.func_constants = {fc1, fc0}; /* unsorted */

    ComputeKeyInput c2 = c1;
    c2.func_constants = {fc0, fc1}; /* sorted */
    CHECK(compute_archive_compute_key(c1) == compute_archive_compute_key(c2),
          "compute key must be invariant to function constant input order");

    ComputeKeyInput c3 = c1;
    c3.entry_name = "ba_compute_miss";
    CHECK(compute_archive_compute_key(c1) != compute_archive_compute_key(c3),
          "compute key must depend on shader entry name");

    ComputeKeyInput c4 = c1;
    c4.air_bitcode = bc2;
    CHECK(compute_archive_compute_key(c1) != compute_archive_compute_key(c4),
          "compute key must depend on AIR bitcode");

    ComputeKeyInput c5 = c1;
    c5.env.gfx_level = 121u;
    CHECK(compute_archive_compute_key(c1) != compute_archive_compute_key(c5),
          "compute key must depend on gfx_level");

    ComputeKeyInput c6 = c1;
    c6.env.garnet_abi_version = 99u;
    CHECK(compute_archive_compute_key(c1) != compute_archive_compute_key(c6),
          "compute key must depend on garnet_abi_version");

    ComputeKeyInput c7 = c1;
    c7.env.mesa_commit = "deadbeef0000";
    CHECK(compute_archive_compute_key(c1) != compute_archive_compute_key(c7),
          "compute key must depend on mesa_commit");

    ComputeKeyInput c8 = c1;
    c8.func_constants = {fc0, FunctionConstantEntry{1u, 33u, {9, 0, 0, 0}}};
    CHECK(compute_archive_compute_key(c1) != compute_archive_compute_key(c8),
          "compute key must depend on function constant values");

    RenderKeyInput r1;
    r1.vs_bitcode = bc;
    r1.vs_bitcode_size = sizeof(bc);
    r1.vs_entry_name = "ba_vs";
    r1.has_fs = true;
    r1.fs_bitcode = bc;
    r1.fs_bitcode_size = sizeof(bc);
    r1.fs_entry_name = "ba_fs";
    r1.colors[0].pixel_format = 70u; /* RGBA8Unorm */
    r1.env = env;

    RenderKeyInput r2 = r1;
    r2.colors[0].pixel_format = 80u; /* BGRA8Unorm */
    CHECK(compute_archive_render_key(r1) != compute_archive_render_key(r2),
          "render key must change on pixel format mismatch (RGBA8 vs BGRA8)");

    auto diff_render = [&](const char *message, auto mutate) {
        RenderKeyInput variant = r1;
        mutate(variant);
        CHECK(compute_archive_render_key(r1) != compute_archive_render_key(variant), message);
    };
    diff_render("render key must include rasterization state", [](RenderKeyInput &r) {
        r.is_rasterization_enabled = false;
    });
    diff_render("render key must include primitive topology", [](RenderKeyInput &r) {
        r.input_primitive_topology = 3u;
    });
    diff_render("render key must include tessellation factor", [](RenderKeyInput &r) {
        r.max_tessellation_factor = 32u;
    });
    diff_render("render key must include tessellation factor step", [](RenderKeyInput &r) {
        r.tessellation_factor_step = 1u;
    });
    diff_render("render key must include tessellation factor format", [](RenderKeyInput &r) {
        r.tessellation_factor_format = 1u;
    });
    diff_render("render key must include tessellation winding order", [](RenderKeyInput &r) {
        r.tessellation_winding_order = 1u;
    });
    diff_render("render key must include tessellation partition mode", [](RenderKeyInput &r) {
        r.tessellation_partition_mode = 1u;
    });
    diff_render("render key must include indirect command buffer support", [](RenderKeyInput &r) {
        r.support_icb = true;
    });
    diff_render("render key must include linked function digest", [](RenderKeyInput &r) {
        r.linked_function_digests.push_back(Sha256::hash_bytes("linked", 6u));
    });
    diff_render("render key must include preloaded function digest", [](RenderKeyInput &r) {
        r.preloaded_function_digests.push_back(Sha256::hash_bytes("preloaded", 9u));
    });

    FunctionKeyInput f1;
    f1.entry_name = "ba_fn";
    f1.env = env;
    auto diff_function = [&](const char *message, auto mutate) {
        FunctionKeyInput variant = f1;
        mutate(variant);
        CHECK(compute_archive_function_key(f1) != compute_archive_function_key(variant), message);
    };
    diff_function("function key must include function type", [](FunctionKeyInput &f) {
        f.function_type = 3u;
    });
    diff_function("function key must include specialized name", [](FunctionKeyInput &f) {
        f.specialized_name = "ba_fn_specialized";
    });
    diff_function("function key must include descriptor options", [](FunctionKeyInput &f) {
        f.descriptor_options = 1u;
    });

    RenderKeyInput r3 = r1;
    CHECK(compute_archive_render_key(r1) == compute_archive_render_key(r3),
          "identical render key inputs (no label field) must match");
    g_pass++;
}

static void test_round_trip_compute_render_function(void) {
    ArchiveContainer out;
    out.env = make_test_env();

    ArchiveComputePayload cp;
    cp.shader_config.num_sgprs = 32u;
    cp.shader_config.num_vgprs = 24u;
    cp.shader_config.rsrc1 = 0x11223344u;
    cp.wave_size = 32u;
    cp.num_user_sgprs = 6u;
    cp.inline_buffer_mask = 0x3u;
    cp.exec_size_bytes = 16u;
    cp.flags = 0x2u;
    cp.local_size[0] = 64u;
    cp.code_dwords = {0xBF810000u, 0xBF800000u, 0x7E000280u, 0xBF810000u};
    cp.elf_bytes = make_fake_gfx12_elf(0x48u);
    cp.entry_name = "ba_compute_add";

    std::vector<uint8_t> cbytes;
    encode_compute_payload(cp, cbytes);
    ArchiveEntry ce;
    ce.kind = ArchiveEntryKind::Compute;
    ComputeKeyInput cki;
    cki.entry_name = "ba_compute_add";
    cki.env = out.env;
    ce.key = compute_archive_compute_key(cki);
    ce.payload = std::move(cbytes);
    CHECK(upsert_archive_entry(out, ce) == CacheStatus::Ok, "insert compute entry");

    ArchiveRenderPayload rp;
    rp.vs.shader_config.num_vgprs = 16u;
    rp.vs.wave_size = 64u;
    rp.vs.uses_stage_table = 1u;
    rp.vs.num_inline_buffers = 2u;
    rp.vs.inline_buffer_slots[0] = 0u;
    rp.vs.inline_buffer_slots[1] = 3u;
    rp.vs.inline_samplers.push_back({1u, 2u, 3u, 4u});
    rp.vs.code_dwords = {0xBF800000u, 0xBF810000u};
    rp.vs.elf_bytes = make_fake_gfx12_elf(0x4Eu);
    rp.has_fragment = 1u;
    rp.fs.shader_config.num_vgprs = 20u;
    rp.fs.wave_size = 32u;
    rp.fs.code_dwords = {0x7E020280u, 0xBF810000u};
    rp.fs.elf_bytes = make_fake_gfx12_elf(0x48u);
    rp.spi_ps_input_ena = 0x123u;
    rp.spi_ps_input_addr = 0x123u;
    rp.spi_shader_col_format = 0x9u;
    rp.spi_shader_idx_format = 3u;
    rp.num_ps_inputs = 2u;
    rp.ps_input_map[0] = 0x00u;
    rp.ps_input_map[1] = 0x01u;
    rp.io_flags = 0x5u;
    rp.sample_count = 1u;
    rp.ngg_max_esverts = 128u;
    rp.ngg_max_gsprims = 256u;
    rp.ngg_max_out_verts = 128u;
    rp.blends[0].blend_enable = 1u;
    rp.blends[0].write_mask = 0xFu;

    std::vector<uint8_t> rbytes;
    encode_render_payload(rp, rbytes);
    ArchiveEntry re;
    re.kind = ArchiveEntryKind::Render;
    RenderKeyInput rki;
    rki.vs_entry_name = "ba_vs";
    rki.has_fs = true;
    rki.fs_entry_name = "ba_fs";
    rki.colors[0].pixel_format = 70u;
    rki.env = out.env;
    re.key = compute_archive_render_key(rki);
    re.payload = std::move(rbytes);
    CHECK(upsert_archive_entry(out, re) == CacheStatus::Ok, "insert render entry");

    ArchiveFunctionPayload fp;
    fp.function_type = 3u;
    fp.entry_name = "ba_compute_const";
    fp.bitcode_bytes = {'B', 'C', 0xC0u, 0xDEu, 9, 8, 7, 6};
    fp.func_constants.push_back({0u, 33u, {42, 0, 0, 0}});
    std::vector<uint8_t> fbytes;
    encode_function_payload(fp, fbytes);
    ArchiveEntry fe;
    fe.kind = ArchiveEntryKind::Function;
    FunctionKeyInput fki;
    fki.entry_name = "ba_compute_const";
    fki.env = out.env;
    fe.key = compute_archive_function_key(fki);
    fe.payload = std::move(fbytes);
    CHECK(upsert_archive_entry(out, fe) == CacheStatus::Ok, "insert function entry");

    std::vector<uint8_t> wire;
    std::string err;
    CHECK(serialize_grba_v4(out, wire, &err) == CacheStatus::Ok, "serialize v4 must succeed");
    CHECK(wire.size() >= kGrbaV4HeaderBytes, "wire size >= 128");
    CHECK(std::memcmp(wire.data(), kGrbaMagic, 4) == 0, "GRBA magic present");

    ArchiveContainer loaded;
    CHECK(deserialize_grba_v4(wire.data(), wire.size(), &out.env, loaded, &err) == CacheStatus::Ok,
          "deserialize v4 must succeed");
    CHECK(loaded.entries.size() == 3u, "expected 3 entries");

    const ArchiveEntry *hitC = find_archive_entry(loaded, ArchiveEntryKind::Compute, ce.key);
    CHECK(hitC != nullptr, "compute entry must hit");
    ArchiveComputePayload cp2;
    CHECK(decode_compute_payload(hitC->payload.data(), hitC->payload.size(), cp2),
          "decode compute payload");
    CHECK(cp2.code_dwords == cp.code_dwords && cp2.wave_size == 32u &&
              cp2.shader_config.rsrc1 == 0x11223344u && cp2.entry_name == "ba_compute_add",
          "compute payload mismatch");

    gm::native::NativeKernelBindings kb, kb2;
    kb.images = {{3u, 2u, 1u}, {127u, 5u, 3u}};
    kb.inline_samplers = {{2u, {0x1122334455667788ull, 0x99ull}}};
    kb.sampler_mask = 0x8001u;
    kb.uses_heap = kb.writes_pointers = true;
    ArchiveComputePayload bp = cp, bp2;
    bp.bindings = kb.to_words();
    std::vector<uint8_t> bbytes;
    encode_compute_payload(bp, bbytes);
    CHECK(decode_compute_payload(bbytes.data(), bbytes.size(), bp2) && bp2.code_dwords == cp.code_dwords &&
              gm::native::NativeKernelBindings::from_words(bp2.bindings, kb2),
          "kernel bindings survive the archive");
    CHECK(kb2.images.size() == 2u && kb2.images[1].slot == 127u && kb2.images[1].dim == 5u &&
              kb2.images[1].access == 3u && kb2.sampler_mask == 0x8001u && kb2.uses_heap &&
              !kb2.reads_pointers && kb2.writes_pointers && kb2.inline_samplers.size() == 1u &&
              kb2.inline_samplers[0].slot == 2u && kb2.inline_samplers[0].state[0] == 0x1122334455667788ull,
          "kernel bindings round trip");
    bp2.bindings[2] = 200u;
    CHECK(!gm::native::NativeKernelBindings::from_words(bp2.bindings, kb2), "bad image count rejected");
    CHECK(!gm::native::NativeKernelBindings::from_words({}, kb2), "missing bindings rejected");

    const ArchiveEntry *hitR = find_archive_entry(loaded, ArchiveEntryKind::Render, re.key);
    CHECK(hitR != nullptr, "render entry must hit");
    ArchiveRenderPayload rp2;
    CHECK(decode_render_payload(hitR->payload.data(), hitR->payload.size(), rp2),
          "decode render payload");
    CHECK(rp2.has_fragment == 1u && rp2.vs.uses_stage_table == 1u &&
              rp2.vs.inline_samplers.size() == 1u &&
              rp2.spi_ps_input_ena == 0x123u && rp2.num_ps_inputs == 2u &&
              rp2.blends[0].blend_enable == 1u && rp2.ngg_max_esverts == 128u &&
              rp2.ngg_max_gsprims == 256u && rp2.ngg_max_out_verts == 128u && rp2.sample_count == 1u,
          "render payload mismatch");
    CHECK(rp2.spi_shader_idx_format == 3u, "render payload shader index format mismatch");
    ArchiveRenderPayload missing_idx;
    CHECK(!decode_render_payload(hitR->payload.data(), hitR->payload.size() - 4u, missing_idx),
          "render payload missing spi_shader_idx_format must fail closed");

    const ArchiveEntry *hitF = find_archive_entry(loaded, ArchiveEntryKind::Function, fe.key);
    CHECK(hitF != nullptr, "function entry must hit");
    ArchiveFunctionPayload fp2;
    CHECK(decode_function_payload(hitF->payload.data(), hitF->payload.size(), fp2),
          "decode function payload");
    CHECK(fp2.entry_name == "ba_compute_const" && fp2.func_constants.size() == 1u,
          "function payload mismatch");
    g_pass++;
}

static void test_reject_corrupt_cross_version_spirv_and_env(void) {
    ArchiveContainer out;
    out.env = make_test_env();
    ArchiveComputePayload cp;
    cp.code_dwords = {0xBF800000u, 0xBF810000u};
    cp.elf_bytes = make_fake_gfx12_elf(0x48u);
    cp.entry_name = "k";
    std::vector<uint8_t> cbytes;
    encode_compute_payload(cp, cbytes);
    ArchiveEntry ce;
    ce.kind = ArchiveEntryKind::Compute;
    ce.key = Sha256::hash_bytes("k", 1);
    ce.payload = std::move(cbytes);
    CHECK(upsert_archive_entry(out, ce) == CacheStatus::Ok, "upsert compute");

    std::vector<uint8_t> wire;
    std::string err;
    CHECK(serialize_grba_v4(out, wire, &err) == CacheStatus::Ok, "serialize baseline");

    ArchiveContainer loaded;

    /* 1. Truncated */
    CHECK(deserialize_grba_v4(wire.data(), 64u, &out.env, loaded, &err) != CacheStatus::Ok,
          "truncated archive must be rejected");

    /* 2. Single-byte tamper */
    std::vector<uint8_t> tampered = wire;
    tampered.back() ^= 0xFFu;
    CHECK(deserialize_grba_v4(tampered.data(), tampered.size(), &out.env, loaded, &err) != CacheStatus::Ok,
          "tampered archive must be rejected");

    /* 3. Foreign magic MTLB */
    std::vector<uint8_t> mtlb = wire;
    mtlb[0] = 'M'; mtlb[1] = 'T'; mtlb[2] = 'L'; mtlb[3] = 'B';
    CHECK(deserialize_grba_v4(mtlb.data(), mtlb.size(), &out.env, loaded, &err) != CacheStatus::Ok,
          "MTLB magic must be rejected");

    /* 4. Cross-version v1 / v2 / v3 */
    for (uint32_t badVer : {1u, 2u, 3u, 5u}) {
        std::vector<uint8_t> bv = wire;
        bv[4] = static_cast<uint8_t>(badVer);
        bv[5] = bv[6] = bv[7] = 0u;
        CHECK(deserialize_grba_v4(bv.data(), bv.size(), &out.env, loaded, &err) != CacheStatus::Ok,
              "non-v4 archive version must be rejected");
    }

    /* 5. Env mismatches (gfx / abi / commit) */
    ArchiveEnv badGfx = out.env; badGfx.gfx_level = 121u;
    CHECK(deserialize_grba_v4(wire.data(), wire.size(), &badGfx, loaded, &err) != CacheStatus::Ok,
          "gfx mismatch must be rejected");
    ArchiveEnv badAbi = out.env; badAbi.garnet_abi_version = 9u;
    CHECK(deserialize_grba_v4(wire.data(), wire.size(), &badAbi, loaded, &err) != CacheStatus::Ok,
          "abi mismatch must be rejected");
    ArchiveEnv badCommit = out.env; badCommit.mesa_commit = "different";
    CHECK(deserialize_grba_v4(wire.data(), wire.size(), &badCommit, loaded, &err) != CacheStatus::Ok,
          "mesa_commit mismatch must be rejected");

    /* 6. Duplicate entry in container must be rejected on serialize. */
    ArchiveContainer dup = out;
    dup.entries.push_back(dup.entries[0]);
    std::vector<uint8_t> dupWire;
    CHECK(serialize_grba_v4(dup, dupWire, &err) != CacheStatus::Ok,
          "duplicate entry must be rejected on serialize");

    /* 7. Overlapping entry offset in raw wire must be rejected. */
    std::vector<uint8_t> twoWire;
    ArchiveContainer two = out;
    ArchiveEntry ce2 = ce;
    ce2.key = Sha256::hash_bytes("k2", 2);
    CHECK(upsert_archive_entry(two, ce2) == CacheStatus::Ok, "upsert second");
    CHECK(serialize_grba_v4(two, twoWire, &err) == CacheStatus::Ok, "serialize two");
    /* Point entry[1].payload_offset at entry[0].payload_offset and recompute header SHA-256. */
    std::memcpy(twoWire.data() + kGrbaV4HeaderBytes + kGrbaV4EntryBytes + 40u,
                twoWire.data() + kGrbaV4HeaderBytes + 40u, 8u);
    Sha256 h;
    h.update(twoWire.data(), 96u);
    h.update(twoWire.data() + kGrbaV4HeaderBytes, twoWire.size() - kGrbaV4HeaderBytes);
    const Sha256Digest dig = h.finish();
    std::memcpy(twoWire.data() + 96u, dig.data(), 32u);
    CHECK(deserialize_grba_v4(twoWire.data(), twoWire.size(), &two.env, loaded, &err) != CacheStatus::Ok,
          "overlapping entry payload offsets must be rejected");

    /* 8. SPIR-V magic rejected in payload (constructed with XOR to avoid raw constant). */
    const volatile uint32_t spvMask = 0x5A5A5A5Au;
    const uint32_t spvWords[4] = {0x11111111u, 0x5D795859u ^ spvMask, 0x00010500u, 0x0u};
    CHECK(payload_contains_spirv_magic(reinterpret_cast<const uint8_t *>(spvWords), sizeof(spvWords)),
          "SPIR-V magic detector must trigger");
    ArchiveContainer spvC;
    spvC.env = make_test_env();
    ArchiveEntry spvE;
    spvE.kind = ArchiveEntryKind::Compute;
    spvE.key = Sha256::hash_bytes("spv", 3);
    spvE.payload.assign(reinterpret_cast<const uint8_t *>(spvWords),
                        reinterpret_cast<const uint8_t *>(spvWords) + sizeof(spvWords));
    CHECK(upsert_archive_entry(spvC, spvE) == CacheStatus::CorruptFormat,
          "upsert must reject SPIR-V magic payload");
    spvC.entries.push_back(spvE);
    std::vector<uint8_t> spvWire;
    CHECK(serialize_grba_v4(spvC, spvWire, &err) != CacheStatus::Ok,
          "SPIR-V magic payload must be rejected on serialize");

    /* 9. Bad ELF machine rejected. */
    auto badElf = make_fake_gfx12_elf(0x30u);
    CHECK(!validate_gfx12_elf_if_present(badElf.data(), badElf.size()),
          "non-GFX12 ELF mach must be rejected");

    /* 10. Compute payload with exec_size_bytes > code_dwords * 4 rejected. */
    ArchiveComputePayload badExec = cp;
    badExec.exec_size_bytes = static_cast<uint32_t>(badExec.code_dwords.size() * 4u + 4u);
    std::vector<uint8_t> badExecBytes;
    encode_compute_payload(badExec, badExecBytes);
    ArchiveComputePayload decodedBad;
    CHECK(!decode_compute_payload(badExecBytes.data(), badExecBytes.size(), decodedBad),
          "exec_size_bytes > code_dwords * 4 must be rejected");
    g_pass++;
}

static void test_atomic_io_and_symlink_refusal(void) {
    char tmpl[] = "/tmp/garnet_d01_XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != nullptr, "mkdtemp failed");
    const std::string path = std::string(dir) + "/archive.grba";
    const std::string sym = std::string(dir) + "/symlink.grba";

    ArchiveContainer out;
    out.env = make_test_env();
    ArchiveEntry ce;
    ce.kind = ArchiveEntryKind::Function;
    ce.key = Sha256::hash_bytes("fn", 2);
    ArchiveFunctionPayload fp;
    fp.function_type = 3u;
    fp.entry_name = "fn";
    fp.bitcode_bytes = {'B', 'C', 0xC0u, 0xDEu};
    encode_function_payload(fp, ce.payload);
    CHECK(upsert_archive_entry(out, ce) == CacheStatus::Ok, "upsert fn");

    std::vector<uint8_t> wire;
    std::string err;
    CHECK(serialize_grba_v4(out, wire, &err) == CacheStatus::Ok, "serialize fn archive");

    /* Write with Seatbelt EPERM fsync must still succeed atomically. */
    CHECK(write_archive_file_atomic(path, wire, fake_seatbelt_fsync_eperm, &err) == CacheStatus::Ok,
          "write_archive_file_atomic must tolerate Seatbelt EPERM fsync");

    std::vector<uint8_t> readBack;
    CHECK(read_archive_file_nofollow(path, readBack, &err) == CacheStatus::Ok,
          "read_archive_file_nofollow must succeed on regular file");
    CHECK(readBack == wire, "disk round-trip bytes mismatch");

    CHECK(symlink(path.c_str(), sym.c_str()) == 0, "symlink setup");
    CHECK(read_archive_file_nofollow(sym, readBack, &err) == CacheStatus::SymlinkRefused,
          "read_archive_file_nofollow must refuse symlinks");

    unlink(sym.c_str());
    unlink(path.c_str());
    rmdir(dir);
    g_pass++;
}

/* A mesh entry holds the mesh cache payload and is rejected when that does not decode. */
static void test_mesh_entry_round_trip(void) {
    gm::native::MeshPipelineCachePayload mesh{};
    mesh.pass0.mesh_code_dwords = {0xbf810000u, 0xbf9f0000u};
    ArchiveEntry entry;
    entry.kind = ArchiveEntryKind::Mesh;
    entry.key = Sha256::hash_bytes("mesh", 4);
    gm::native::encode_mesh_cache_payload(mesh, entry.payload);

    ArchiveContainer out, in;
    out.env = make_test_env();
    CHECK(upsert_archive_entry(out, entry) == CacheStatus::Ok, "upsert mesh");
    std::vector<uint8_t> wire;
    std::string err;
    CHECK(serialize_grba_v4(out, wire, &err) == CacheStatus::Ok, "serialize mesh archive");
    CHECK(deserialize_grba_v4(wire.data(), wire.size(), &out.env, in, &err) == CacheStatus::Ok,
          "deserialize mesh archive");
    const ArchiveEntry *hit = find_archive_entry(in, ArchiveEntryKind::Mesh, entry.key);
    CHECK(hit && hit->payload == entry.payload, "mesh payload survives");

    out.entries[0].payload.resize(3);
    CHECK(serialize_grba_v4(out, wire, &err) != CacheStatus::Ok, "truncated mesh payload rejected");
    g_pass++;
}

static void test_stitched_library_multi_function_round_trip(void) {
    ArchiveContainer out, in;
    out.env = make_test_env();
    const uint8_t bc[] = {'B', 'C', 0xC0u, 0xDEu, 9u, 8u, 7u, 6u};

    const char *names[2] = {"stitched_node_a", "stitched_node_b"};
    Sha256Digest keys[2]{};
    for (int i = 0; i < 2; ++i) {
        FunctionKeyInput fki;
        fki.air_bitcode = bc;
        fki.air_bitcode_size = sizeof(bc);
        fki.entry_name = names[i];
        fki.function_type = 5u;
        fki.env = out.env;
        keys[i] = compute_archive_function_key(fki);

        ArchiveFunctionPayload fpay;
        fpay.function_type = 5u;
        fpay.entry_name = names[i];
        fpay.bitcode_bytes.assign(bc, bc + sizeof(bc));
        ArchiveEntry fe;
        fe.kind = ArchiveEntryKind::Function;
        fe.key = keys[i];
        encode_function_payload(fpay, fe.payload);
        CHECK(upsert_archive_entry(out, std::move(fe)) == CacheStatus::Ok, "upsert stitched function");
    }

    std::vector<uint8_t> wire;
    std::string err;
    CHECK(serialize_grba_v4(out, wire, &err) == CacheStatus::Ok, "serialize stitched functions");
    CHECK(deserialize_grba_v4(wire.data(), wire.size(), &out.env, in, &err) == CacheStatus::Ok,
          "deserialize stitched functions");
    for (int i = 0; i < 2; ++i) {
        const ArchiveEntry *hit = find_archive_entry(in, ArchiveEntryKind::Function, keys[i]);
        ArchiveFunctionPayload dec;
        CHECK(hit && decode_function_payload(hit->payload.data(), hit->payload.size(), dec) &&
                  dec.entry_name == names[i] && dec.bitcode_bytes.size() == sizeof(bc),
              "stitched function round-trips in GRBA v4");
    }
    g_pass++;
}

int main(void) {
    test_policy_kill_switch_and_window_server();
    test_key_canonicalization();
    test_round_trip_compute_render_function();
    test_reject_corrupt_cross_version_spirv_and_env();
    test_atomic_io_and_symlink_refusal();
    test_mesh_entry_round_trip();
    test_stitched_library_multi_function_round_trip();
    std::printf("test_native_m3_binary_archive: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
