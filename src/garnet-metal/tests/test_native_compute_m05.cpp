/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan unit tests for Garnet's pure-native GFX12 compute PM4 runtime:
 * - AMDGPU ELF mach acceptance (0x48 Navi 44 and 0x4E Navi 48 on GFX12 only)
 * - ELF64 header bounds and AMDGPU metadata .note validation
 * - Dynamic SKU derivation across all 6 virtual RDNA 4 SKU profiles
 * - GFX12 scratch ring preamble (COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI + COMPUTE_TMPRING_SIZE)
 * - Decision 6 / Decision 11 invariants (PARTIAL_TG_EN=0, INTERLEAVE=64, L0 0x180 vs IB-end 0x1C1C1)
 * - Stage Binding Table zero-page safety (no 0x0 BDA in unbound slots)
 */
#include "native/gm_native_border_colors_pure.h"
#include "native/gm_native_compute_pure.h"
#include "native/gm_native_compute_runner.h"
#include "rdna4_emu_types.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

static int g_tests_run = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

struct ParsedShWrite {
    uint32_t reg_byte;
    uint32_t value;
};

static int test_elf_mach_validation() {
    ++g_tests_run;
    /* GFX12 must accept both 0x48 (GFX1200 / Navi 44) and 0x4E (GFX1201 / Navi 48). */
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x00000048u));
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x0000004Eu));
    /* Upper feature bits (e.g. XNACK/SRAMECC) preserve low-byte mach match. */
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x00000448u));
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x0000044Eu));

    /* Reject GFX11 / GFX10 / invalid mach values even when is_gfx12 is true. */
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x00000041u));
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x00000037u));
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x00000000u));
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x000000FFu));

    /* Reject non-GFX12 device level regardless of mach. */
    CHECK(!gm_native_gfx12_elf_mach_valid(false, 0x00000048u));
    CHECK(!gm_native_gfx12_elf_mach_valid(false, 0x0000004Eu));
    return 0;
}

static void elf_put16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8u);
}

static void elf_put32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8u);
    p[2] = static_cast<uint8_t>(v >> 16u);
    p[3] = static_cast<uint8_t>(v >> 24u);
}

static void elf_put64(uint8_t *p, uint64_t v) {
    elf_put32(p, static_cast<uint32_t>(v));
    elf_put32(p + 4, static_cast<uint32_t>(v >> 32u));
}

static int test_elf_header_and_note_validation() {
    ++g_tests_run;
    std::vector<uint8_t> hdr(64u, 0u);
    hdr[0] = 0x7Fu;
    hdr[1] = 'E';
    hdr[2] = 'L';
    hdr[3] = 'F';
    hdr[4] = 2u; /* ELFCLASS64 */
    hdr[5] = 1u; /* ELFDATA2LSB */
    hdr[6] = 1u; /* EV_CURRENT */
    elf_put16(&hdr[16], 1u);    /* ET_REL */
    elf_put16(&hdr[18], 224u);  /* EM_AMDGPU */
    elf_put32(&hdr[20], 1u);    /* EV_CURRENT */
    elf_put32(&hdr[48], 0x48u); /* GFX1200 mach */
    elf_put16(&hdr[52], 64u);
    elf_put16(&hdr[58], 64u);

    CHECK(gm_native_gfx12_elf_valid(hdr.data(), hdr.size(), true));
    elf_put32(&hdr[48], 0x4Eu);
    CHECK(gm_native_gfx12_elf_valid(hdr.data(), hdr.size(), true));
    elf_put32(&hdr[48], 0x41u);
    CHECK(!gm_native_gfx12_elf_valid(hdr.data(), hdr.size(), true));
    elf_put32(&hdr[48], 0x48u);
    CHECK(!gm_native_gfx12_elf_valid(hdr.data(), hdr.size(), false));
    CHECK(!gm_native_gfx12_elf_valid(hdr.data(), 63u, true));
    hdr[0] = 0u;
    CHECK(!gm_native_gfx12_elf_valid(hdr.data(), hdr.size(), true));
    hdr[0] = 0x7Fu;
    hdr[4] = 1u;
    CHECK(!gm_native_gfx12_elf_valid(hdr.data(), hdr.size(), true));
    hdr[4] = 2u;

    /* Layout: ELF header @0, 3 section headers @64, .shstrtab @256, .note @276. */
    const uint64_t shoff = 64ull;
    const uint64_t shstr_off = 256ull;
    const uint64_t note_off = 276ull;
    static const uint8_t shstr[] = "\0.shstrtab\0.note";
    std::vector<uint8_t> elf(300u, 0u);
    std::memcpy(elf.data(), hdr.data(), hdr.size());
    elf_put64(&elf[40], shoff);
    elf_put16(&elf[60], 3u);
    elf_put16(&elf[62], 1u);
    std::memcpy(&elf[shstr_off], shstr, sizeof(shstr));

    /* Section 1: .shstrtab (SHT_STRTAB). */
    elf_put32(&elf[shoff + 64u + 0u], 1u);
    elf_put32(&elf[shoff + 64u + 4u], 3u);
    elf_put64(&elf[shoff + 64u + 24u], shstr_off);
    elf_put64(&elf[shoff + 64u + 32u], sizeof(shstr));

    /* Section 2: .note (SHT_NOTE) carrying NT_AMDGPU_METADATA. */
    elf_put32(&elf[shoff + 128u + 0u], 11u);
    elf_put32(&elf[shoff + 128u + 4u], 7u);
    elf_put64(&elf[shoff + 128u + 24u], note_off);
    elf_put64(&elf[shoff + 128u + 32u], 24u);
    elf_put32(&elf[note_off + 0u], 7u);  /* namesz */
    elf_put32(&elf[note_off + 4u], 4u);  /* descsz */
    elf_put32(&elf[note_off + 8u], 32u); /* NT_AMDGPU_METADATA */
    std::memcpy(&elf[note_off + 12u], "AMDGPU", 7u);
    elf_put32(&elf[note_off + 20u], 0x11223344u);

    CHECK(gm_native_gfx12_elf_valid(elf.data(), elf.size(), true));

    /* .note must use SHT_NOTE, carry NT_AMDGPU_METADATA, and stay in bounds. */
    elf_put32(&elf[shoff + 128u + 4u], 1u); /* PROGBITS */
    CHECK(!gm_native_gfx12_elf_valid(elf.data(), elf.size(), true));
    elf_put32(&elf[shoff + 128u + 4u], 7u);

    elf_put32(&elf[note_off + 8u], 31u);
    CHECK(!gm_native_gfx12_elf_valid(elf.data(), elf.size(), true));
    elf_put32(&elf[note_off + 8u], 32u);

    elf_put64(&elf[shoff + 128u + 32u], 10u);
    CHECK(!gm_native_gfx12_elf_valid(elf.data(), elf.size(), true));
    elf_put64(&elf[shoff + 128u + 32u], 24u);

    elf[note_off + 12u] = 'X';
    CHECK(!gm_native_gfx12_elf_valid(elf.data(), elf.size(), true));
    elf[note_off + 12u] = 'A';

    elf_put64(&elf[shoff + 128u + 24u], 299u);
    CHECK(!gm_native_gfx12_elf_valid(elf.data(), elf.size(), true));
    return 0;
}

