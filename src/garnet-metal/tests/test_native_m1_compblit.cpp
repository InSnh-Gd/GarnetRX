/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan unit tests for Garnet's pure-native GFX12 compute/blit
 * encoder, per-CB hazard tracker, dirty-state elision, inline User-SGPR
 * packing, ragged dispatchThreads planning/decomposition, and SDMA v7.0
 * packet builders.
 */
#include "native/gm_native_blit_pure.h"
#include "native/gm_native_compute_pure.h"
#include "native/gm_native_compute_runner.h"
#include "native/gm_native_hazard.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

static int g_suites_run = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

struct IbStats {
    uint32_t set_sh_pkts = 0;
    uint32_t dispatch_direct = 0;
    uint32_t dispatch_indirect = 0;
    uint32_t event_cs_flush = 0;
    uint32_t acquire_l0 = 0;
    uint32_t acquire_indirect = 0;
    uint32_t acquire_device = 0;
    uint32_t bad_packets = 0;
    uint32_t partial_tg_violations = 0;
};

static IbStats inspect_ib(const uint32_t *buf, uint32_t len_dw) {
    IbStats s;
    uint32_t pos = 0u;
    while (pos < len_dw) {
        const uint32_t hdr = buf[pos];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++pos;
            continue;
        }
        if ((hdr >> 30) != GM_NATIVE_PM4_TYPE3) {
            ++s.bad_packets;
            break;
        }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (pos + 1u + cnt > len_dw) {
            ++s.bad_packets;
            break;
        }
        if (op == GM_NATIVE_PM4_OP_SET_SH_REG) {
            ++s.set_sh_pkts;
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT) {
            if (cnt != 4u)
                ++s.bad_packets;
            const uint32_t init = buf[pos + 4u];
            if ((init & GM_NATIVE_DISP_PARTIAL_TG_EN) != 0u)
                ++s.partial_tg_violations;
            ++s.dispatch_direct;
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_INDIRECT) {
            if (cnt != 3u)
                ++s.bad_packets;
            const uint32_t init = buf[pos + 3u];
            if ((init & GM_NATIVE_DISP_PARTIAL_TG_EN) != 0u)
                ++s.partial_tg_violations;
            ++s.dispatch_indirect;
        } else if (op == GM_NATIVE_PM4_OP_EVENT_WRITE) {
            if (cnt != 1u || buf[pos + 1u] != GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH)
                ++s.bad_packets;
            else
                ++s.event_cs_flush;
        } else if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM) {
            if (cnt != 7u || buf[pos + 2u] != 0xFFFFFFFFu ||
                buf[pos + 3u] != GM_NATIVE_MEC_COHER_SIZE_HI) {
                ++s.bad_packets;
            } else {
                const uint32_t gcr = buf[pos + 7u];
                if (gcr == GM_NATIVE_GCR_CNTL_L0_COHERENT)
                    ++s.acquire_l0;
                else if (gcr == GM_NATIVE_GCR_CNTL_INDIRECT)
                    ++s.acquire_indirect;
                else if (gcr == GM_NATIVE_GCR_CNTL_HOST_VISIBLE)
                    ++s.acquire_device;
                else
                    ++s.bad_packets;
            }
        } else {
            ++s.bad_packets;
        }
        pos += 1u + cnt;
    }
    return s;
}

static gm_native_compute_dispatch_t make_sample_dispatch(uint64_t code_va,
                                                         uint64_t stage_va,
                                                         uint64_t aux_va,
                                                         uint32_t wave_size) {
    gm_native_compute_dispatch_t d = {};
    d.code_va = code_va;
    d.rsrc1 = 0x200C0003u;
    d.rsrc2 = 0x00001B88u;
    d.rsrc3 = 0x00000040u;
    d.compute_resource_limits = 0u;
    d.wave_size = wave_size;
    d.threads[0] = wave_size;
    d.threads[1] = 1u;
    d.threads[2] = 1u;
    d.groups[0] = 64u;
    d.groups[1] = 1u;
    d.groups[2] = 1u;
    d.user_data[0] = static_cast<uint32_t>(stage_va & 0xFFFFFFFFull);
    d.user_data[1] = static_cast<uint32_t>(stage_va >> 32);
    d.user_data[2] = static_cast<uint32_t>(aux_va & 0xFFFFFFFFull);
    d.user_data[3] = static_cast<uint32_t>(aux_va >> 32);
    d.num_user_sgprs = 4u;
    d.partial_tg_requested = false;
    return d;
}

static gm_native_blit_pipelines_t make_sample_blit_pipelines() {
    gm_native_blit_pipelines_t p = {};
    auto fill_k = [](gm_native_blit_kernel_desc_t &k, uint64_t va, uint32_t tx, uint32_t ty) {
        k.code_va = va;
        k.rsrc1 = 0x200C0002u;
        k.rsrc2 = 0x00001B88u;
        k.rsrc3 = 0x00000030u;
        k.compute_resource_limits = 0u;
        k.wave_size = 64u;
        k.threads[0] = tx;
        k.threads[1] = ty;
        k.threads[2] = 1u;
        k.num_user_sgprs = 4u;
    };
    fill_k(p.buf_copy_vec16, 0x0000000100100000ull, 64u, 1u);
    fill_k(p.buf_copy_byte,  0x0000000100100400ull, 64u, 1u);
    fill_k(p.buf_fill_u32,   0x0000000100100800ull, 64u, 1u);
    fill_k(p.buf_fill_byte,  0x0000000100100C00ull, 64u, 1u);
    fill_k(p.buf_to_tex,     0x0000000100101000ull, 8u, 8u);
    fill_k(p.tex_to_buf,     0x0000000100101400ull, 8u, 8u);
    fill_k(p.tex_to_tex,     0x0000000100101800ull, 8u, 8u);
    return p;
}