static int test_all_six_rdna4_sku_profiles() {
    ++g_tests_run;
    CHECK(RDNA4_SKU_COUNT == 6);

    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(i));
        CHECK(sku != nullptr);

        const uint32_t gc_ver =
            (static_cast<uint32_t>(sku->gc_major) << 16) |
            (static_cast<uint32_t>(sku->gc_minor) << 8) |
            static_cast<uint32_t>(sku->gc_rev);

        gm_native_gpu_profile_t prof = {};
        CHECK(gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total));
        CHECK(prof.is_gfx12);
        CHECK(prof.num_se == sku->num_se);
        CHECK(prof.max_se == sku->num_se);
        CHECK(prof.num_cu == sku->num_cu_total);
        CHECK(prof.scratch_wavesize_granularity_shift == 8u);

        if (sku->is_navi48) {
            CHECK(gc_ver == GM_NATIVE_GC_12_0_1_NAVI48);
            CHECK(prof.num_se == 4u);
            CHECK(prof.num_cu == 64u);
            CHECK(prof.max_scratch_waves == 2048u);
        } else {
            CHECK(gc_ver == GM_NATIVE_GC_12_0_0_NAVI44);
            CHECK(prof.num_se == 2u);
            CHECK(prof.num_cu == 32u);
            CHECK(prof.max_scratch_waves == 1024u);
        }

        /* COMPUTE_RESOURCE_LIMITS derivation */
        const uint32_t lim_1w = gm_native_derive_compute_resource_limits(&prof, 1u, 0u);
        CHECK((lim_1w & (1u << 22)) == 0u); /* SIMD_DEST_CNTL=0 for 1 wave/WG */
        CHECK((lim_1w & (1u << 23)) == 0u); /* 16 CUs/SE is multiple of 4 => FORCE_SIMD_DIST=0 */
        CHECK((lim_1w & 0x3FFu) == 0u);

        const uint32_t lim_4w = gm_native_derive_compute_resource_limits(&prof, 4u, 16u);
        CHECK((lim_4w & (1u << 22)) != 0u);              /* SIMD_DEST_CNTL=1 for 4 waves/WG */
        CHECK((lim_4w & 0x3FFu) == 16u * prof.max_sa_per_se); /* GFX12 WAVES_PER_SH is per SE */

        /* Scratch wavesize alignment + odd 256B channel interleave */
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 0u) == 0u);
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 1u) == 256u);
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 256u) == 256u);
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 512u) == 768u);  /* odd 256B multiple */
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 1024u) == 1280u); /* odd 256B multiple */

        /* COMPUTE_TMPRING_SIZE derivation: WAVES is per-SE, WAVESIZE is bytes >> 8 */
        uint32_t tmpring = 0u;
        uint64_t total_bytes = 0ull;
        const uint32_t bpw = gm_native_align_scratch_bytes_per_wave(&prof, 1024u); /* 1280 = 5 * 256 */
        CHECK(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, bpw,
                                                    &tmpring, &total_bytes));
        const uint32_t expected_waves_per_se = prof.max_scratch_waves / prof.max_se;
        CHECK(expected_waves_per_se == 512u); /* Both Navi 44 (1024/2) and Navi 48 (2048/4) => 512 waves/SE */
        CHECK((tmpring & 0xFFFu) == expected_waves_per_se);
        CHECK(((tmpring >> 12u) & 0x3FFFFu) == (bpw >> 8u));
        CHECK(total_bytes == static_cast<uint64_t>(prof.max_scratch_waves) * bpw);

        /* Unaligned scratch bytes must fail closed. */
        CHECK(!gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, 100u,
                                                     &tmpring, &total_bytes));
    }

    /* Harvested Navi 48 (56 CUs across 4 SEs = 14 CUs/SE = 4 WGPs + 3 WGPs per SE):
     * max_good_cu_per_sa rounds up to WGP granularity (8) so max_scratch_waves matches Mesa (2048),
     * while max_good_cu_per_se stays 14 so FORCE_SIMD_DIST (bit 23) is enabled for 1-wave WGs. */
    {
        gm_native_gpu_profile_t prof56 = {};
        CHECK(gm_native_gpu_profile_from_geometry(&prof56, GM_NATIVE_GC_12_0_1_NAVI48, 4u, 56u));
        CHECK(prof56.max_good_cu_per_se == 14u);
        CHECK(prof56.max_good_cu_per_sa == 8u);
        CHECK(prof56.max_scratch_waves == 2048u);
        const uint32_t lim56_1w = gm_native_derive_compute_resource_limits(&prof56, 1u, 0u);
        CHECK((lim56_1w & (1u << 23)) != 0u); /* 14 % 4 != 0 => FORCE_SIMD_DIST=1 */
    }
    return 0;
}

static int test_shader_rsrc_and_stage_table_zero_page() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));

    gm_native_shader_rsrc_input_t in = {};
    in.num_vgprs = 24u;
    in.num_shared_vgprs = 0u;
    in.float_mode = 0xC0u;
    in.wave_size = 64u;
    in.num_user_sgprs = 4u;
    in.lds_bytes = 2048u;
    in.scratch_bytes_per_wave = 1280u;
    in.exec_size_bytes = 320u;
    in.tidig_comp_cnt = 2u;
    in.wgp_mode = true;
    in.tgid_x_en = true;
    in.tgid_y_en = true;
    in.tgid_z_en = true;
    in.tg_size_en = false;

    gm_native_shader_rsrc_regs_t regs = {};
    CHECK(gm_native_derive_shader_rsrc(&prof, &in, &regs));

    /* Wave64 VGPR granularity = 4: (24 - 1) / 4 = 5 */
    CHECK((regs.rsrc1 & 0x3Fu) == 5u);
    CHECK(((regs.rsrc1 >> 12u) & 0xFFu) == 0xC0u);
    CHECK((regs.rsrc1 & (1u << 29)) != 0u); /* WGP_MODE */

    /* RSRC2: SCRATCH_EN=1, USER_SGPR=4, TGID_XYZ=1, TIDIG_COMP_CNT=2, LDS_SIZE=4 (2048/512) */
    CHECK((regs.rsrc2 & 1u) == 1u);
    CHECK(((regs.rsrc2 >> 1u) & 0x1Fu) == 4u);
    CHECK(((regs.rsrc2 >> 7u) & 0x7u) == 0x7u);
    CHECK(((regs.rsrc2 >> 11u) & 0x3u) == 2u);
    CHECK(((regs.rsrc2 >> 15u) & 0x1FFu) == 4u);

    /* RSRC3: INST_PREF_SIZE in bits [11:4] must be non-zero and <= 128 */
    const uint32_t inst_pref = (regs.rsrc3 >> 4u) & 0xFFu;
    CHECK(inst_pref > 0u && inst_pref <= 128u);

    /* Stage Binding Table: unbound slots MUST receive zero_page_va (never 0x0 BDA). */
    uint8_t table[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES];
    const uint64_t zero_va = 0x0000000100004000ull;
    const uint64_t bufs[3] = {0x0000000100010000ull, 0ull, 0x0000000100020000ull};
    const uint32_t grid[3] = {1024u, 2u, 1u};
    CHECK(gm_native_build_stage_table(table, bufs, 3u, zero_va, grid));

    for (uint32_t slot = 0u; slot < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++slot) {
        uint64_t got_va = 0ull;
        std::memcpy(&got_va, table + slot * 8u, sizeof(got_va));
        CHECK(got_va != 0ull);
        if (slot == 0u) CHECK(got_va == bufs[0]);
        else if (slot == 2u) CHECK(got_va == bufs[2]);
        else CHECK(got_va == zero_va);
    }

    uint32_t got_grid[3] = {};
    std::memcpy(got_grid, table + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, sizeof(got_grid));
    CHECK(got_grid[0] == 1024u && got_grid[1] == 2u && got_grid[2] == 1u);

    /* Zero zero_page_va must fail closed. */
    CHECK(!gm_native_build_stage_table(table, bufs, 3u, 0ull, grid));
    /* Non-canonical VA must fail closed. */
    const uint64_t bad_va[1] = {0x0001000000001000ull};
    CHECK(!gm_native_build_stage_table(table, bad_va, 1u, zero_va, grid));
    return 0;
}

static int test_lds_rounding_and_direct_yz_slices() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));
    gm_native_shader_rsrc_input_t in = {};
    in.num_vgprs = 8u;
    in.wave_size = 64u;
    in.exec_size_bytes = 64u;
    gm_native_shader_rsrc_regs_t regs = {};
    in.lds_bytes = 1u;
    CHECK(gm_native_derive_shader_rsrc(&prof, &in, &regs));
    CHECK(((regs.rsrc2 >> 15u) & 0x1FFu) == 2u);
    in.lds_bytes = 1024u;
    CHECK(gm_native_derive_shader_rsrc(&prof, &in, &regs));
    CHECK(((regs.rsrc2 >> 15u) & 0x1FFu) == 2u);
    in.lds_bytes = 1025u;
    CHECK(gm_native_derive_shader_rsrc(&prof, &in, &regs));
    CHECK(((regs.rsrc2 >> 15u) & 0x1FFu) == 4u);

    const uint32_t groups[3] = {7u, 65536u, 65537u};
    CHECK(gm_native_compute_direct_slice_count(groups) == 4u);
    uint8_t seen[4][4] = {};
    for (uint64_t i = 0u; i < 4u; ++i) {
        gm_native_compute_direct_slice_t slice = {};
        CHECK(gm_native_compute_direct_slice_at(groups, i, &slice));
        CHECK(slice.start[0] == 0u && slice.groups[0] == 7u);
        CHECK(slice.groups[1] <= GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ);
        CHECK(slice.groups[2] <= GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ);
        CHECK(slice.start[1] + slice.groups[1] <= groups[1]);
        CHECK(slice.start[2] + slice.groups[2] <= groups[2]);
        const uint32_t yi = slice.start[1] / GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
        const uint32_t zi = slice.start[2] / GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
        CHECK(yi < 2u && zi < 2u && seen[zi][yi]++ == 0u);
    }
    const uint32_t folded_groups[3] = {3u, 65536u, 2u};
    uint64_t folded_total = 0ull;
    CHECK(gm_native_fold_indirect_grid_total(folded_groups, &folded_total));
    CHECK(folded_total == 393216ull);
    uint32_t folded_id[3] = {};
    CHECK(gm_native_fold_indirect_grid_id(65538ull, folded_groups, folded_id));
    CHECK(folded_id[0] == 0u && folded_id[1] == 21846u && folded_id[2] == 0u);
    const uint32_t too_many[3] = {UINT32_MAX, UINT32_MAX, 2u};
    CHECK(!gm_native_fold_indirect_grid_total(too_many, &folded_total));
    return 0;
}