/* ---- Suite 1: Per-CB Hazard Tracker ---- */
static int test_hazard_tracker() {
    ++g_suites_run;

    CHECK(gm_native_hazard_env_enabled(nullptr) || !gm_native_hazard_env_enabled(nullptr));
    CHECK(gm_native_hazard_env_enabled(""));
    CHECK(gm_native_hazard_env_enabled("1"));
    CHECK(gm_native_hazard_env_enabled("true"));
    CHECK(!gm_native_hazard_env_enabled("0"));
    CHECK(!gm_native_hazard_env_enabled("false"));
    CHECK(!gm_native_hazard_env_enabled("OFF"));
    CHECK(!gm_native_hazard_env_enabled("no"));

    gm_native_hazard_tracker_t t;
    gm_native_hazard_init(&t, true);

    /* Independent BOs: 0 barriers emitted. */
    const gm_native_bo_access_t a1 = {0x1000ull, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_bo_access_t a2 = {0x2000ull, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_bo_access_t a3 = {0x1000ull, 4096ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_hazard_op_t op1 = {&a1, 1u, false, false, false, false};
    const gm_native_hazard_op_t op2 = {&a2, 1u, false, false, false, false};
    const gm_native_hazard_op_t op3 = {&a3, 1u, false, false, false, false};

    CHECK(gm_native_hazard_evaluate_and_record(&t, &op1) == GM_NATIVE_HAZARD_NONE);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op2) == GM_NATIVE_HAZARD_NONE);
    /* Non-overlapping range on same BO: 0 barriers emitted. */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op3) == GM_NATIVE_HAZARD_NONE);
    CHECK(t.l0_barriers == 0u);
    CHECK(t.barriers_elided == 2u);

    /* RAW on BO 0x1000 [0..4096): emits L0-only 0x180. */
    const gm_native_bo_access_t r1 = {0x1000ull, 1024ull, 1024ull, GM_NATIVE_HAZARD_ACCESS_READ};
    const gm_native_hazard_op_t op_raw = {&r1, 1u, false, false, false, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_raw) == GM_NATIVE_HAZARD_L0_COHERENT);
    CHECK(t.l0_barriers == 1u);

    /* RAR on BO 0x1000: 0 barriers emitted. */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_raw) == GM_NATIVE_HAZARD_NONE);
    CHECK(t.l0_barriers == 1u);

    /* WAR on BO 0x1000: emits L0-only 0x180. */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op1) == GM_NATIVE_HAZARD_L0_COHERENT);
    CHECK(t.l0_barriers == 2u);

    /* WAW on BO 0x1000: emits L0-only 0x180. */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op1) == GM_NATIVE_HAZARD_L0_COHERENT);
    CHECK(t.l0_barriers == 3u);

    /* Indirect args hazard: BO 0x1000 was written earlier; even after an intervening
     * L0 barrier on BO 0x2000, indirect_gen was NOT advanced so CP fetch MUST emit 0x18180! */
    const gm_native_bo_access_t r2 = {0x2000ull, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_hazard_op_t op_w2 = {&r2, 1u, false, false, false, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_w2) == GM_NATIVE_HAZARD_NONE);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_w2) == GM_NATIVE_HAZARD_L0_COHERENT);

    const gm_native_bo_access_t ind_acc = {0x1000ull, 0ull, 12ull, GM_NATIVE_HAZARD_ACCESS_INDIRECT};
    const gm_native_hazard_op_t op_ind = {&ind_acc, 1u, false, false, true, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_ind) == GM_NATIVE_HAZARD_INDIRECT);
    CHECK(t.indirect_barriers == 1u);

    /* Second indirect dispatch reading unchanged BO 0x1000: 0 barrier emitted! */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_ind) == GM_NATIVE_HAZARD_NONE);
    CHECK(t.indirect_barriers == 1u);

    /* Device barrier request -> GM_NATIVE_HAZARD_DEVICE (0x1C1C1). */
    const gm_native_hazard_op_t op_dev = {nullptr, 0u, false, false, false, true};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_dev) == GM_NATIVE_HAZARD_DEVICE);
    CHECK(t.device_barriers == 1u);

    /* Untracked resource access is ignored by automatic hazard tracker. */
    gm_native_hazard_init(&t, true);
    const gm_native_bo_access_t unt = {
        0x3000ull, 0ull, 4096ull,
        GM_NATIVE_HAZARD_ACCESS_WRITE | GM_NATIVE_HAZARD_ACCESS_UNTRACKED,
    };
    const gm_native_hazard_op_t op_unt = {&unt, 1u, false, false, false, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_unt) == GM_NATIVE_HAZARD_NONE);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_unt) == GM_NATIVE_HAZARD_NONE);
    CHECK(t.l0_barriers == 0u);

    /* Triage kill-switch GARNET_HAZARD_TRACK=0: always emits conservative L0 barrier. */
    gm_native_hazard_init(&t, false);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op1) == GM_NATIVE_HAZARD_NONE);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op2) == GM_NATIVE_HAZARD_L0_COHERENT);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op3) == GM_NATIVE_HAZARD_L0_COHERENT);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_ind) == GM_NATIVE_HAZARD_INDIRECT);
    CHECK(t.l0_barriers == 2u);
    CHECK(t.indirect_barriers == 1u);
    CHECK(t.barriers_elided == 0u);

    /* Table saturation fails closed conservatively (never misses a hazard). */
    gm_native_hazard_init(&t, true);
    for (uint32_t i = 0u; i < GM_NATIVE_HAZARD_TABLE_CAP + 4u; ++i) {
        const gm_native_bo_access_t a = {0x10000ull + i * 0x1000ull, 0ull, 4096ull,
                                         GM_NATIVE_HAZARD_ACCESS_WRITE};
        const gm_native_hazard_op_t op = {&a, 1u, false, false, false, false};
        (void)gm_native_hazard_evaluate_and_record(&t, &op);
    }
    const gm_native_bo_access_t late_r = {0x99990000ull, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ};
    const gm_native_hazard_op_t op_late = {&late_r, 1u, false, false, false, false};
    CHECK(gm_native_hazard_check(&t, &op_late) == GM_NATIVE_HAZARD_L0_COHERENT);

    return 0;
}

/* ---- Suite 2: Inline User-SGPR Packing + 15-dw Steady-State Elision + Indirect Dispatch ---- */
static int test_inline_sgprs_elision_and_indirect() {
    ++g_suites_run;

    const uint64_t stage_va = 0x0000000100200000ull;
    const uint64_t tier2_va = 0x0000000100300000ull;
    const uint64_t zero_va = 0x0000000100004000ull;
    const uint64_t bufs[8] = {
        0x0000000100400000ull, 0ull, 0x0000000100500000ull, 0x0000000100600000ull,
        0x0000000100700000ull, 0x0000000100800000ull, 0x0000000100900000ull, 0x0000000100A00000ull,
    };
    uint32_t sgprs[GM_NATIVE_COMPUTE_MAX_USER_SGPRS] = {};
    uint32_t n_sgprs = 0u;

    /* 6 inline buffer slots: bits 0, 1 (zero -> zero_page_va), 2, 4, 6, 7 => 4 + 12 = 16 SGPRs. */
    const uint32_t mask6 = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 4) | (1u << 6) | (1u << 7);
    CHECK(gm_native_pack_inline_user_sgprs(stage_va, tier2_va, mask6, bufs, 8u, zero_va, sgprs, &n_sgprs));
    CHECK(n_sgprs == 16u);
    CHECK((static_cast<uint64_t>(sgprs[1]) << 32 | sgprs[0]) == stage_va);
    CHECK((static_cast<uint64_t>(sgprs[3]) << 32 | sgprs[2]) == tier2_va);
    CHECK((static_cast<uint64_t>(sgprs[5]) << 32 | sgprs[4]) == bufs[0]);
    CHECK((static_cast<uint64_t>(sgprs[7]) << 32 | sgprs[6]) == zero_va); /* Slot 1 == 0 => zero_page */
    CHECK((static_cast<uint64_t>(sgprs[9]) << 32 | sgprs[8]) == bufs[2]);
    CHECK((static_cast<uint64_t>(sgprs[11]) << 32 | sgprs[10]) == bufs[4]);
    CHECK((static_cast<uint64_t>(sgprs[13]) << 32 | sgprs[12]) == bufs[6]);
    CHECK((static_cast<uint64_t>(sgprs[15]) << 32 | sgprs[14]) == bufs[7]);

    /* > 6 inline buffers must fail closed. */
    const uint32_t mask7 = mask6 | (1u << 3);
    CHECK(!gm_native_pack_inline_user_sgprs(stage_va, tier2_va, mask7, bufs, 8u, zero_va, sgprs, &n_sgprs));
    /* Bit 31 (Stage Binding Table slot) must fail closed. */
    CHECK(!gm_native_pack_inline_user_sgprs(stage_va, tier2_va, (1u << 31), bufs, 8u, zero_va, sgprs, &n_sgprs));

    /* Steady-state 100-dispatch WAW loop: 15 dwords/dispatch (10-dw L0 0x180 + 5-dw DISPATCH_DIRECT),
     * ZERO redundant SET_SH_REG after dispatch 0! */
    std::vector<uint32_t> ib_mem(4096u, 0u);
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, ib_mem.data(), static_cast<uint32_t>(ib_mem.size())));
    CHECK(gm_native_ib_emit_preamble(&ib, 0ull, 0u));

    gm_native_hazard_tracker_t h;
    gm_native_hazard_init(&h, true);
    gm_native_compute_encoder_t enc;
    CHECK(gm_native_encoder_init(&enc, &ib, &h));

    gm_native_compute_dispatch_t d = make_sample_dispatch(0x0000000100100000ull, stage_va, tier2_va, 64u);
    std::memcpy(d.user_data, sgprs, sizeof(d.user_data));
    d.num_user_sgprs = 16u;

    const gm_native_bo_access_t waw_acc = {bufs[0], 0ull, 4194304ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_hazard_op_t waw_op = {&waw_acc, 1u, false, false, false, false};

    CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &waw_op));
    const uint32_t after_first_dw = ib.len_dw;
    const IbStats stats_first = inspect_ib(ib.buf, ib.len_dw);
    CHECK(stats_first.bad_packets == 0u);
    CHECK(stats_first.partial_tg_violations == 0u);

    for (uint32_t i = 1u; i < 100u; ++i) {
        const uint32_t before = ib.len_dw;
        CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &waw_op));
        /* Exactly 15 dwords per steady-state WAW dispatch (10-dw L0 barrier + 5-dw DISPATCH_DIRECT). */
        CHECK(ib.len_dw - before == 15u);
    }
    const uint32_t steady_dw = ib.len_dw - after_first_dw;
    CHECK(steady_dw == 99u * 15u);

    /* Partial User-SGPR dirtying: change only s[8:9] => 1 coalesced 4-dw SET_SH_REG + 15 dw = 19 dw. */
    d.user_data[8] ^= 0x1000u;
    const uint32_t before_partial = ib.len_dw;
    CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &waw_op));
    CHECK(ib.len_dw - before_partial == 10u + 3u + 5u); /* 10-dw barrier + (2+1)-dw SET_SH_REG + 5-dw dispatch */

    /* Independent BO dispatch with unchanged bindings: ONLY 5-dw DISPATCH_DIRECT (0 barrier, 0 SET_SH_REG)! */
    const gm_native_bo_access_t ind_bo = {bufs[2], 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_hazard_op_t indep_op = {&ind_bo, 1u, false, false, false, false};
    const uint32_t before_indep = ib.len_dw;
    CHECK(gm_native_encoder_emit_dispatch(&enc, &d, &indep_op));
    CHECK(ib.len_dw - before_indep == 5u);

    /* Indirect compute dispatch reading bufs[2] (written above): MUST insert 10-dw 0x18180 + 4-dw DISPATCH_INDIRECT! */
    const uint32_t before_indir = ib.len_dw;
    CHECK(gm_native_encoder_emit_dispatch_indirect(&enc, &d, bufs[2], bufs[2], 0ull, nullptr));
    CHECK(ib.len_dw - before_indir == 10u + 4u);

    CHECK(gm_native_ib_finalize(&ib));
    CHECK((ib.len_dw & 7u) == 0u);

    const IbStats final_stats = inspect_ib(ib.buf, ib.len_dw);
    CHECK(final_stats.bad_packets == 0u);
    CHECK(final_stats.partial_tg_violations == 0u);
    CHECK(final_stats.dispatch_direct == 102u);
    CHECK(final_stats.dispatch_indirect == 1u);
    CHECK(final_stats.acquire_l0 == 100u);
    CHECK(final_stats.acquire_indirect == 1u);
    CHECK(final_stats.acquire_device == 1u);
    /* Only 1 extra SET_SH_REG packet emitted across all 102 steady-state dispatches (the s[8] update). */
    CHECK(final_stats.set_sh_pkts == stats_first.set_sh_pkts + 1u);
    return 0;
}