static int test_buffer_lengths_binding_and_concurrent_hazards() {
    ++g_tests_run;
    gm::native::NativeKernelBindings bindings;
    CHECK(!bindings.needs_table());
    bindings.uses_buffer_lengths = true;
    CHECK(bindings.needs_table());
    gm::native::NativeKernelBindings decoded;
    CHECK(gm::native::NativeKernelBindings::from_words(bindings.to_words(), decoded));
    CHECK(decoded.uses_buffer_lengths && decoded.needs_table());

    uint32_t words[512] = {};
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, words, 512u));
    gm_native_hazard_tracker_t hazard;
    gm_native_hazard_init(&hazard, true);
    gm_native_compute_encoder_t enc;
    CHECK(gm_native_encoder_init(&enc, &ib, &hazard));
    gm_native_compute_dispatch_t d = {};
    d.code_va = 0x0000000100100000ull;
    d.rsrc2 = 0x00001B88u;
    d.wave_size = 64u;
    d.threads[0] = 64u; d.threads[1] = 1u; d.threads[2] = 1u;
    d.groups[0] = 1u; d.groups[1] = 1u; d.groups[2] = 1u;
    gm_native_bo_access_t access = {0xABC000ull, 0u, 256u, GM_NATIVE_HAZARD_ACCESS_WRITE};
    gm_native_hazard_op_t op = {&access, 1u, false, false, false, false};
    enc.suppress_auto_hazards = false;
    CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &op));
    enc.suppress_auto_hazards = true;
    CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &op));
    CHECK(ib.l0_barriers_emitted == 0u);
    enc.suppress_auto_hazards = false;
    CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &op));
    CHECK(ib.l0_barriers_emitted == 1u);
    return 0;
}

static int test_border_color_table() {
    ++g_tests_run;
    std::vector<uint32_t> mem(gm::native::kBorderColorTableBytes / 4u, 0u);
    auto table = std::make_shared<gm::native::BorderColorTable>(mem.data());
    const gm::native::BorderColorTable::Color red = {0x3F800000u, 0u, 0u, 0x3F800000u}, ints = {7u, 8u, 9u, 10u};
    auto a = table->acquire(red), b = table->acquire(ints), c = table->acquire(red);
    CHECK(a && b && c && a->index() == c->index() && a->index() != b->index());
    CHECK(std::memcmp(&mem[b->index() * 4u], ints.data(), 16u) == 0);
    std::vector<std::shared_ptr<gm::native::BorderColorTable::Ref>> all;
    for (uint32_t i = 2u; i < gm::native::kBorderColorCount; ++i) {
        all.push_back(table->acquire({i, i, i, 1u}));
        CHECK(all.back() && all.back()->index() < gm::native::kBorderColorCount);
    }
    CHECK(!table->acquire({0u, 0u, 0u, 5u})); /* full */
    CHECK(table->acquire(red));               /* a color in use still works */
    const uint32_t first = all[0]->index();
    a.reset();
    all[0].reset();
    all[1].reset();
    CHECK(table->acquire(red)->index() == c->index()); /* c keeps the entry */
    auto again = table->acquire({0u, 0u, 0u, 5u});
    CHECK(again && again->index() == first); /* longest unused goes first */
    table->detach();
    CHECK(!table->acquire(red));

    uint32_t words[64] = {};
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, words, 64u));
    CHECK(!gm_native_ib_emit_border_colors(&ib, 0ull));
    CHECK(!gm_native_ib_emit_border_colors(&ib, 0x0000120000300010ull));
    CHECK(gm_native_ib_emit_border_colors(&ib, 0x0000120000300000ull));
    CHECK(ib.len_dw == 4u && ((words[0] >> 8) & 0xFFu) == 0x79u && ((words[0] >> 16) & 0x3FFFu) == 2u);
    CHECK(words[1] == 0x380u && words[2] == 0x00003000u && words[3] == 0x12u);
    return 0;
}