/* ---- Suite 3: Ragged dispatchThreads & Exhaustive 1D/2D/3D Grid Decomposition ---- */
static int verify_exact_decomp_coverage(const uint32_t threads[3],
                                        const uint32_t nom[3],
                                        uint32_t expected_regions) {
    gm_native_grid_decomp_t dec = {};
    CHECK(gm_native_decompose_compute_grid(threads, nom, &dec));
    CHECK(dec.count == expected_regions);
    CHECK(dec.count >= 1u && dec.count <= GM_NATIVE_MAX_DECOMPOSED_REGIONS);

    const size_t total = static_cast<size_t>(threads[0]) * threads[1] * threads[2];
    std::vector<uint8_t> hits(total, 0u);

    for (uint32_t r = 0u; r < dec.count; ++r) {
        const gm_native_grid_region_t &reg = dec.regions[r];
        CHECK(reg.groups[0] > 0u && reg.groups[1] > 0u && reg.groups[2] > 0u);
        CHECK(reg.local[0] > 0u && reg.local[1] > 0u && reg.local[2] > 0u);
        CHECK(reg.local[0] * reg.local[1] * reg.local[2] <= 1024u);
        gm::native::NativeRegionDispatch rd;
        CHECK(gm::native::gm_native_plan_region_dispatch(reg, nom, rd));
        for (uint32_t a = 0u; a < 3u; ++a) {
            CHECK(rd.start_wg[a] == reg.origin[a] / nom[a]);
            CHECK(rd.end_wg[a] == rd.start_wg[a] + reg.groups[a]);
        }
        CHECK(rd.has_start ==
              (reg.origin[0] != 0u || reg.origin[1] != 0u || reg.origin[2] != 0u));
        for (uint32_t gz = 0u; gz < reg.groups[2]; ++gz) {
            for (uint32_t gy = 0u; gy < reg.groups[1]; ++gy) {
                for (uint32_t gx = 0u; gx < reg.groups[0]; ++gx) {
                    for (uint32_t lz = 0u; lz < reg.local[2]; ++lz) {
                        for (uint32_t ly = 0u; ly < reg.local[1]; ++ly) {
                            for (uint32_t lx = 0u; lx < reg.local[0]; ++lx) {
                                /* Hardware global IDs use COMPUTE_START workgroup
                                 * coordinates and the compiled nominal stride. */
                                const uint32_t x = (rd.start_wg[0] + gx) * nom[0] + lx;
                                const uint32_t y = (rd.start_wg[1] + gy) * nom[1] + ly;
                                const uint32_t z = (rd.start_wg[2] + gz) * nom[2] + lz;
                                CHECK(x < threads[0] && y < threads[1] && z < threads[2]);
                                const size_t idx = (static_cast<size_t>(z) * threads[1] + y) * threads[0] + x;
                                CHECK(hits[idx] == 0u); /* Zero overlap */
                                hits[idx] = 1u;
                            }
                        }
                    }
                }
            }
        }
    }
    for (size_t i = 0; i < total; ++i)
        CHECK(hits[i] == 1u); /* Zero gaps */
    return 0;
}