static int test_pm4_ib_packets_scratch_barriers_and_no_partial_tg() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));

    uint32_t ib_words[512];
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, ib_words, 512u));

    const uint64_t scratch_va = 0x0000000123456000ull;
    const uint32_t bpw = gm_native_align_scratch_bytes_per_wave(&prof, 512u);
    uint32_t tmpring = 0u;
    uint64_t scratch_bytes = 0ull;
    CHECK(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, bpw,
                                                &tmpring, &scratch_bytes));

    /* Unaligned scratch VA must fail closed. */
    CHECK(!gm_native_ib_emit_preamble(&ib, scratch_va + 4ull, tmpring));
    CHECK(gm_native_ib_emit_preamble(&ib, scratch_va, tmpring));

    /* Dispatch 1: Wave64 */
    gm_native_compute_dispatch_t d0 = {};
    d0.code_va = 0x0000000100100000ull;
    d0.rsrc1 = 0x200C0003u;
    d0.rsrc2 = 0x00001B89u; /* SCRATCH_EN=1 */
    d0.rsrc3 = 0x00000050u;
    d0.compute_resource_limits = gm_native_derive_compute_resource_limits(&prof, 1u, 0u);
    d0.wave_size = 64u;
    d0.threads[0] = 64u; d0.threads[1] = 1u; d0.threads[2] = 1u;
    d0.groups[0] = 16u; d0.groups[1] = 1u; d0.groups[2] = 1u;
    d0.user_data[0] = 0x00200000u;
    d0.user_data[1] = 0x00000001u;
    d0.user_data[2] = 0x002001A0u;
    d0.user_data[3] = 0x00000001u;
    d0.num_user_sgprs = 4u;

    /* Hardware PARTIAL_TG_EN request MUST be rejected! */
    const uint32_t before_dispatch = ib.len_dw;
    d0.partial_tg_requested = true;
    CHECK(!gm_native_ib_emit_dispatch(&ib, &d0));
    d0.partial_tg_requested = false;
    auto invalid = d0;
    invalid.code_va += 4u;
    CHECK(!gm_native_ib_emit_dispatch(&ib, &invalid));
    invalid.code_va = 1ull << 47;
    CHECK(!gm_native_ib_emit_dispatch(&ib, &invalid));
    CHECK(ib.len_dw == before_dispatch && ib.dispatches_emitted == 0u);
    CHECK(gm_native_ib_emit_dispatch(&ib, &d0));

    /* Intra-CB L0-only barrier (0x180 GLV_INV | GLK_INV) */
    CHECK(gm_native_ib_emit_barrier(&ib, GM_NATIVE_BARRIER_L0_COHERENT));

    /* Dispatch 2: Wave32 */
    gm_native_compute_dispatch_t d1 = d0;
    d1.code_va = 0x0000570100100400ull;
    d1.user_data[0] += 512u;
    d1.user_data[2] += 512u;
    d1.wave_size = 32u;
    d1.threads[0] = 32u;
    d1.groups[0] = 32u;
    CHECK(gm_native_ib_emit_dispatch(&ib, &d1));

    /* IB-end host-visible rinse (0x1C1C1) + 8-dw alignment pad */
    CHECK(gm_native_ib_finalize(&ib));
    CHECK(!ib.overflowed);
    CHECK((ib.len_dw & 7u) == 0u);
    CHECK(ib.dispatches_emitted == 2u);
    CHECK(ib.l0_barriers_emitted == 1u);
    CHECK(ib.host_barriers_emitted == 1u);

    /* Walk every PM4 packet in the emitted IB and verify exact hardware encodings. */
    bool saw_interleave_64 = false;
    bool saw_scratch_lo = false;
    bool saw_scratch_hi = false;
    bool saw_tmpring = false;
    bool saw_w64_dispatch = false;
    bool saw_w32_dispatch = false;
    uint32_t saw_l0_acquire = 0u;
    uint32_t saw_host_acquire = 0u;

    const gm_native_compute_dispatch_t *dispatches[] = {&d0, &d1};
    uint32_t issued = 0;
    uint64_t program = 0;
    uint32_t bindings[4] = {};
    uint32_t pos = 0u;
    while (pos < ib.len_dw) {
        const uint32_t hdr = ib.buf[pos];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++pos;
            continue;
        }
        CHECK((hdr >> 30) == GM_NATIVE_PM4_TYPE3);
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
        CHECK(pos + 1u + cnt <= ib.len_dw);

        if (op == GM_NATIVE_PM4_OP_SET_SH_REG) {
            const uint32_t reg_off = ib.buf[pos + 1u];
            for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                const uint32_t byte_addr = GM_NATIVE_GFX12_SH_REG_BASE + ((reg_off + j) << 2);
                const uint32_t val = ib.buf[pos + 2u + j];
                if (byte_addr == GM_NATIVE_R_00B830_COMPUTE_PGM_LO) {
                    program = static_cast<uint64_t>(val) << 8;
                } else if (byte_addr == GM_NATIVE_R_00B834_COMPUTE_PGM_HI) {
                    program |= static_cast<uint64_t>(val) << 40;
                } else if (byte_addr >= GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0 &&
                           byte_addr < GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0 + sizeof(bindings)) {
                    bindings[(byte_addr - GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0) / 4u] = val;
                } else if (byte_addr == GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE) {
                    CHECK(val == 64u);
                    saw_interleave_64 = true;
                } else if (byte_addr == GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO) {
                    CHECK(val == static_cast<uint32_t>(scratch_va >> 8));
                    saw_scratch_lo = true;
                } else if (byte_addr == GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI) {
                    CHECK(val == static_cast<uint32_t>((scratch_va >> 40) & 0xFFu));
                    saw_scratch_hi = true;
                } else if (byte_addr == GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE) {
                    CHECK(val == tmpring);
                    saw_tmpring = true;
                }
            }
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT) {
            CHECK(cnt == 4u);
            CHECK(issued < 2u);
            const auto &expected = *dispatches[issued++];
            CHECK(program == expected.code_va);
            CHECK(std::memcmp(bindings, expected.user_data, sizeof(bindings)) == 0);
            CHECK(std::memcmp(&ib.buf[pos + 1u], expected.groups, sizeof(expected.groups)) == 0);
            const uint32_t init = ib.buf[pos + 4u];
            /* PARTIAL_TG_EN (bit 1) MUST NEVER BE SET! */
            CHECK((init & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u);
            if (init == GM_NATIVE_DISP_INITIATOR_W64) saw_w64_dispatch = true;
            else if (init == GM_NATIVE_DISP_INITIATOR_W32) saw_w32_dispatch = true;
            else CHECK(false);
        } else if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM) {
            CHECK(cnt == 7u);
            CHECK(ib.buf[pos + 2u] == 0xFFFFFFFFu);
            CHECK(ib.buf[pos + 3u] == GM_NATIVE_MEC_COHER_SIZE_HI);
            const uint32_t gcr = ib.buf[pos + 7u];
            if (gcr == GM_NATIVE_GCR_CNTL_L0_COHERENT) ++saw_l0_acquire;
            else if (gcr == GM_NATIVE_GCR_CNTL_HOST_VISIBLE) ++saw_host_acquire;
            else CHECK(false);
        } else if (op == GM_NATIVE_PM4_OP_EVENT_WRITE) {
            CHECK(cnt == 1u);
            CHECK(ib.buf[pos + 1u] == GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH);
        } else {
            CHECK(false);
        }

        pos += 1u + cnt;
    }

    CHECK(issued == 2u);
    CHECK(saw_interleave_64);
    CHECK(saw_scratch_lo && saw_scratch_hi && saw_tmpring);
    CHECK(saw_w64_dispatch && saw_w32_dispatch);

    /* Verify distinct GL2_INV (0x14180) and GL2_WB (0x18180) compute IB barriers
     * preserve I$ (no GLI_INV_ALL) and cleanly finalize without evicting GL2. */
    {
        uint32_t bbuf[64] = {};
        gm_native_compute_ib_t bib{};
        CHECK(gm_native_ib_init(&bib, bbuf, 64u));
        CHECK(gm_native_ib_emit_barrier(&bib, GM_NATIVE_BARRIER_GL2_INV));
        CHECK(gm_native_ib_finalize_ex(&bib, GM_NATIVE_BARRIER_GL2_WB));
        CHECK(!bib.overflowed && (bib.len_dw & 7u) == 0u);
        CHECK(bib.host_barriers_emitted == 2u);
        /* First barrier: EVENT_WRITE(2 dw) + ACQUIRE_MEM(8 dw), GCR_CNTL at offset 9. */
        CHECK(bib.buf[9] == GM_NATIVE_GCR_CNTL_GL2_INV_L0_INV);
        CHECK((bib.buf[9] & GM_NATIVE_GCR_GLI_INV_ALL) == 0u);
        CHECK((bib.buf[9] & GM_NATIVE_GCR_GL2_WB) == 0u);
        /* Second barrier: offset 10 + 9 = 19. */
        CHECK(bib.buf[19] == GM_NATIVE_GCR_CNTL_GL2_WB_L0_INV);
        CHECK((bib.buf[19] & GM_NATIVE_GCR_GLI_INV_ALL) == 0u);
        CHECK((bib.buf[19] & GM_NATIVE_GCR_GL2_INV) == 0u);
    }
    CHECK(saw_l0_acquire == 1u);
    CHECK(saw_host_acquire == 1u);
    return 0;
}