static int test_ragged_dispatch_threads_and_decomposition() {
    ++g_suites_run;

    CHECK(gm_native_partial_tg_env_enabled(""));
    CHECK(gm_native_partial_tg_env_enabled("1"));
    CHECK(!gm_native_partial_tg_env_enabled("0"));
    CHECK(!gm_native_partial_tg_env_enabled("false"));

    /* 1D prime and ragged dimensions */
    {
        const uint32_t nom64[3] = {64u, 1u, 1u};
        const uint32_t t1[3] = {1u, 1u, 1u};
        const uint32_t t7[3] = {7u, 1u, 1u};
        const uint32_t t63[3] = {63u, 1u, 1u};
        const uint32_t t64[3] = {64u, 1u, 1u};
        const uint32_t t65[3] = {65u, 1u, 1u};
        const uint32_t t1009[3] = {1009u, 1u, 1u};
        if (verify_exact_decomp_coverage(t1, nom64, 1u) != 0) return 1;
        if (verify_exact_decomp_coverage(t7, nom64, 1u) != 0) return 1;
        if (verify_exact_decomp_coverage(t63, nom64, 1u) != 0) return 1;
        if (verify_exact_decomp_coverage(t64, nom64, 1u) != 0) return 1;
        if (verify_exact_decomp_coverage(t65, nom64, 2u) != 0) return 1;
        if (verify_exact_decomp_coverage(t1009, nom64, 2u) != 0) return 1;
    }

    /* 2D prime/ragged -> 4 regions */
    {
        const uint32_t nom[3] = {8u, 8u, 1u};
        const uint32_t t2d[3] = {29u, 19u, 1u};
        if (verify_exact_decomp_coverage(t2d, nom, 4u) != 0) return 1;
    }

    /* 3D prime/ragged -> worst-case 8 regions with 0 overlap and 0 gaps */
    {
        const uint32_t nom[3] = {8u, 4u, 4u};
        const uint32_t t3d[3] = {17u, 11u, 7u};
        if (verify_exact_decomp_coverage(t3d, nom, 8u) != 0) return 1;

        const uint32_t t3d_prime[3] = {37u, 23u, 13u};
        if (verify_exact_decomp_coverage(t3d_prime, nom, 8u) != 0) return 1;
    }

    /* dispatchThreads planner: uniform vs partial_threadgroups (grid_tiles & partition-observing) vs kill-switch */
    {
        gm_native_dispatch_threads_plan_t plan = {};
        const uint32_t nom[3] = {16u, 8u, 1u};

        const uint32_t t_unif[3] = {64u, 32u, 2u};
        CHECK(gm_native_plan_dispatch_threads(t_unif, nom, true, true, &plan));
        CHECK(plan.mode == GM_NATIVE_DT_UNIFORM);
        CHECK(!plan.uses_partial_variant);
        CHECK(!plan.partial_tg_en);
        CHECK(plan.decomp.count == 1u);
        CHECK(plan.decomp.regions[0].groups[0] == 4u &&
              plan.decomp.regions[0].groups[1] == 4u &&
              plan.decomp.regions[0].groups[2] == 2u);

        const uint32_t t_rag[3] = {500u, 19u, 3u};
        /* Partition-oblivious (uses_grid_tiles=true) => [256, 1, 1] ceil grid */
        CHECK(gm_native_plan_dispatch_threads(t_rag, nom, true, true, &plan));
        CHECK(plan.mode == GM_NATIVE_DT_PARTIAL_VARIANT);
        CHECK(plan.uses_partial_variant);
        CHECK(!plan.partial_tg_en);
        CHECK(plan.decomp.count == 1u);
        CHECK(plan.decomp.regions[0].local[0] == 256u &&
              plan.decomp.regions[0].local[1] == 1u &&
              plan.decomp.regions[0].local[2] == 1u);
        CHECK(plan.decomp.regions[0].groups[0] == 2u &&
              plan.decomp.regions[0].groups[1] == 19u &&
              plan.decomp.regions[0].groups[2] == 3u);
        CHECK(plan.grid_dims[0] == 500u && plan.grid_dims[1] == 19u && plan.grid_dims[2] == 3u);

        /* Partition-observing (uses_grid_tiles=false) => nominal ceil grid */
        CHECK(gm_native_plan_dispatch_threads(t_rag, nom, false, true, &plan));
        CHECK(plan.mode == GM_NATIVE_DT_PARTIAL_VARIANT);
        CHECK(plan.uses_partial_variant);
        CHECK(!plan.partial_tg_en);
        CHECK(plan.decomp.count == 1u);
        CHECK(plan.decomp.regions[0].local[0] == 16u &&
              plan.decomp.regions[0].local[1] == 8u &&
              plan.decomp.regions[0].local[2] == 1u);
        CHECK(plan.decomp.regions[0].groups[0] == 32u &&
              plan.decomp.regions[0].groups[1] == 3u &&
              plan.decomp.regions[0].groups[2] == 3u);

        /* Kill-switch GARNET_PARTIAL_TG=0 => decomposed exact regions, PARTIAL_TG_EN=0 */
        CHECK(gm_native_plan_dispatch_threads(t_rag, nom, true, false, &plan));
        CHECK(plan.mode == GM_NATIVE_DT_DECOMPOSED);
        CHECK(!plan.uses_partial_variant);
        CHECK(!plan.partial_tg_en);
        CHECK(plan.decomp.count == 4u); /* X and Y ragged, Z exact (nom=1) */
    }

    /* Runner plan: fail closed to decomposition when no partial variant exists,
     * and normalize partition-oblivious grids to the 1D linear dispatch expected
     * by NativeMetal-AMD's wg_x * 256 + lid_x lowering. */
    {
        gm_native_dispatch_threads_plan_t rplan = {};
        const uint32_t nom[3] = {16u, 8u, 1u};
        const uint32_t t_rag[3] = {500u, 19u, 3u};

        CHECK(gm::native::gm_native_runner_plan_dispatch_threads(t_rag, nom, false, true, false, &rplan));
        CHECK(rplan.mode == GM_NATIVE_DT_DECOMPOSED);
        CHECK(!rplan.uses_partial_variant);
        CHECK(!rplan.partial_tg_en);
        CHECK(rplan.decomp.count == 4u);

        CHECK(gm::native::gm_native_runner_plan_dispatch_threads(t_rag, nom, true, true, true, &rplan));
        CHECK(rplan.mode == GM_NATIVE_DT_PARTIAL_VARIANT);
        CHECK(rplan.uses_partial_variant);
        CHECK(!rplan.partial_tg_en);
        CHECK(rplan.decomp.count == 1u);
        CHECK(rplan.decomp.regions[0].local[0] == 256u &&
              rplan.decomp.regions[0].local[1] == 1u &&
              rplan.decomp.regions[0].local[2] == 1u);
        const uint64_t total = 500ull * 19ull * 3ull;
        const uint64_t groups = (total + 255ull) / 256ull;
        CHECK(groups == 112ull);
        CHECK(rplan.decomp.regions[0].groups[0] == groups);
        CHECK(rplan.decomp.regions[0].groups[1] == 1u);
        CHECK(rplan.decomp.regions[0].groups[2] == 1u);
        CHECK(groups * 256ull >= total);

        /* Partition-observing partial variants keep the nominal ceil grid. */
        CHECK(gm::native::gm_native_runner_plan_dispatch_threads(t_rag, nom, false, true, true, &rplan));
        CHECK(rplan.mode == GM_NATIVE_DT_PARTIAL_VARIANT);
        CHECK(rplan.decomp.regions[0].local[0] == 16u &&
              rplan.decomp.regions[0].local[1] == 8u &&
              rplan.decomp.regions[0].local[2] == 1u);
        CHECK(rplan.decomp.regions[0].groups[0] == 32u &&
              rplan.decomp.regions[0].groups[1] == 3u &&
              rplan.decomp.regions[0].groups[2] == 3u);

        /* 1D 10000-thread ragged dispatch with tg=(64,1,1): grid-tile -> (256,1,1) x 40;
         * partition-observing -> (64,1,1) x 157; fail-closed if lowered WG disagrees. */
        const uint32_t t10k[3] = {10000u, 1u, 1u};
        const uint32_t tg64[3] = {64u, 1u, 1u};
        const uint32_t tg256[3] = {256u, 1u, 1u};
        CHECK(gm::native::gm_native_runner_plan_dispatch_threads(t10k, tg64, true, true, true, &rplan));
        CHECK(rplan.decomp.regions[0].local[0] == 256u && rplan.decomp.regions[0].groups[0] == 40u);
        CHECK(gm::native::gm_native_runner_plan_dispatch_threads(t10k, tg64, false, true, true, &rplan));
        CHECK(rplan.decomp.regions[0].local[0] == 64u && rplan.decomp.regions[0].groups[0] == 157u);
        CHECK(gm::native::gm_native_validate_compiled_wg_size(true, false, true, tg64, tg256));
        CHECK(!gm::native::gm_native_validate_compiled_wg_size(true, false, false, tg64, tg256));
        CHECK(gm::native::gm_native_validate_compiled_wg_size(true, false, false, tg64, tg64));
    }

    /* Non-multiple origins must fail closed rather than mis-addressing global IDs. */
    {
        gm_native_grid_region_t bad = {};
        bad.origin[0] = 64u;
        bad.origin[1] = 4u;
        bad.origin[2] = 0u;
        bad.groups[0] = bad.groups[1] = bad.groups[2] = 1u;
        bad.local[0] = 8u;
        bad.local[1] = 4u;
        bad.local[2] = 1u;
        const uint32_t nom[3] = {16u, 8u, 1u};
        gm::native::NativeRegionDispatch rd;
        CHECK(!gm::native::gm_native_plan_region_dispatch(bad, nom, rd));
    }

    /* Hardware PARTIAL_TG_EN is strictly rejected in both direct and indirect emitters. */
    {
        uint32_t ib_mem[128] = {};
        gm_native_compute_ib_t ib;
        CHECK(gm_native_ib_init(&ib, ib_mem, 128u));
        gm_native_compute_encoder_t enc;
        CHECK(gm_native_encoder_init(&enc, &ib, nullptr));
        gm_native_compute_dispatch_t d = make_sample_dispatch(0x0000000100100000ull,
                                                              0x0000000100200000ull,
                                                              0x0000000100300000ull, 32u);
        d.partial_tg_requested = true;
        CHECK(!gm_native_encoder_emit_dispatch(&enc, &d, nullptr));
        CHECK(!gm_native_encoder_emit_dispatch_indirect(&enc, &d, 0x0000000100400000ull, 0ull, 0ull, nullptr));
    }

    /* Kernels that read num_workgroups get the indirect counts copied into their table first. */
    {
        uint32_t ib_mem[128] = {};
        gm_native_compute_ib_t ib;
        CHECK(gm_native_ib_init(&ib, ib_mem, 128u));
        gm_native_compute_encoder_t enc;
        CHECK(gm_native_encoder_init(&enc, &ib, nullptr));
        gm_native_compute_dispatch_t d = make_sample_dispatch(0x0000000100100000ull,
                                                              0x0000000100200000ull,
                                                              0x0000000100300000ull, 32u);
        d.indirect_num_wg_va = 0x0000000100500002ull;
        CHECK(!gm_native_encoder_emit_dispatch_indirect(&enc, &d, 0x0000000100400000ull, 0ull, 0ull, nullptr));
        d.indirect_num_wg_va = 0x00000001005001a0ull;
        CHECK(gm_native_encoder_emit_dispatch_indirect(&enc, &d, 0x0000000100400000ull, 0ull, 0ull, nullptr));
        const uint32_t *tail = ib_mem + ib.len_dw - 22u;
        for (uint32_t i = 0u; i < 3u; ++i, tail += 6u) {
            CHECK(tail[0] == gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_COPY_DATA, 4u));
            CHECK(tail[2] == 0x00400000u + 4u * i && tail[4] == 0x005001a0u + 4u * i);
        }
    }

    return 0;
}