static int test_pm4_decomposed_region_origins_and_no_partial_tg() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));

    const uint32_t nom[3] = {64u, 16u, 1u};
    const uint32_t threads[3] = {137u, 50u, 1u};
    gm_native_dispatch_threads_plan_t plan = {};
    CHECK(!gm::native::gm_native_runner_plan_dispatch_threads(threads, nom, false, false, false, &plan));
    CHECK(gm_native_plan_dispatch_threads(threads, nom, false, false, &plan));
    CHECK(plan.mode == GM_NATIVE_DT_DECOMPOSED);
    CHECK(plan.decomp.count == 4u);

    uint32_t ib_words[2048] = {};
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, ib_words, 2048u));
    CHECK(gm_native_ib_emit_preamble(&ib, 0ull, 0u));

    gm_native_compute_encoder_t enc;
    CHECK(gm_native_encoder_init(&enc, &ib, nullptr));

    gm::native::NativeRegionDispatch rds[GM_NATIVE_MAX_DECOMPOSED_REGIONS] = {};
    for (uint32_t r = 0u; r < plan.decomp.count; ++r) {
        const gm_native_grid_region_t &reg = plan.decomp.regions[r];
        CHECK(gm::native::gm_native_plan_region_dispatch(reg, nom, rds[r]));

        gm_native_compute_dispatch_t d = {};
        d.code_va = 0x0000000100100000ull;
        d.rsrc1 = 0x200C0003u;
        d.rsrc2 = 0x00001B88u;
        d.rsrc3 = 0x00000040u;
        const uint32_t tg_threads = reg.local[0] * reg.local[1] * reg.local[2];
        const uint32_t waves = (tg_threads + 63u) / 64u;
        d.compute_resource_limits = gm_native_derive_compute_resource_limits(&prof, waves, 0u);
        d.wave_size = 64u;
        d.threads[0] = reg.local[0];
        d.threads[1] = reg.local[1];
        d.threads[2] = reg.local[2];
        d.groups[0] = reg.groups[0];
        d.groups[1] = reg.groups[1];
        d.groups[2] = reg.groups[2];
        d.user_data[0] = 0x00200000u;
        d.user_data[1] = 0x00000001u;
        d.user_data[2] = 0x002001A0u;
        d.user_data[3] = 0x00000001u;
        d.num_user_sgprs = 4u;
        d.partial_tg_requested = false;
        CHECK(gm::native::gm_native_encoder_emit_dispatch_region(
            &enc, &d, nullptr, rds[r].start_wg, rds[r].end_wg, rds[r].has_start));
    }
    CHECK(ib.dispatches_emitted == 4u);
    CHECK(enc.direct_dispatches == 4u);

    const size_t total = static_cast<size_t>(threads[0]) * threads[1] * threads[2];
    std::vector<uint8_t> hits(total, 0u);
    uint32_t start[3] = {0u, 0u, 0u};
    uint32_t num_thread[3] = {0u, 0u, 0u};
    uint32_t issued = 0u;
    uint32_t pgm_writes = 0u;
    uint64_t program = 0ull;
    uint32_t pos = 0u;
    while (pos < ib.len_dw) {
        const uint32_t hdr = ib.buf[pos];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++pos;
            continue;
        }
        CHECK((hdr >> 30) == GM_NATIVE_PM4_TYPE3);
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
        CHECK(pos + 1u + cnt <= ib.len_dw);

        if (op == GM_NATIVE_PM4_OP_SET_SH_REG) {
            const uint32_t reg_off = ib.buf[pos + 1u];
            for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                const uint32_t byte_addr = GM_NATIVE_GFX12_SH_REG_BASE + ((reg_off + j) << 2);
                const uint32_t val = ib.buf[pos + 2u + j];
                if (byte_addr >= GM_NATIVE_R_00B810_COMPUTE_START_X &&
                    byte_addr < GM_NATIVE_R_00B810_COMPUTE_START_X + 12u) {
                    start[(byte_addr - GM_NATIVE_R_00B810_COMPUTE_START_X) / 4u] = val;
                } else if (byte_addr >= GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X &&
                           byte_addr < GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X + 12u) {
                    num_thread[(byte_addr - GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X) / 4u] = val;
                } else if (byte_addr == GM_NATIVE_R_00B830_COMPUTE_PGM_LO) {
                    program = static_cast<uint64_t>(val) << 8;
                    ++pgm_writes;
                } else if (byte_addr == GM_NATIVE_R_00B834_COMPUTE_PGM_HI) {
                    program |= static_cast<uint64_t>(val) << 40;
                }
            }
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT) {
            CHECK(cnt == 4u);
            CHECK(issued < plan.decomp.count);
            const gm::native::NativeRegionDispatch &rd = rds[issued];
            const gm_native_grid_region_t &reg = plan.decomp.regions[issued];
            CHECK(program == 0x0000000100100000ull);
            CHECK(start[0] == rd.start_wg[0] && start[1] == rd.start_wg[1] &&
                  start[2] == rd.start_wg[2]);
            CHECK(num_thread[0] == reg.local[0] && num_thread[1] == reg.local[1] &&
                  num_thread[2] == reg.local[2]);
            CHECK(ib.buf[pos + 1u] == rd.end_wg[0]);
            CHECK(ib.buf[pos + 2u] == rd.end_wg[1]);
            CHECK(ib.buf[pos + 3u] == rd.end_wg[2]);
            const uint32_t init = ib.buf[pos + 4u];
            CHECK((init & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u);
            CHECK(((init & GM_NATIVE_DISP_FORCE_START_AT_000) != 0u) == !rd.has_start);

            const uint32_t wg_count[3] = {
                rd.end_wg[0] - start[0],
                rd.end_wg[1] - start[1],
                rd.end_wg[2] - start[2],
            };
            CHECK(wg_count[0] == reg.groups[0] && wg_count[1] == reg.groups[1] &&
                  wg_count[2] == reg.groups[2]);
            for (uint32_t gz = 0u; gz < wg_count[2]; ++gz) {
                for (uint32_t gy = 0u; gy < wg_count[1]; ++gy) {
                    for (uint32_t gx = 0u; gx < wg_count[0]; ++gx) {
                        for (uint32_t lz = 0u; lz < num_thread[2]; ++lz) {
                            for (uint32_t ly = 0u; ly < num_thread[1]; ++ly) {
                                for (uint32_t lx = 0u; lx < num_thread[0]; ++lx) {
                                    const uint32_t x = (start[0] + gx) * nom[0] + lx;
                                    const uint32_t y = (start[1] + gy) * nom[1] + ly;
                                    const uint32_t z = (start[2] + gz) * nom[2] + lz;
                                    CHECK(x < threads[0] && y < threads[1] && z < threads[2]);
                                    const size_t idx =
                                        (static_cast<size_t>(z) * threads[1] + y) * threads[0] + x;
                                    CHECK(hits[idx] == 0u);
                                    hits[idx] = 1u;
                                }
                            }
                        }
                    }
                }
            }
            ++issued;
        } else {
            CHECK(false);
        }
        pos += 1u + cnt;
    }
    CHECK(issued == plan.decomp.count);
    CHECK(pgm_writes == 1u); /* dirty-state elision: code_va unchanged across regions */
    for (size_t i = 0u; i < total; ++i)
        CHECK(hits[i] == 1u);
    return 0;
}