/* ---- Suite 4: Pure-Native Blit / Fill / Copy PM4 & SDMA 7.0 Builders + Last-Row Bounds ---- */
static int test_blit_and_sdma7_builders() {
    ++g_suites_run;

    const gm_native_blit_pipelines_t pipes = make_sample_blit_pipelines();
    std::vector<uint32_t> ib_mem(1024u, 0u);
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, ib_mem.data(), static_cast<uint32_t>(ib_mem.size())));
    CHECK(gm_native_ib_emit_preamble(&ib, 0ull, 0u));

    gm_native_hazard_tracker_t h;
    gm_native_hazard_init(&h, true);
    gm_native_compute_encoder_t enc;
    CHECK(gm_native_encoder_init(&enc, &ib, &h));

    /* 1. copyFromBuffer:toBuffer: aligned 16B fast path */
    gm_native_blit_buf_copy_req_t c_req = {};
    c_req.src_bo_id = 0x10000ull;
    c_req.src_gpu_va = 0x0000000101000000ull;
    c_req.src_offset = 0ull;
    c_req.src_len = 65536ull;
    c_req.dst_bo_id = 0x20000ull;
    c_req.dst_gpu_va = 0x0000000102000000ull;
    c_req.dst_offset = 0ull;
    c_req.dst_len = 65536ull;
    c_req.size = 4096ull;

    gm_native_blit_params_t c_params[3] = {};
    uint32_t c_steps = 0u;
    gm_native_blit_buf_copy_plan_t c_plan = {};
    CHECK(gm_native_blit_emit_buf_copy(&enc, &pipes, &c_req, 0x0000000100500000ull,
                                       c_params, &c_steps, &c_plan) == GM_NATIVE_BLIT_OK);
    CHECK(c_steps == 1u);
    CHECK(c_plan.head_bytes == 0ull && c_plan.vec16_bytes == 4096ull && c_plan.tail_bytes == 0ull);
    CHECK(c_plan.sdma_eligible);
    CHECK(ib.l0_barriers_emitted == 0u);

    /* Unaligned head + 16B bulk + tail on disjoint dst BO => 0 barrier! */
    c_req.src_offset = 3ull;
    c_req.dst_bo_id = 0x30000ull;
    c_req.dst_gpu_va = 0x0000000103000000ull;
    c_req.dst_offset = 3ull;
    c_req.size = 4099ull; /* 13B head + 4080B vec16 + 6B tail */
    CHECK(gm_native_blit_emit_buf_copy(&enc, &pipes, &c_req, 0x0000000100500100ull,
                                       c_params, &c_steps, &c_plan) == GM_NATIVE_BLIT_OK);
    CHECK(c_steps == 3u);
    CHECK(c_plan.head_bytes == 13ull && c_plan.vec16_bytes == 4080ull && c_plan.tail_bytes == 6ull);
    CHECK(!c_plan.sdma_eligible);
    CHECK(ib.l0_barriers_emitted == 0u); /* RAR on src 0x10000, disjoint dst 0x30000 */

    /* Chained copy reading BO 0x30000 (just written!) => MUST emit 1 L0 0x180 barrier! */
    c_req.src_bo_id = 0x30000ull;
    c_req.src_gpu_va = 0x0000000103000000ull;
    c_req.src_offset = 0ull;
    c_req.dst_bo_id = 0x40000ull;
    c_req.dst_gpu_va = 0x0000000104000000ull;
    c_req.dst_offset = 0ull;
    c_req.size = 1024ull;
    CHECK(gm_native_blit_emit_buf_copy(&enc, &pipes, &c_req, 0x0000000100500200ull,
                                       c_params, &c_steps, &c_plan) == GM_NATIVE_BLIT_OK);
    CHECK(ib.l0_barriers_emitted == 1u);

    /* Overlap, OOB, and read-only rejection */
    {
        gm_native_blit_buf_copy_req_t bad = c_req;
        bad.dst_gpu_va = bad.src_gpu_va;
        bad.dst_offset = 512ull;
        CHECK(gm_native_blit_plan_buf_copy(&bad, &c_plan) == GM_NATIVE_BLIT_ERR_OVERLAP);

        bad = c_req;
        bad.src_offset = 65000ull;
        CHECK(gm_native_blit_plan_buf_copy(&bad, &c_plan) == GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS);

        bad = c_req;
        bad.dst_read_only = true;
        CHECK(gm_native_blit_plan_buf_copy(&bad, &c_plan) == GM_NATIVE_BLIT_ERR_READ_ONLY);
    }

    /* 2. fillBuffer:range:value: unaligned head + u32 + tail */
    {
        gm_native_blit_buf_fill_req_t f_req = {};
        f_req.dst_bo_id = 0x50000ull;
        f_req.dst_gpu_va = 0x0000000105000000ull;
        f_req.dst_offset = 1ull;
        f_req.dst_len = 4096ull;
        f_req.size = 100ull; /* 3B head + 96B u32 + 1B tail */
        f_req.value = 0xABu;
        gm_native_blit_params_t f_params[3] = {};
        uint32_t f_steps = 0u;
        gm_native_blit_buf_fill_plan_t f_plan = {};
        CHECK(gm_native_blit_emit_buf_fill(&enc, &pipes, &f_req, 0x0000000100500300ull,
                                           f_params, &f_steps, &f_plan) == GM_NATIVE_BLIT_OK);
        CHECK(f_steps == 3u);
        CHECK(f_plan.fill_word == 0xABABABABu);
        CHECK(f_plan.head_bytes == 3ull && f_plan.u32_bytes == 96ull && f_plan.tail_bytes == 1ull);
        CHECK(!f_plan.sdma_eligible);
        CHECK(ib.l0_barriers_emitted == 1u); /* Disjoint BO 0x50000 => 0 new barrier */

        f_req.dst_offset = 0ull;
        f_req.size = 256ull;
        CHECK(gm_native_blit_plan_buf_fill(&f_req, &f_plan) == GM_NATIVE_BLIT_OK);
        CHECK(f_plan.sdma_eligible);
    }

    /* 3. copyFromBuffer:toTexture: & copyFromTexture:toBuffer: tight last-row bounds */
    {
        gm_native_blit_buf_tex_req_t bt = {};
        bt.dir = GM_NATIVE_BLIT_BUF_TO_TEX;
        bt.buf_bo_id = 0x60000ull;
        bt.buf_gpu_va = 0x0000000106000000ull;
        bt.buf_offset = 0ull;
        /* width=10, height=4, bpp=4 => min_row=40, row_stride=64 => tight_slice = 3*64 + 40 = 232B */
        bt.buf_len = 232ull;
        bt.bytes_per_row = 64ull;
        bt.tex_bo_id = 0x70000ull;
        bt.tex_gpu_va = 0x0000000107000000ull; /* 64 KiB aligned */
        bt.tex_desc_va = 0x0000000107100000ull;
        bt.tex_width = 64u;
        bt.tex_height = 64u;
        bt.tex_depth = 1u;
        bt.tex_array_layers = 1u;
        bt.width = 10u;
        bt.height = 4u;
        bt.depth = 1u;
        bt.bpp = 4u;
        bt.block_dim = 1u;
        bt.tex_swizzle_mode = GM_NATIVE_SDMA7_SW_64KB_2D;

        gm_native_blit_params_t bt_param = {};
        gm_native_blit_buf_tex_plan_t bt_plan = {};
        CHECK(gm_native_blit_emit_buf_tex(&enc, &pipes, &bt, 0x0000000100500400ull,
                                          &bt_param, &bt_plan) == GM_NATIVE_BLIT_OK);
        CHECK(bt_plan.min_required_buf_bytes == 232ull);
        CHECK(bt_plan.sdma_tiled_eligible);

        /* 1 byte short of tight last row MUST fail closed! */
        bt.buf_len = 231ull;
        CHECK(gm_native_blit_plan_buf_tex(&bt, &bt_plan) == GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS);

        /* 3D tight last-row on last slice: depth=3, bytes_per_image=256 => 2*256 + 232 = 744B */
        bt.dir = GM_NATIVE_BLIT_TEX_TO_BUF;
        bt.tex_depth = 4u;
        bt.depth = 3u;
        bt.bytes_per_image = 256ull;
        bt.buf_len = 744ull;
        CHECK(gm_native_blit_emit_buf_tex(&enc, &pipes, &bt, 0x0000000100500500ull,
                                          &bt_param, &bt_plan) == GM_NATIVE_BLIT_OK);
        CHECK(bt_plan.min_required_buf_bytes == 744ull);
        /* RAW hazard on tex 0x70000 (written by B2T, read by T2B) + WAR on buf 0x60000 => +1 L0 barrier */
        CHECK(ib.l0_barriers_emitted == 2u);

        bt.buf_len = 743ull;
        CHECK(gm_native_blit_plan_buf_tex(&bt, &bt_plan) == GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS);

        /* Compressed 4x4 block (BC7, 16B/block): 10x6 px => 3x2 blocks, min_row=48, stride=64 => 1*64+48=112B */
        bt.depth = 1u;
        bt.tex_depth = 1u;
        bt.width = 10u;
        bt.height = 6u;
        bt.bpp = 16u;
        bt.block_dim = 4u;
        bt.bytes_per_row = 64ull;
        bt.bytes_per_image = 0ull;
        bt.buf_len = 112ull;
        CHECK(gm_native_blit_plan_buf_tex(&bt, &bt_plan) == GM_NATIVE_BLIT_OK);
        CHECK(bt_plan.min_required_buf_bytes == 112ull);
        bt.buf_len = 111ull;
        CHECK(gm_native_blit_plan_buf_tex(&bt, &bt_plan) == GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS);
    }

    /* 4. copyFromTexture:toTexture: (2D, 3D, array slices) */
    {
        gm_native_blit_tex_copy_req_t tt = {};
        tt.src_bo_id = 0x70000ull;
        tt.src_gpu_va = 0x0000000107000000ull;
        tt.src_desc_va = 0x0000000107100000ull;
        tt.src_width = 128u;
        tt.src_height = 128u;
        tt.src_depth = 1u;
        tt.src_array_layers = 6u;
        tt.src_mip_level = 1u; /* 64x64 */
        tt.src_slice = 2u;
        tt.dst_bo_id = 0x80000ull;
        tt.dst_gpu_va = 0x0000000108000000ull;
        tt.dst_desc_va = 0x0000000108100000ull;
        tt.dst_width = 128u;
        tt.dst_height = 128u;
        tt.dst_depth = 1u;
        tt.dst_array_layers = 6u;
        tt.dst_mip_level = 1u;
        tt.dst_slice = 1u;
        tt.width = 32u;
        tt.height = 32u;
        tt.depth = 1u;
        tt.slice_count = 4u;
        tt.bpp = 4u;
        tt.block_dim = 1u;

        gm_native_blit_params_t tt_param = {};
        gm_native_blit_tex_copy_plan_t tt_plan = {};
        CHECK(gm_native_blit_emit_tex_copy(&enc, &pipes, &tt, 0x0000000100500600ull,
                                           &tt_param, &tt_plan) == GM_NATIVE_BLIT_OK);
        CHECK(tt_plan.total_z_slices == 4u);
        CHECK(tt_plan.dispatch_groups[0] == 4u && tt_plan.dispatch_groups[1] == 4u &&
              tt_plan.dispatch_groups[2] == 4u);

        /* Slice OOB fails closed */
        tt.src_slice = 3u; /* 3 + 4 = 7 > 6 */
        CHECK(gm_native_blit_plan_tex_copy(&tt, &tt_plan) == GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS);

        /* 3D texture copy */
        tt.src_array_layers = 1u;
        tt.dst_array_layers = 1u;
        tt.src_slice = 0u;
        tt.dst_slice = 0u;
        tt.slice_count = 1u;
        tt.src_mip_level = 0u;
        tt.dst_mip_level = 0u;
        tt.src_depth = 16u;
        tt.dst_depth = 16u;
        tt.depth = 8u;
        CHECK(gm_native_blit_plan_tex_copy(&tt, &tt_plan) == GM_NATIVE_BLIT_OK);
        CHECK(tt_plan.dispatch_groups[2] == 8u);
    }

    CHECK(gm_native_ib_finalize(&ib));
    const IbStats stats = inspect_ib(ib.buf, ib.len_dw);
    CHECK(stats.bad_packets == 0u);
    CHECK(stats.partial_tg_violations == 0u);
    CHECK(stats.dispatch_direct == 11u); /* 1 + 3 + 1 + 3 + 1 + 1 + 1 */
    CHECK(stats.acquire_device == 1u);

    /* 5. GFX12 SDMA v7.0 direct hardware packet builders */
    {
        uint32_t gcr[GM_NATIVE_SDMA7_GCR_REQ_DWORDS] = {};
        CHECK(gm_native_sdma7_build_gcr_req(gcr) == 5u);
        CHECK(gcr[0] == GM_NATIVE_SDMA7_OP_GCR_REQ);
        CHECK(gcr[2] == ((GM_NATIVE_SDMA7_GCR_CNTL & 0xFFFFu) << 16u));
        CHECK(gcr[3] == ((GM_NATIVE_SDMA7_GCR_CNTL >> 16u) & 0x7u));

        uint32_t cp[GM_NATIVE_SDMA7_COPY_LINEAR_DWORDS] = {};
        CHECK(gm_native_sdma7_build_copy_linear(cp, 0x0000000101000000ull,
                                                0x0000000102000000ull, 4096ull, false));
        CHECK(cp[0] == 0x00000001u); /* OP=COPY(1), SUB_OP=LINEAR(0), CPV=0 */
        CHECK(cp[1] == 4095u);       /* count - 1 */
        CHECK(cp[2] == ((1u << 20u) | (1u << 28u))); /* NT MALL policy on src & dst */
        /* Overlapping SDMA copy fails closed */
        CHECK(!gm_native_sdma7_build_copy_linear(cp, 0x0000000101000000ull,
                                                 0x0000000101000800ull, 4096ull, false));

        uint32_t cf[GM_NATIVE_SDMA7_CONST_FILL_DWORDS] = {};
        CHECK(gm_native_sdma7_build_const_fill(cf, 0x0000000102000000ull, 1024ull, 0x12345678u));
        CHECK((cf[0] & 0xFFu) == GM_NATIVE_SDMA7_OP_CONST_FILL);
        CHECK((cf[0] >> 30u) == 2u); /* fill_size = dword */
        CHECK(cf[3] == 0x12345678u);
        CHECK(cf[4] == 1023u);
        /* Unaligned SDMA fill fails closed */
        CHECK(!gm_native_sdma7_build_const_fill(cf, 0x0000000102000002ull, 1024ull, 0u));

        gm_native_sdma7_tiled_sw_op_t tsw = {};
        tsw.tiled_va = 0x0000000107000000ull; /* 64 KiB aligned */
        tsw.linear_va = 0x0000000106000000ull;
        tsw.tiled_width = 256u;
        tsw.tiled_height = 256u;
        tsw.linear_pitch_px = 256u;
        tsw.linear_slice_pitch_px = 256u * 64u;
        tsw.copy_width = 64u;
        tsw.copy_height = 64u;
        tsw.bpe = 4u;
        tsw.swizzle_mode = GM_NATIVE_SDMA7_SW_64KB_2D;
        tsw.detile = true;
        tsw.dcc = false;

        uint32_t tsw_pkt[GM_NATIVE_SDMA7_TILED_SW_DCC_DWORDS] = {};
        uint32_t tsw_dw = 0u;
        CHECK(gm_native_sdma7_build_tiled_sub_window(&tsw, tsw_pkt, &tsw_dw));
        CHECK(tsw_dw == GM_NATIVE_SDMA7_TILED_SW_DWORDS);
        CHECK((tsw_pkt[0] & 0xFFFFu) == 0x0501u); /* OP=1, SUB_OP=5 */
        CHECK((tsw_pkt[0] & (1u << 31u)) != 0u);  /* DETILE=1 */
        CHECK((tsw_pkt[0] & (1u << 19u)) == 0u);  /* DCC=0 */

        /* Inline DCC pageoff (15 dwords, READ_CM=2) */
        tsw.dcc = true;
        CHECK(gm_native_sdma7_build_tiled_sub_window(&tsw, tsw_pkt, &tsw_dw));
        CHECK(tsw_dw == GM_NATIVE_SDMA7_TILED_SW_DCC_DWORDS);
        CHECK((tsw_pkt[0] & (1u << 19u)) != 0u);
        CHECK(tsw_pkt[14] == (GM_NATIVE_SDMA7_DCC_READ_CM_DECOMPRESS << GM_NATIVE_SDMA7_DCC_READ_CM_SHIFT));

        /* Unaligned tiled VA (<64 KiB) fails closed */
        tsw.tiled_va += 4096ull;
        CHECK(!gm_native_sdma7_build_tiled_sub_window(&tsw, tsw_pkt, &tsw_dw));
    }

    return 0;
}