static int test_sgpr_spill_zero_page_and_l0_glk_inv() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof{};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));

    /* 1. Reject > 16 user SGPRs fail-closed (no silent truncation). */
    gm_native_shader_rsrc_input_t in{};
    in.num_vgprs = 16u;
    in.wave_size = 64u;
    in.num_user_sgprs = GM_NATIVE_COMPUTE_MAX_USER_SGPRS + 1u;
    in.exec_size_bytes = 64u;
    gm_native_shader_rsrc_regs_t regs{};
    CHECK(!gm_native_derive_shader_rsrc(&prof, &in, &regs));

    /* 2. Exact 16 user SGPR hot-slot ceiling succeeds. */
    in.num_user_sgprs = GM_NATIVE_COMPUTE_MAX_USER_SGPRS;
    CHECK(gm_native_derive_shader_rsrc(&prof, &in, &regs));

    /* 3. Unbound buffer slots fall back cleanly to zero-page VA in Stage Table. */
    const uint64_t zero_va = 0x80000000ull;
    const uint64_t empty_bufs[1] = {0ull};
    const uint32_t grid[3] = {1u, 1u, 1u};
    uint8_t table_bytes[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES] = {};
    CHECK(gm_native_build_stage_table(table_bytes, empty_bufs, 0u, zero_va, grid));
    const uint64_t *vas = reinterpret_cast<const uint64_t *>(table_bytes);
    for (uint32_t s = 0u; s < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++s) {
        CHECK(vas[s] == zero_va);
    }

    /* 4. Exact GFX12 cache-invalidation masks: L0 = GLV_INV|GLK_INV (0x180);
     *    indirect = GL2_WB|GLV_INV|GLK_INV with GL2_INV cleared. */
    CHECK(GM_NATIVE_GCR_CNTL_L0_COHERENT == (GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV));
    CHECK(GM_NATIVE_GCR_CNTL_L0_COHERENT == 0x180u);
    CHECK((GM_NATIVE_GCR_CNTL_INDIRECT & GM_NATIVE_GCR_GL2_INV) == 0u);
    CHECK((GM_NATIVE_GCR_CNTL_INDIRECT & GM_NATIVE_GCR_GLK_INV) != 0u);
    CHECK((GM_NATIVE_GCR_CNTL_INDIRECT & GM_NATIVE_GCR_GLV_INV) != 0u);

    /* 5. WAW, RAW, and WAR aliasing on the same BO require L0_COHERENT; disjoint elides. */
    gm_native_hazard_tracker_t hz{};
    gm_native_hazard_init(&hz, true);
    gm_native_bo_access_t w0 = {0xABC000ull, 0u, 256u, GM_NATIVE_HAZARD_ACCESS_WRITE};
    gm_native_hazard_op_t op_w0{};
    op_w0.accesses = &w0; op_w0.count = 1u;
    CHECK(gm_native_hazard_check(&hz, &op_w0) == GM_NATIVE_HAZARD_NONE);
    gm_native_hazard_record(&hz, &op_w0);

    gm_native_bo_access_t r_disjoint = {0xDEF000ull, 0u, 256u, GM_NATIVE_HAZARD_ACCESS_READ};
    gm_native_hazard_op_t op_d{};
    op_d.accesses = &r_disjoint; op_d.count = 1u;
    CHECK(gm_native_hazard_check(&hz, &op_d) == GM_NATIVE_HAZARD_NONE);

    gm_native_bo_access_t r_alias = {0xABC000ull, 64u, 64u, GM_NATIVE_HAZARD_ACCESS_READ};
    gm_native_hazard_op_t op_raw{};
    op_raw.accesses = &r_alias; op_raw.count = 1u;
    CHECK(gm_native_hazard_check(&hz, &op_raw) == GM_NATIVE_HAZARD_L0_COHERENT);

    gm_native_hazard_op_t op_waw{};
    op_waw.accesses = &w0; op_waw.count = 1u;
    CHECK(gm_native_hazard_check(&hz, &op_waw) == GM_NATIVE_HAZARD_L0_COHERENT);

    /* WAR: read on a fresh BO followed by write on the same BO requires L0_COHERENT. */
    gm_native_bo_access_t r_war = {0x999000ull, 0u, 128u, GM_NATIVE_HAZARD_ACCESS_READ};
    gm_native_hazard_op_t op_r_war{};
    op_r_war.accesses = &r_war; op_r_war.count = 1u;
    gm_native_hazard_record(&hz, &op_r_war);
    gm_native_bo_access_t w_war = {0x999000ull, 0u, 128u, GM_NATIVE_HAZARD_ACCESS_WRITE};
    gm_native_hazard_op_t op_w_war{};
    op_w_war.accesses = &w_war; op_w_war.count = 1u;
    CHECK(gm_native_hazard_check(&hz, &op_w_war) == GM_NATIVE_HAZARD_L0_COHERENT);
    return 0;
}

} // namespace

/* A GPU-written compute IB follows its producer on the same queue without waiting for
 * it, so the IB in front of it has to drain dispatches and flush GL2 first. */
static int test_external_prologue_drains_earlier_dispatches() {
    uint32_t words[64] = {};
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, words, 64u));
    CHECK(gm_native_ib_emit_external_prologue(&ib, 0ull, 0u, 0x100000ull));
    CHECK((ib.len_dw & 7u) == 0u);
    CHECK(words[0] == gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u));
    CHECK(words[1] == GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH);
    CHECK(words[2] == gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    CHECK((words[9] & (GM_NATIVE_GCR_GL2_WB | GM_NATIVE_GCR_GL2_INV)) ==
          (GM_NATIVE_GCR_GL2_WB | GM_NATIVE_GCR_GL2_INV));
    return 0;
}

int main() {
    if (test_external_prologue_drains_earlier_dispatches() != 0) return 1;
    if (test_elf_mach_validation() != 0) return 1;
    if (test_elf_header_and_note_validation() != 0) return 1;
    if (test_all_six_rdna4_sku_profiles() != 0) return 1;
    if (test_shader_rsrc_and_stage_table_zero_page() != 0) return 1;
    if (test_lds_rounding_and_direct_yz_slices() != 0) return 1;
    if (test_buffer_lengths_binding_and_concurrent_hazards() != 0) return 1;
    if (test_pm4_ib_packets_scratch_barriers_and_no_partial_tg() != 0) return 1;
    if (test_border_color_table() != 0) return 1;
    if (test_pm4_decomposed_region_origins_and_no_partial_tg() != 0) return 1;
    if (test_border_color_table() != 0) return 1;
    if (test_pm4_decomposed_region_origins_and_no_partial_tg() != 0) return 1;
    if (test_sgpr_spill_zero_page_and_l0_glk_inv() != 0) return 1;
    std::printf("test_native_compute_m05: %d/8 suites PASS (all 6 RDNA 4 SKUs verified)\n", g_tests_run);
    return 0;
}