/* ---- Suite 5: Texture/Image Hazard Appending + Runner Sizing Constants ---- */
static int test_texture_hazard_tracking_and_sizing() {
    ++g_suites_run;

    CHECK(gm::native::kNativeComputeCodeHeapBytes == 32ull * 1024ull * 1024ull);
    CHECK(gm::native::kDefaultCodeHeapBytes == 32ull * 1024ull * 1024ull);
    CHECK(gm::native::kNativeComputeIbRingSlots == 32u);
    CHECK(gm::native::kNativeMaxHazardAccesses == 64u);

    /* Read-read texture dispatches: elides redundant barrier. */
    gm_native_hazard_tracker_t t;
    gm_native_hazard_init(&t, true);

    std::vector<gm_native_bo_access_t> r1;
    const std::vector<uint64_t> buf_vas = {0x100000ull};
    const std::vector<uint32_t> buf_flags = {GM_NATIVE_HAZARD_ACCESS_READ};
    const std::vector<std::pair<uint64_t, bool>> tex_r = {{0x200000ull, false}};
    CHECK(gm::native::gm_native_append_texture_hazards(r1, buf_vas, buf_flags, tex_r));
    CHECK(r1.size() == 2u);
    const gm_native_hazard_op_t op_r1 = {r1.data(), static_cast<uint32_t>(r1.size()),
                                         false, false, false, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_r1) == GM_NATIVE_HAZARD_NONE);
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_r1) == GM_NATIVE_HAZARD_NONE);
    CHECK(t.l0_barriers == 0u);

    /* Texture read -> texture write (WAR) and write -> read (RAW): MUST emit L0 barriers. */
    std::vector<gm_native_bo_access_t> w1;
    const std::vector<std::pair<uint64_t, bool>> tex_w = {{0x200000ull, true}};
    CHECK(gm::native::gm_native_append_texture_hazards(w1, {}, {}, tex_w));
    CHECK(w1.size() == 1u);
    const gm_native_hazard_op_t op_w1 = {w1.data(), static_cast<uint32_t>(w1.size()),
                                         false, false, false, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_w1) == GM_NATIVE_HAZARD_L0_COHERENT); /* WAR */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_r1) == GM_NATIVE_HAZARD_L0_COHERENT); /* RAW */
    CHECK(t.l0_barriers == 2u);

    /* Texture write -> texture write (WAW): MUST emit L0 barrier. */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_w1) == GM_NATIVE_HAZARD_L0_COHERENT); /* WAR */
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_w1) == GM_NATIVE_HAZARD_L0_COHERENT); /* WAW */
    CHECK(t.l0_barriers == 4u);

    /* Independent texture BO write does NOT trigger barrier. */
    std::vector<gm_native_bo_access_t> w2;
    CHECK(gm::native::gm_native_append_texture_hazards(w2, {}, {}, {{0x300000ull, true}}));
    const gm_native_hazard_op_t op_w2 = {w2.data(), static_cast<uint32_t>(w2.size()),
                                         false, false, false, false};
    CHECK(gm_native_hazard_evaluate_and_record(&t, &op_w2) == GM_NATIVE_HAZARD_NONE);

    /* Zero backing VA fails closed (returns false -> caller disables hazard elision). */
    std::vector<gm_native_bo_access_t> bad_va;
    CHECK(!gm::native::gm_native_append_texture_hazards(bad_va, {}, {}, {{0ull, false}}));

    /* >64 combined accesses fail closed (returns false -> caller disables hazard elision). */
    std::vector<gm_native_bo_access_t> over;
    std::vector<std::pair<uint64_t, bool>> many;
    for (uint32_t i = 0u; i < gm::native::kNativeMaxHazardAccesses + 1u; ++i) {
        many.push_back({0x400000ull + i * 0x1000ull, false});
    }
    CHECK(!gm::native::gm_native_append_texture_hazards(over, {}, {}, many));

    /* Multi-ring deferred BO retirement queue: never frees while any ring is in flight. */
    {
        constexpr uint64_t kUmqTag = 1ull << 59;
        gm::native::MultiRingDeferredBoQueue<uint64_t> q;
        std::vector<uint64_t> freed;
        std::vector<std::function<void()>> cbs;
        int cb_hits = 0;
        auto free_fn = [&](uint64_t &bo) { freed.push_back(bo); bo = 0ull; };

        /* Idle / already-retired rings -> immediate free + callback. */
        uint64_t bo1 = 0x1000ull;
        q.enqueue_or_free(bo1, {kUmqTag | 5ull, 2ull, kUmqTag | 3ull},
                          {kUmqTag | 5ull, 2ull, kUmqTag | 3ull},
                          free_fn, cbs, [&]() { ++cb_hits; });
        CHECK(bo1 == 0ull);
        CHECK(q.pending_count() == 0u);
        CHECK(freed.size() == 1u && freed[0] == 0x1000ull);
        for (auto &fn : cbs) fn();
        cbs.clear();
        CHECK(cb_hits == 1);

        /* GFX ring still behind -> deferred until GFX catches up. */
        uint64_t bo2 = 0x2000ull;
        q.enqueue_or_free(bo2, {kUmqTag | 10ull, 3ull, kUmqTag | 7ull},
                          {kUmqTag | 10ull, 3ull, kUmqTag | 6ull},
                          free_fn, cbs, [&]() { ++cb_hits; });
        CHECK(bo2 == 0ull);
        CHECK(q.pending_count() == 1u);
        CHECK(freed.size() == 1u);

        /* Compute ring mismatching tag stays deferred; matching tag + GFX caught up reclaims. */
        q.reclaim({10ull, 3ull, kUmqTag | 7ull}, free_fn, cbs);
        CHECK(q.pending_count() == 1u);
        q.reclaim({kUmqTag | 10ull, 3ull, kUmqTag | 7ull}, free_fn, cbs);
        CHECK(q.pending_count() == 0u);
        CHECK(freed.size() == 2u && freed[1] == 0x2000ull);
        for (auto &fn : cbs) fn();
        cbs.clear();
        CHECK(cb_hits == 2);

        /* force_defer=true defers even when submitted==completed (in-flight submit window). */
        uint64_t bo_inflight = 0x2800ull;
        q.enqueue_or_free(bo_inflight, {kUmqTag | 10ull, 3ull, kUmqTag | 7ull},
                          {kUmqTag | 10ull, 3ull, kUmqTag | 7ull},
                          free_fn, cbs, [&]() { ++cb_hits; }, /*force_defer=*/true);
        CHECK(bo_inflight == 0ull);
        CHECK(q.pending_count() == 1u);
        CHECK(freed.size() == 2u);
        q.reclaim({kUmqTag | 10ull, 3ull, kUmqTag | 7ull}, free_fn, cbs);
        CHECK(q.pending_count() == 0u);
        CHECK(freed.size() == 3u && freed[2] == 0x2800ull);
        for (auto &fn : cbs) fn();
        cbs.clear();
        CHECK(cb_hits == 3);

        /* 4th ring (gfx_comp_seq) tracks GFX-side ACE gang independently of compute_seq
         * and drains cleanly to 0 across Compute + SDMA + GFX + GFX-Compute. */
        constexpr uint64_t kCompTag = 2ull << 59;
        uint64_t bo_gang = 0x2c00ull;
        q.enqueue_or_free(bo_gang, {0ull, 4ull, kUmqTag | 8ull, kCompTag | 5ull},
                          {0ull, 4ull, kUmqTag | 8ull, kCompTag | 4ull},
                          free_fn, cbs, [&]() { ++cb_hits; });
        CHECK(q.pending_count() == 1u);
        /* Advancing compute_seq alone does not satisfy gfx_comp_seq; advancing gfx_comp_seq does. */
        q.reclaim({kCompTag | 9ull, 4ull, kUmqTag | 8ull, kCompTag | 4ull}, free_fn, cbs);
        CHECK(q.pending_count() == 1u);
        q.reclaim({0ull, 4ull, kUmqTag | 8ull, kCompTag | 5ull}, free_fn, cbs);
        CHECK(q.pending_count() == 0u);
        CHECK(freed.size() == 4u && freed[3] == 0x2c00ull);
        for (auto &fn : cbs) fn();
        cbs.clear();
        CHECK(cb_hits == 4);

        /* drain_all frees remaining entries on device teardown. */
        uint64_t bo3 = 0x3000ull;
        q.enqueue_or_free(bo3, {kUmqTag | 20ull, 0ull, 0ull},
                          {kUmqTag | 10ull, 0ull, 0ull},
                          free_fn, cbs, [&]() { ++cb_hits; });
        CHECK(q.pending_count() == 1u);
        q.drain_all(free_fn, cbs);
        CHECK(q.pending_count() == 0u);
        CHECK(freed.size() == 5u && freed[4] == 0x3000ull);
        for (auto &fn : cbs) fn();
        CHECK(cb_hits == 5);
    }

    /* Staged IOSurface retire gating (ioaccel_vram does not force scheduleAtRetire)
     * and area-limited clear preservation (partial scissor clear never overwrites whole). */
    CHECK(!gm::native::iosurface_write_needs_staged_retire(false, false));
    CHECK(!gm::native::iosurface_write_needs_staged_retire(true, true));
    CHECK(gm::native::iosurface_write_needs_staged_retire(true, false));
    CHECK(gm::native::render_clear_overwrites_whole(false, true, 128u, 128u, 128u, 128u));
    CHECK(!gm::native::render_clear_overwrites_whole(true, true, 128u, 128u, 128u, 128u));
    CHECK(!gm::native::render_clear_overwrites_whole(false, false, 128u, 128u, 128u, 128u));
    CHECK(!gm::native::render_clear_overwrites_whole(false, true, 256u, 128u, 128u, 128u));

    /* SDMA errno -> Compute fallback truth table + 32-bit pattern SGPR packing (HiZ 0xFFFF0000u). */
    CHECK(!gm_native_sdma_errno_should_fallback_compute(0));
    CHECK(gm_native_sdma_errno_should_fallback_compute(-12));
    CHECK(gm_native_sdma_errno_should_fallback_compute(12));
    CHECK(gm_native_sdma_errno_should_fallback_compute(-28));
    CHECK(gm_native_sdma_errno_should_fallback_compute(-45));
    CHECK(gm_native_sdma_errno_should_fallback_compute(-95));
    CHECK(gm_native_sdma_errno_should_fallback_compute(-102));
    CHECK(!gm_native_sdma_errno_should_fallback_compute(-22));
    CHECK(!gm_native_sdma_errno_should_fallback_compute(-5));
    uint32_t fsg[5] = {};
    gm_native_compute_blit_pack_fill_u32_sgprs(0x123456789000ull, 0x4000ull, 0xFFFF0000u, fsg);
    CHECK(fsg[0] == 0x56789000u && fsg[1] == 0x1234u &&
          fsg[2] == 0x4000u && fsg[3] == 0u && fsg[4] == 0xFFFF0000u);
    gm_native_compute_blit_pack_fill_sgprs(0x2000ull, 0x100u, 0xABu, fsg);
    CHECK(fsg[4] == 0xABABABABu);

    return 0;
}

} // namespace

int main() {
    if (test_hazard_tracker() != 0) return 1;
    if (test_inline_sgprs_elision_and_indirect() != 0) return 1;
    if (test_ragged_dispatch_threads_and_decomposition() != 0) return 1;
    if (test_blit_and_sdma7_builders() != 0) return 1;
    if (test_texture_hazard_tracking_and_sizing() != 0) return 1;
    std::printf("test_native_m1_compblit: %d/5 suites PASS (hazard, elision, ragged, blit+SDMA7, tex-hazard+sizing)\n",
                g_suites_run);
    return 0;
}
