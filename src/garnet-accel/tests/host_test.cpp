// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan verification suite for garnetaccel_pure.h, GarnetMetalOps.h,
// GarnetDisplayOps.h, Info.plist/kmod_info.c consistency, and ops-header parity.
#include "garnetaccel_pure.h"
#include "../../garnet/tests/garnet_version_check.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifndef BRING_ROOT
#define BRING_ROOT "../../.."
#endif
#ifndef ACCEL_ROOT
#define ACCEL_ROOT ".."
#endif

namespace {

int gPass = 0;
int gFail = 0;

void check(const char *label, bool cond) {
    if (cond) {
        ++gPass;
    } else {
        ++gFail;
        fprintf(stderr, "FAIL: %s\n", label);
    }
}

// Dummy callbacks for ops-table validation tests.
void *stub_open(void *, void *) { return nullptr; }
void stub_close(void *) {}
int stub_populate(uint8_t *, uint32_t) { return 0; }
void *stub_stamp_mem(void *, uint32_t *) { return nullptr; }
volatile uint32_t *stub_stamp_va(void *) { return nullptr; }
int stub_task_win(void *, uint32_t, uint64_t *, uint64_t *) { return 0; }
int stub_disp_hook(void *, uint32_t, uint32_t, void *, const uint64_t *, uint32_t, uint64_t *) {
    return 0;
}
int32_t stub_native_open(void *, void *, void *, void *, uint32_t, void **) { return 0; }
int32_t stub_pre_register(void *, void *) { return 0; }
int32_t stub_telemetry(void *, int32_t *, uint32_t *, uint32_t *) { return 0; }
int32_t stub_telemetry_v2(void *, GarnetTelemetryV2 *) { return 0; }
int32_t stub_gpu_time(void *, void *, uint64_t *, uint64_t *) { return 0; }
int32_t stub_sub_open(void *, void *, void *, void *, uint32_t, void *, void **) { return 0; }
void stub_sub_close(void *, void *, uint32_t) {}
int32_t stub_sub_ext(void *, void *, uint32_t, void *, void *, void *, void *) { return 0; }
int32_t stub_sub_mem(void *, void *, uint32_t, uint32_t *, void **) { return 0; }

int stub_disp_snap(void *, GarnetDispSnap *) { return 0; }
int stub_disp_power(void *, uint32_t) { return 0; }

GarnetMetalOps make_valid_ops(uint32_t abi, uint32_t size) {
    GarnetMetalOps o {};
    o.magic = GARNET_METAL_OPS_MAGIC;
    o.abi = abi;
    o.size = size;
    o.kext_build = 200u;
    o.device_open = stub_open;
    o.device_close = stub_close;
    o.populate_config = stub_populate;
    o.stamp_memory = stub_stamp_mem;
    o.stamp_va = stub_stamp_va;
    o.task_window = stub_task_win;
    return o;
}

void fix_edid_block(uint8_t *blk, bool isBlock0) {
    memset(blk, 0, 128u);
    if (isBlock0) {
        blk[0] = 0x00u;
        for (int i = 1; i <= 6; ++i) blk[i] = 0xFFu;
        blk[7] = 0x00u;
        blk[8] = 0x1Eu;
        blk[9] = 0x6Du;
    } else {
        blk[0] = 0x02u;
        blk[1] = 0x03u;
    }
    uint32_t sum = 0u;
    for (int i = 0; i < 127; ++i) sum += blk[i];
    blk[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

GarnetDispSnap make_fixed_snap(uint32_t index) {
    GarnetDispSnap s {};
    GarnetDispGeom g {};
    garnetdisp_geom_for_index(index, &g);
    s.index = g.index;
    s.otg = g.otg;
    s.ddcLine = g.ddcLine;
    s.w = g.w;
    s.h = g.h;
    s.pitchBytes = g.pitchBytes;
    s.fmt = g.fmt;
    s.refresh1616 = g.refresh1616;
    s.pixHz = g.pixHz;
    s.aperPhys = 0x40000000ull;
    s.aperLen = g.aperLen;
    s.mcA = 0x8000000000ull;
    s.mcB = 0x8001000000ull;
    s.edidLen = GARNET_DISP_EDID_BYTES;
    fix_edid_block(s.edid, true);
    fix_edid_block(s.edid + 128, false);
    return s;
}

GarnetDispSnap make_dynamic_snap(uint32_t index, uint32_t otg, uint32_t ddc,
                                 uint32_t w, uint32_t h, uint32_t refreshHz,
                                 uint64_t pixHz, uint32_t edidBlocks) {
    GarnetDispSnap s {};
    s.index = index;
    s.otg = otg;
    s.ddcLine = ddc;
    s.w = w;
    s.h = h;
    s.pitchBytes = w * 4u;
    s.fmt = GARNET_DISP_FMT_ARGB8888;
    s.refresh1616 = refreshHz << 16;
    s.pixHz = pixHz;
    s.aperPhys = 0x50000000ull;
    s.aperLen = static_cast<uint64_t>(s.pitchBytes) * static_cast<uint64_t>(h);
    s.mcA = 0x8100000000ull;
    s.mcB = 0x8104000000ull;
    s.edidLen = edidBlocks * 128u;
    fix_edid_block(s.edid, true);
    if (edidBlocks == 2u) {
        fix_edid_block(s.edid + 128, false);
    }
    return s;
}

bool read_file_bytes(const std::string &path, std::string &out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

void test_boot_arg_gates() {
    using namespace garnetaccel;
    check("aux_enabled absent", aux_enabled(false, 0u));
    check("aux_enabled =1", aux_enabled(true, 1u));
    check("aux_enabled =0 kills", !aux_enabled(true, 0u));

    check("gl_enabled absent", gl_enabled(false, 0u));
    check("gl_enabled =1", gl_enabled(true, 1u));
    check("gl_enabled =0 disables", !gl_enabled(true, 0u));

    check("ioreport_enabled absent defaults ON", ioreport_enabled(false, 0u));
    check("ioreport_enabled =1 stays ON", ioreport_enabled(true, 1u));
    check("ioreport_enabled =2 stays ON", ioreport_enabled(true, 2u));
    check("ioreport_enabled =0 kills", !ioreport_enabled(true, 0u));

    check("metal_ws_on absent", metal_ws_on(false, 0u));
    check("metal_ws_on =1", metal_ws_on(true, 1u));
    check("metal_ws_on =0", !metal_ws_on(true, 0u));

    check("m6_on absent", !m6_on(false, 1u));
    check("m6_on =0", !m6_on(true, 0u));
    check("m6_on =1", m6_on(true, 1u));
    check("m6_on =2 rejected", !m6_on(true, 2u));

    check("fb_metal_ws_blocks when m6 off", fb_metal_ws_blocks(true, false));
    check("fb_metal_ws_blocks cleared when m6 on", !fb_metal_ws_blocks(true, true));
    check("fb_metal_ws_blocks false when metal-ws absent", !fb_metal_ws_blocks(false, false));

    check("multi_display_enabled absent defaults ON", multi_display_enabled(false, 0u, false, 0u));
    check("multi_display_enabled garnet-multi-display=0 disables", !multi_display_enabled(true, 0u, false, 0u));
    check("multi_display_enabled garnet-multi-display=1 overrides legacy =0", multi_display_enabled(true, 1u, true, 0u));
    check("multi_display_enabled garnet-multi-display=0 overrides legacy =1", !multi_display_enabled(true, 0u, true, 1u));
    check("multi_display_enabled legacy garnet-dual-display=0 disables when canonical absent", !multi_display_enabled(false, 0u, true, 0u));

    check("fb_secondary_blocked_multi default boot allows secondary FB",
          !fb_secondary_blocked_multi(false, 1u, false, 1u, false, 0u, false, 0u));
    check("fb_secondary_blocked_multi garnet-multi-display=0 blocks secondary FB",
          fb_secondary_blocked_multi(true, 0u, false, 1u, false, 0u, false, 0u));
    check("fb_secondary_blocked_multi garnet-multi-display=1 overrides legacy =0 and metal-ws=1",
          !fb_secondary_blocked_multi(true, 1u, true, 0u, true, 1u, false, 0u));
    check("fb_secondary_blocked_multi legacy garnet-dual-display=0 blocks when canonical absent",
          fb_secondary_blocked_multi(false, 1u, true, 0u, false, 0u, false, 0u));
    check("fb_secondary_blocked_multi explicit garnet-m6=1 overrides garnet-multi-display=0",
          !fb_secondary_blocked_multi(true, 0u, false, 0u, false, 0u, true, 1u));

    check("dual_display_enabled absent defaults ON", dual_display_enabled(false, 0u));
    check("dual_display_enabled =0 disables", !dual_display_enabled(true, 0u));
    check("dual_display_enabled =1 stays ON", dual_display_enabled(true, 1u));

    // Secondary FB boot-arg decoupling matrix:
    // - default boot (no boot-args) allows secondary FB
    // - garnet-dual-display=0 blocks secondary FB
    // - explicit garnet-metal-ws=1 is NOT neutralized by default-ON absent garnet-dual-display
    // - explicit garnet-dual-display=1 or garnet-m6=1 overrides explicit garnet-metal-ws=1
    // - explicit garnet-metal-ws=0 does not block secondary FB
    check("fb_secondary_blocked default boot allows secondary FB",
          !fb_secondary_blocked(false, 1u, false, 0u, false, 0u));
    check("fb_secondary_blocked garnet-dual-display=0 blocks secondary FB",
          fb_secondary_blocked(true, 0u, false, 0u, false, 0u));
    check("fb_secondary_blocked explicit garnet-metal-ws=1 NOT neutralized by default-ON dual-display",
          fb_secondary_blocked(false, 1u, true, 1u, false, 0u));
    check("fb_secondary_blocked explicit garnet-dual-display=1 overrides garnet-metal-ws=1",
          !fb_secondary_blocked(true, 1u, true, 1u, false, 0u));
    check("fb_secondary_blocked explicit garnet-m6=1 overrides garnet-metal-ws=1",
          !fb_secondary_blocked(false, 1u, true, 1u, true, 1u));
    check("fb_secondary_blocked explicit garnet-m6=1 overrides garnet-dual-display=0",
          !fb_secondary_blocked(true, 0u, false, 0u, true, 1u));
    check("fb_secondary_blocked explicit garnet-metal-ws=0 allows secondary FB",
          !fb_secondary_blocked(false, 1u, true, 0u, false, 0u));
}

void test_metal_ops_and_asan_short_buffers() {
    using namespace garnetaccel;

    check("ops_check null", ops_check(nullptr) == kOpsNull);

    GarnetMetalOps o = make_valid_ops(GARNET_METAL_ABI, GARNET_METAL_OPS_V6);
    check("ops_check valid ABI 6", ops_check(&o) == kOpsOk);

    GarnetMetalOps bad = o;
    bad.magic ^= 1u;
    check("ops_check bad magic", ops_check(&bad) == kOpsMagic);

    bad = o;
    bad.abi = 0u;
    check("ops_check abi 0", ops_check(&bad) == kOpsAbi);

    bad = o;
    bad.size = GARNET_METAL_OPS_MIN - 4u;
    check("ops_check short size", ops_check(&bad) == kOpsSize);

    // Every required ABI-1 callback must fail closed when NULL.
    bad = o; bad.device_open = nullptr;     check("ops_check missing device_open", ops_check(&bad) == kOpsMissing);
    bad = o; bad.device_close = nullptr;    check("ops_check missing device_close", ops_check(&bad) == kOpsMissing);
    bad = o; bad.populate_config = nullptr; check("ops_check missing populate_config", ops_check(&bad) == kOpsMissing);
    bad = o; bad.stamp_memory = nullptr;    check("ops_check missing stamp_memory", ops_check(&bad) == kOpsMissing);
    bad = o; bad.stamp_va = nullptr;        check("ops_check missing stamp_va", ops_check(&bad) == kOpsMissing);
    bad = o; bad.task_window = nullptr;     check("ops_check missing task_window", ops_check(&bad) == kOpsMissing);

    // ASan exact-size short-buffer bounds checks for ABI 1..7 tables.
    const uint32_t abiSizes[7] = {
        GARNET_METAL_OPS_MIN,
        GARNET_METAL_OPS_V2,
        GARNET_METAL_OPS_V3,
        GARNET_METAL_OPS_V4,
        GARNET_METAL_OPS_V5,
        GARNET_METAL_OPS_V6,
        GARNET_METAL_OPS_V7,
    };
    for (uint32_t idx = 0u; idx < 7u; ++idx) {
        const uint32_t abi = idx + 1u;
        const uint32_t sz = abiSizes[idx];
        void *buf = malloc(sz);
        check("malloc short ops buffer", buf != nullptr);
        memset(buf, 0, sz);
        GarnetMetalOps full = make_valid_ops(abi, sz);
        full.caps = GARNET_CAP_VHOOK | GARNET_CAP_NATIVE_OPEN |
                    GARNET_CAP_PRE_REGISTER | GARNET_CAP_TELEMETRY |
                    GARNET_CAP_TELEMETRY_V2 | GARNET_CAP_TELEMETRY_V3 |
                    GARNET_CAP_ACCEL_LIFECYCLE;
        full.disp_flags = GARNET_DISP_F_ON;
        full.disp_hook = stub_disp_hook;
        full.native_open = stub_native_open;
        full.pre_register = stub_pre_register;
        full.get_telemetry = stub_telemetry;
        full.get_telemetry_v2 = stub_telemetry_v2;
        full.get_client_gpu_time = stub_gpu_time;
        full.submitter_open = stub_sub_open;
        full.submitter_close = stub_sub_close;
        full.submitter_external_method = stub_sub_ext;
        full.submitter_client_memory = stub_sub_mem;
        full.get_telemetry_v3 = [](void *, GarnetTelemetryV3 *) -> int32_t { return 0; };
        memcpy(buf, &full, sz);
        const auto *shortOps = static_cast<const GarnetMetalOps *>(buf);

        check("short ops valid ABI 1+", ops_check(shortOps) == kOpsOk);
        check("short ops disp_enabled gated by abi>=2", disp_enabled(shortOps) == (abi >= 2u));
        check("short ops native_open_usable gated by abi>=3", native_open_usable(shortOps) == (abi >= 3u));
        check("short ops link_usable gated by abi>=4", link_usable(shortOps) == (abi >= 4u));
        check("short ops telemetry_enabled gated by abi>=5", telemetry_enabled(shortOps) == (abi >= 5u));
        check("short ops telemetry_v2_enabled gated by abi>=6", telemetry_v2_enabled(shortOps) == (abi >= 6u));
        check("short ops submitter_enabled gated by abi>=6", submitter_enabled(shortOps) == (abi >= 6u));
        check("short ops telemetry_v3_enabled gated by abi>=7", telemetry_v3_enabled(shortOps) == (abi >= 7u));
        check("short ops ABI 8 helpers false on abi<8 without OOB read",
              !restart_cb_enabled(shortOps) &&
              !describe_allocs_enabled(shortOps) &&
              !purgeable_enabled(shortOps) &&
              !display_triage_enabled(shortOps) &&
              !vrr_stamp_enabled(shortOps) &&
              !lifecycle_enabled(shortOps) &&
              !swap_copy_enabled(shortOps));
        free(buf);
    }

    // Full ABI 6 capability gating.
    GarnetMetalOps v6 = make_valid_ops(6u, GARNET_METAL_OPS_V6);
    v6.caps = GARNET_CAP_TELEMETRY_V2;
    v6.get_telemetry_v2 = stub_telemetry_v2;
    check("telemetry_v2_enabled true with cap + fn", telemetry_v2_enabled(&v6));
    check("submitter_enabled false until all 5 callbacks set", !submitter_enabled(&v6));

    v6.get_client_gpu_time = stub_gpu_time;
    v6.submitter_open = stub_sub_open;
    v6.submitter_close = stub_sub_close;
    v6.submitter_external_method = stub_sub_ext;
    v6.submitter_client_memory = stub_sub_mem;
    check("submitter_enabled true when all ABI 6 submitter hooks set", submitter_enabled(&v6));

    v6.submitter_client_memory = nullptr;
    check("submitter_enabled false when submitter_client_memory NULL", !submitter_enabled(&v6));
    v6.submitter_client_memory = stub_sub_mem;
    v6.caps = 0u;
    check("telemetry_v2_enabled false without cap bit", !telemetry_v2_enabled(&v6));
    check("submitter_enabled false without cap bit", !submitter_enabled(&v6));
    v6.caps = GARNET_CAP_TELEMETRY_V2;

    // Independently verify ABI version guard even when struct size == GARNET_METAL_OPS_V6.
    GarnetMetalOps v5Large = v6;
    v5Large.abi = 5u;
    check("telemetry_v2_enabled false on abi 5 even with V6 size", !telemetry_v2_enabled(&v5Large));
    check("submitter_enabled false on abi 5 even with V6 size", !submitter_enabled(&v5Large));
    check("telemetry_v3_enabled false on abi 6", !telemetry_v3_enabled(&v6));

    // ABI 7 telemetry v3 capability gating.
    GarnetMetalOps v7 = make_valid_ops(7u, GARNET_METAL_OPS_V7);
    v7.caps = GARNET_CAP_TELEMETRY_V2 | GARNET_CAP_TELEMETRY_V3;
    v7.get_telemetry_v3 = [](void *, GarnetTelemetryV3 *) -> int32_t { return 0; };
    check("telemetry_v3_enabled true with ABI 7 cap + fn", telemetry_v3_enabled(&v7));
    v7.caps = GARNET_CAP_TELEMETRY_V2;
    check("telemetry_v3_enabled false without V3 cap", !telemetry_v3_enabled(&v7));
    v7.caps = GARNET_CAP_TELEMETRY_V2 | GARNET_CAP_TELEMETRY_V3;
    v7.abi = 6u;
    check("telemetry_v3_enabled false on abi 6 even with V7 size", !telemetry_v3_enabled(&v7));

    // nuc_plan and nuc_result: 'GRNT' must NEVER fall through to family.
    check("nuc_plan non-GRNT goes to family",
          nuc_plan(0u, false, false, nullptr, false) == kNucFamily);
    check("nuc_plan GRNT with aux off -> unsupported",
          nuc_plan(GARNET_METAL_UC_GARNETN, false, true, &v6, true) == kNucUnsupported);
    check("nuc_plan GRNT with gate fail -> unsupported",
          nuc_plan(GARNET_METAL_UC_GARNETN, true, false, &v6, true) == kNucUnsupported);
    check("nuc_plan GRNT with no device -> unsupported",
          nuc_plan(GARNET_METAL_UC_GARNETN, true, true, &v6, false) == kNucUnsupported);
    check("nuc_plan GRNT with ABI 6 submitter -> native",
          nuc_plan(GARNET_METAL_UC_GARNETN, true, true, &v6, true) == kNucNative);

    GarnetMetalOps v3 = make_valid_ops(3u, GARNET_METAL_OPS_V3);
    v3.caps = GARNET_CAP_NATIVE_OPEN;
    v3.native_open = stub_native_open;
    check("nuc_plan GRNT with ABI 3 native_open -> native",
          nuc_plan(GARNET_METAL_UC_GARNETN, true, true, &v3, true) == kNucNative);
    v3.native_open = nullptr;
    check("nuc_plan GRNT with NULL native_open -> unsupported",
          nuc_plan(GARNET_METAL_UC_GARNETN, true, true, &v3, true) == kNucUnsupported);

    check("nuc_result success + client -> success", nuc_result(kIoSuccess, true) == kIoSuccess);
    check("nuc_result success + null client -> internal error",
          nuc_result(kIoSuccess, false) == kIoInternalError);
    check("nuc_result error propagates unchanged", nuc_result(-536870206, true) == -536870206);

    // Other small policy helpers.
    check("config_keep", config_keep(true, 0) && !config_keep(true, -1) && !config_keep(false, 0));
    check("factory_allowed", factory_allowed(true, GARNET_FACT_ALL, GARNET_FACT_RESOURCE) &&
                             factory_allowed(true, 0xFu, GARNET_FACT_MEMORYMAP) &&
                             !factory_allowed(true, 0xDu, GARNET_FACT_MEMORYMAP) &&
                             !factory_allowed(false, GARNET_FACT_ALL, GARNET_FACT_RESOURCE));
    check("mm_result", mm_result(true, true, 0) && !mm_result(true, true, 1) && !mm_result(true, false, 0));
    check("GARNET_MM_FREE constant", GARNET_MM_FREE == 3u);
    check("pipe_choice", pipe_choice(true, true) == kPipeOurs &&
                         pipe_choice(true, false) == kPipeFamily &&
                         pipe_choice(false, true) == kPipeFamily);
    check("stats_choice", stats_choice(true, true) == kStatsOurs &&
                          stats_choice(false, true) == kStatsFamily);

    const StartPlan spFail = start_plan(false, 0);
    const StartPlan spOk   = start_plan(true, 0);
    const StartPlan spUnw  = start_plan(true, -1);
    check("start_plan family failed", !spFail.registerService && !spFail.unwindFamily);
    check("start_plan pre_register ok", spOk.registerService && !spOk.unwindFamily);
    check("start_plan pre_register failed unwinds", !spUnw.registerService && spUnw.unwindFamily);
}

void test_gate_compare_and_text_window() {
    using namespace garnetaccel;

    constexpr uintptr_t kLo = 0x10000000u;
    constexpr uintptr_t kHi = 0x10100000u;
    constexpr uintptr_t kFamBase = 0x20000000u;

    uintptr_t ours[9] = {};
    uintptr_t fam[9] = {};
    for (uint32_t i = 0u; i < 8u; ++i) {
        fam[i] = kFamBase + i * 0x10u;
        ours[i] = fam[i];
    }
    ours[0] = kLo + 0x100u;
    ours[1] = kLo + 0x120u;
    ours[7] = kLo + 0x140u;
    ours[8] = 0u;
    fam[8] = 0u;
    const uint16_t ovr[3] = { 0u, 1u, 7u };

    GateResult r = gate_compare(ours, fam, 8u, ovr, 3u, kLo, kHi);
    check("gate_compare happy path", r.v == kGateOk && r.compared == 8u);
    check("gate_compare null ours", gate_compare(nullptr, fam, 8u, ovr, 3u, kLo, kHi).v == kGateNull);
    check("gate_compare null fam", gate_compare(ours, nullptr, 8u, ovr, 3u, kLo, kHi).v == kGateNull);
    check("gate_compare null ovr with novr>0", gate_compare(ours, fam, 8u, nullptr, 1u, kLo, kHi).v == kGateNull);
    check("gate_compare empty", gate_compare(ours, fam, 0u, ovr, 0u, kLo, kHi).v == kGateEmpty);

    {
        uintptr_t o2[9]; memcpy(o2, ours, sizeof(ours));
        o2[3] ^= 0x40u;
        r = gate_compare(o2, fam, 8u, ovr, 3u, kLo, kHi);
        check("gate_compare inherited slot differs", r.v == kGateSlotDiffers && r.slot == 3u);
    }
    {
        uintptr_t o2[9]; memcpy(o2, ours, sizeof(ours));
        o2[7] = kHi;
        r = gate_compare(o2, fam, 8u, ovr, 3u, kLo, kHi);
        check("gate_compare override outside text", r.v == kGateOverrideOutside && r.slot == 7u);
    }
    {
        uintptr_t f2[9]; memcpy(f2, fam, sizeof(fam));
        f2[1] = ours[1];
        r = gate_compare(ours, f2, 8u, ovr, 3u, kLo, kHi);
        check("gate_compare override equals family", r.v == kGateOverrideIsFamily && r.slot == 1u);
    }
    {
        uintptr_t f2[9]; memcpy(f2, fam, sizeof(fam));
        f2[4] = 0u;
        r = gate_compare(ours, f2, 8u, ovr, 3u, kLo, kHi);
        check("gate_compare family null slot", r.v == kGateFamilyNull && r.slot == 4u);
    }
    {
        uintptr_t o2[9]; memcpy(o2, ours, sizeof(ours));
        o2[8] = kLo + 0x200u;
        r = gate_compare(o2, fam, 8u, ovr, 3u, kLo, kHi);
        check("gate_compare missing terminator", r.v == kGateNoTerminator && r.slot == 8u);
    }
    {
        uintptr_t f2[9]; memcpy(f2, fam, sizeof(fam));
        f2[8] = kFamBase + 0x500u;
        r = gate_compare(ours, f2, 8u, ovr, 3u, kLo, kHi);
        check("gate_compare family longer", r.v == kGateFamilyLonger && r.slot == 8u);
    }

    // Deterministic randomized trials across varying sizes and override sets.
    uint64_t rng = 0x517CC1B727220A95ull;
    auto next_u32 = [&rng]() -> uint32_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return static_cast<uint32_t>(rng);
    };
    bool fuzzOk = true;
    for (int trial = 0; trial < 200 && fuzzOk; ++trial) {
        const uint32_t n = 16u + (next_u32() % 64u);
        std::vector<uintptr_t> f(n + 1u, 0u);
        std::vector<uintptr_t> o(n + 1u, 0u);
        std::vector<uint16_t> ov;
        for (uint32_t i = 0u; i < n; ++i) {
            f[i] = kFamBase + 0x100u + i * 8u;
            if ((next_u32() & 7u) == 0u) {
                ov.push_back(static_cast<uint16_t>(i));
                o[i] = kLo + 0x10u + i * 8u;
            } else {
                o[i] = f[i];
            }
        }
        const GateResult okRes = gate_compare(
            o.data(), f.data(), n, ov.empty() ? nullptr : ov.data(),
            static_cast<uint32_t>(ov.size()), kLo, kHi);
        if (okRes.v != kGateOk || okRes.compared != n) fuzzOk = false;

        // Mutate one random slot and ensure it fails.
        const uint32_t m = next_u32() % n;
        o[m] = kHi + 0x1000u;
        const GateResult badRes = gate_compare(
            o.data(), f.data(), n, ov.empty() ? nullptr : ov.data(),
            static_cast<uint32_t>(ov.size()), kLo, kHi);
        if (badRes.v == kGateOk) fuzzOk = false;
    }
    check("gate_compare 200 deterministic fuzz trials", fuzzOk);

    uintptr_t lo = 0u, hi = 0u;
    check("text_window exact kmod interval",
          text_window(0x10005000u, 0x10000000u, 0x10000u, &lo, &hi) &&
          lo == 0x10000000u && hi == 0x10010000u);
    check("text_window fallback +/- 4 MiB when anchor outside",
          !text_window(0x20000000u, 0x10000000u, 0x10000u, &lo, &hi) &&
          lo == 0x1FC00000u && hi == 0x20400000u);
    check("text_window fallback when ksize=0",
          !text_window(0x1000u, 0u, 0u, &lo, &hi) && lo == 0u && hi == 0x401000u);
    check("size_ok", size_ok(0x1d0u, 0x1d0u) && !size_ok(0x1d8u, 0x1d0u));
}

void test_em_and_task_window() {
    using namespace garnetaccel;

    const EmInitPlan p1 = em_init_plan(true, true);
    check("em_init_plan ok runs super then setStamp",
          p1.ok && p1.count == 2u && p1.steps[0] == kEmInitSuper && p1.steps[1] == kEmSetStamp);
    const EmInitPlan p2 = em_init_plan(false, true);
    check("em_init_plan super fail stops before setStamp",
          !p2.ok && p2.count == 1u && p2.steps[0] == kEmInitSuper);
    const EmInitPlan p3 = em_init_plan(true, false);
    check("em_init_plan missing stampVA stops before setStamp",
          !p3.ok && p3.count == 1u && p3.steps[0] == kEmInitSuper);

    check("task_window_ok valid", task_window_ok(0x100000ull, 0x1000ull));
    check("task_window_ok zero reserve", task_window_ok(0x100000ull, 0ull));
    check("task_window_ok too small", !task_window_ok(0xFF000ull, 0ull));
    check("task_window_ok unaligned size", !task_window_ok(0x100001ull, 0ull));
    check("task_window_ok unaligned reserve", !task_window_ok(0x200000ull, 0x1001ull));
    check("task_window_ok reserve >= size", !task_window_ok(0x100000ull, 0x100000ull));
}

void test_display_ops_and_framebuffer_policy() {
    using namespace garnetaccel;

    GarnetDispGeom g {};
    check("geom_for_index 1", garnetdisp_geom_for_index(1u, &g) && g.w == 2560u && g.h == 1440u);
    check("geom_for_index 2", garnetdisp_geom_for_index(2u, &g) && g.w == 1920u && g.h == 1080u);
    check("geom_for_index 3 unknown in fixed table", !garnetdisp_geom_for_index(3u, &g));
    check("index_for_inst mapping", garnetdisp_index_for_inst(2u) == 1u &&
                                    garnetdisp_index_for_inst(1u) == 2u &&
                                    garnetdisp_index_for_inst(3u) == 0u);
    for (uint32_t s = 0u; s < GARNET_FBP_COUNT; ++s) {
        check("fbp_name non-empty", garnetdisp_fbp_name(s) != nullptr && garnetdisp_fbp_name(s)[0] != '\0');
    }
    check("fbp_name unknown", strcmp(garnetdisp_fbp_name(999u), "unknown") == 0);

    // Ops check across ABI 1, 2, 3 and display indices 1..5.
    GarnetDispOps d1 {};
    d1.magic = GARNET_DISP_OPS_MAGIC;
    d1.abi = 1u;
    d1.size = GARNET_DISP_OPS_MIN;
    d1.snapshot = stub_disp_snap;
    d1.power = stub_disp_power;
    check("disp ops ABI 1 allows index 1", garnetdisp_ops_check_for(&d1, 1u) == GARNET_DOV_OK);
    check("disp ops ABI 1 rejects index 2", garnetdisp_ops_check_for(&d1, 2u) == GARNET_DOV_ABI);
    check("disp ops ABI 1 rejects index 3", garnetdisp_ops_check_for(&d1, 3u) == GARNET_DOV_ABI);

    GarnetDispOps d2 = d1;
    d2.abi = 2u;
    check("disp ops ABI 2 allows index 2", garnetdisp_ops_check_for(&d2, 2u) == GARNET_DOV_OK);
    check("disp ops ABI 2 rejects index 3", garnetdisp_ops_check_for(&d2, 3u) == GARNET_DOV_ABI);

    GarnetDispOps d3 = d1;
    d3.abi = GARNET_DISP_ABI_DYNAMIC;
    d3.flags = GARNET_DISP_F_DYNAMIC_GEOM;
    check("disp ops ABI 3 allows indices 1..4",
          garnetdisp_ops_check_for(&d3, 1u) == GARNET_DOV_OK &&
          garnetdisp_ops_check_for(&d3, 2u) == GARNET_DOV_OK &&
          garnetdisp_ops_check_for(&d3, 3u) == GARNET_DOV_OK &&
          garnetdisp_ops_check_for(&d3, 4u) == GARNET_DOV_OK);
    check("disp ops ABI 3 rejects index 5", garnetdisp_ops_check_for(&d3, 5u) == GARNET_DOV_ABI);

    // Fixed ABI 1/2 snapshots.
    GarnetDispSnap s1 = make_fixed_snap(1u);
    GarnetDispSnap s2 = make_fixed_snap(2u);
    check("fixed snap 1 valid", fb_snap_for_index(&s1, 1u) == GARNET_DSV_OK);
    check("fixed snap 2 valid", fb_snap_for_index(&s2, 2u) == GARNET_DSV_OK);
    check("fixed snap 1 mismatched provider index rejected", fb_snap_for_index(&s1, 2u) == GARNET_DSV_INDEX);

    // ABI 3 dynamic snapshots across multiple hardware-generic display profiles.
    struct Profile { uint32_t idx, otg, ddc, w, h, hz; uint64_t pix; uint32_t blks; };
    const Profile profiles[] = {
        { 1u, 0u, 0u, 1920u, 1080u,  60u,  148500000ull, 1u },
        { 2u, 1u, 2u, 2560u, 1440u, 144u,  583000000ull, 2u },
        { 3u, 2u, 3u, 3840u, 2160u, 120u, 1188000000ull, 2u },
        { 4u, 3u, 5u, 7680u, 4320u,  60u, 2376000000ull, 2u },
    };
    for (const auto &pr : profiles) {
        GarnetDispSnap sd = make_dynamic_snap(pr.idx, pr.otg, pr.ddc, pr.w, pr.h, pr.hz, pr.pix, pr.blks);
        check("ABI 3 dynamic snapshot accepted", fb_snap_for_index_ops(&d3, &sd, pr.idx) == GARNET_DSV_OK);
        check("ABI 3 dynamic snapshot mismatched index rejected",
              fb_snap_for_index_ops(&d3, &sd, (pr.idx % 4u) + 1u) == GARNET_DSV_INDEX);
    }

    // Dynamic snapshot boundary rejections.
    {
        GarnetDispSnap bad = make_dynamic_snap(3u, 4u, 0u, 1920u, 1080u, 60u, 148500000ull, 2u);
        check("dynamic snap rejects otg>=4", garnetdisp_snap_valid_dynamic(&bad) == GARNET_DSV_GEOMETRY);
        bad = make_dynamic_snap(3u, 0u, 0u, 600u, 480u, 60u, 25000000ull, 2u);
        check("dynamic snap rejects w<640", garnetdisp_snap_valid_dynamic(&bad) == GARNET_DSV_GEOMETRY);
        bad = make_dynamic_snap(3u, 0u, 0u, 1920u, 1080u, 60u, 148500000ull, 2u);
        bad.mcB = bad.mcA;
        check("dynamic snap rejects mcA==mcB", garnetdisp_snap_valid_dynamic(&bad) == GARNET_DSV_MC);
        bad = make_dynamic_snap(3u, 0u, 0u, 1920u, 1080u, 60u, 148500000ull, 1u);
        bad.edid[127] ^= 1u;
        check("dynamic snap rejects bad EDID checksum", garnetdisp_snap_valid_dynamic(&bad) == GARNET_DSV_EDID_SUM);
        bad = make_dynamic_snap(3u, 0u, 0u, 1920u, 1080u, 60u, 148500000ull, 1u);
        bad.edid[0] = 0x55u;
        check("dynamic snap rejects bad EDID header", garnetdisp_snap_valid_dynamic(&bad) == GARNET_DSV_EDID_HDR);
    }

    // fb_start_verdict strict precedence.
    check("fb_start aux off", fb_start_verdict(false, true, false, false, 1u, -1, 1u) == kFbStartAuxOff);
    check("fb_start metal ws blocks", fb_start_verdict(true, true, false, false, 1u, -1, 1u) == kFbStartMetalWs);
    check("fb_start not nub", fb_start_verdict(true, false, false, false, 1u, -1, 1u) == kFbStartNotNub);
    check("fb_start layout fail", fb_start_verdict(true, false, true, false, 1u, -1, 1u) == kFbStartLayout);
    check("fb_start ops fail", fb_start_verdict(true, false, true, true, GARNET_DOV_ABI, -1, 1u) == kFbStartOps);
    check("fb_start snap rc fail", fb_start_verdict(true, false, true, true, GARNET_DOV_OK, -1, GARNET_DSV_OK) == kFbStartSnapshot);
    check("fb_start snap verdict fail", fb_start_verdict(true, false, true, true, GARNET_DOV_OK, 0, GARNET_DSV_EDID_SUM) == kFbStartSnapshot);
    check("fb_start ok", fb_start_verdict(true, false, true, true, GARNET_DOV_OK, 0, GARNET_DSV_OK) == kFbStartOk);

    check("fb_provider_index 1..4", fb_provider_index(true, 1u) == 1u &&
                                    fb_provider_index(true, 4u) == 4u &&
                                    fb_provider_index(true, 0u) == 0u &&
                                    fb_provider_index(true, 5u) == 0u &&
                                    fb_provider_index(false, 1u) == 0u);

    // Mode, pixel info, aperture, attributes, power, DDC.
    check("fb_mode_count == 1", fb_mode_count() == 1u);
    check("fb_mode_ok", fb_mode_ok(1, 0) && !fb_mode_ok(2, 0) && !fb_mode_ok(1, 1));
    FbModeInfo mi {};
    check("fb_mode_info", fb_mode_info(&s1, 1, &mi) && mi.width == 2560u && mi.height == 1440u && mi.flags == 7u);
    FbPixelInfo pi {};
    check("fb_pixel_info", fb_pixel_info(&s1, 1, 0, 0, &pi) && pi.bytesPerRow == 10240u &&
                           pi.bitsPerPixel == 32u && pi.maskR == 0xFF0000u &&
                           strcmp(pi.pixelFormat, "--------RRRRRRRRGGGGGGGGBBBBBBBB") == 0);
    check("fb_pixel_info bad aperture", !fb_pixel_info(&s1, 1, 0, 1, &pi));
    FbAperture ap {};
    check("fb_aperture ok", fb_aperture(&s1, 0, &ap) && ap.phys == s1.aperPhys && ap.len == s1.aperLen);
    check("fb_aperture bad index", !fb_aperture(&s1, 1, &ap));

    uint64_t aval = 99u;
    check("fb_connection_attr enab", fb_connection_attr(0, kFbAttrEnable, 256u, &aval) == kFbAttrHandled && aval == 1u);
    check("fb_connection_attr cena", fb_connection_attr(0, kFbAttrCheckEnable, 256u, &aval) == kFbAttrHandled && aval == 1u);
    check("fb_connection_attr flgs", fb_connection_attr(0, kFbAttrFlags, 256u, &aval) == kFbAttrHandled && aval == 0u);
    check("fb_connection_attr hddc present", fb_connection_attr(0, kFbAttrHLDDC, 256u, nullptr) == kFbAttrHandled);
    check("fb_connection_attr hddc absent", fb_connection_attr(0, kFbAttrHLDDC, 0u, nullptr) == kFbAttrUnsupported);
    check("fb_connection_attr unknown -> super", fb_connection_attr(0, 0x12345678u, 256u, &aval) == kFbAttrSuper);
    check("fb_attr crsr=0", fb_attr(kFbAttrHWCursor, &aval) == kFbAttrHandled && aval == 0u);
    check("fb_attr unknown -> super", fb_attr(0x11223344u, &aval) == kFbAttrSuper);
    check("fb_power_attr", fb_power_attr(kFbAttrPower) && !fb_power_attr(kFbAttrHWCursor));
    check("fb_effective_power", fb_effective_power(2u, 1u) == 2u &&
                                fb_effective_power(2u, 0u) == 0u &&
                                fb_effective_power(1u, 1u) == 0u);
    {
        const auto s21 = plan_fb_power_events(2u, 1u);
        const auto s10 = plan_fb_power_events(1u, 0u);
        const auto s20 = plan_fb_power_events(2u, 0u);
        const auto s01 = plan_fb_power_events(0u, 1u);
        const auto s02 = plan_fb_power_events(0u, 2u);
        const auto s12 = plan_fb_power_events(1u, 2u);
        const auto s22 = plan_fb_power_events(2u, 2u);
        check("plan_fb_power_events 2->1 dpms off",
              s21.preWillPowerOff && !s21.preWillSleep && !s21.postDidPowerOff && !s21.postDidWake);
        check("plan_fb_power_events 1->0 & 2->0 sleep",
              s10.preWillPowerOff && s10.preWillSleep && s10.postDidPowerOff && !s10.postDidWake &&
              s20.preWillPowerOff && s20.preWillSleep && s20.postDidPowerOff && !s20.postDidWake);
        check("plan_fb_power_events 0->1 & 0->2 wake",
              s01.preWillPowerOn && s01.postDidWake && s01.postDidPowerOn && !s01.preWillSleep &&
              s02.preWillPowerOn && s02.postDidWake && s02.postDidPowerOn && !s02.preWillSleep);
        check("plan_fb_power_events 1->2 dpms on (no second DidWake)",
              !s12.preWillPowerOn && !s12.postDidWake && s12.postDidPowerOn);
        check("plan_fb_power_events 2->2 noop",
              !s22.preWillPowerOff && !s22.preWillSleep && !s22.preWillPowerOn &&
              !s22.postDidPowerOff && !s22.postDidWake && !s22.postDidPowerOn);
    }
    check("fb_has_ddc", fb_has_ddc(0, 128u) && !fb_has_ddc(1, 256u) && !fb_has_ddc(0, 0u));

    uint8_t blk[128] {};
    uint64_t blen = sizeof(blk);
    check("fb_ddc_block 1", fb_ddc_block(&s1, 0, 1u, 0u, blk, &blen) && blen == 128u && memcmp(blk, s1.edid, 128u) == 0);
    blen = sizeof(blk);
    check("fb_ddc_block 2", fb_ddc_block(&s1, 0, 2u, 0u, blk, &blen) && blen == 128u && memcmp(blk, s1.edid + 128, 128u) == 0);
    blen = sizeof(blk);
    check("fb_ddc_block 3 out of range", !fb_ddc_block(&s1, 0, 3u, 0u, blk, &blen));
    blen = 64u;
    check("fb_ddc_block short buf rejected", !fb_ddc_block(&s1, 0, 1u, 0u, blk, &blen));

    // Persistent-slot state start verdict, offline/online aperture, mode count, and connection attrs.
    {
        GarnetDispState stOff {};
        stOff.abi = GARNET_DISP_STATE_ABI;
        stOff.online = 0u;
        stOff.offlineAperPhys = 0x60000000ull;
        stOff.offlineAperLen = 65536ull;
        check("fb_start_state offline valid",
              fb_start_state_verdict(true, false, true, true, GARNET_DOV_OK, &d3, 1u, true, &stOff, -1, GARNET_DSV_NULL) == kFbStartOk);

        GarnetDispState stOffBad = stOff;
        stOffBad.offlineAperPhys = 0ull;
        check("fb_start_state offline missing aperture rejected",
              fb_start_state_verdict(true, false, true, true, GARNET_DOV_OK, &d3, 1u, true, &stOffBad, -1, GARNET_DSV_NULL) == kFbStartSnapshot);

        GarnetDispState stOn = stOff;
        stOn.online = 1u;
        stOn.snap = s1;
        check("fb_start_state online valid",
              fb_start_state_verdict(true, false, true, true, GARNET_DOV_OK, &d3, 1u, true, &stOn, -1, GARNET_DSV_NULL) == kFbStartOk);
        check("fb_start_state online index mismatch rejected",
              fb_start_state_verdict(true, false, true, true, GARNET_DOV_OK, &d3, 2u, true, &stOn, -1, GARNET_DSV_NULL) == kFbStartSnapshot);
        check("fb_start_state legacy fallback ok",
              fb_start_state_verdict(true, false, true, true, GARNET_DOV_OK, &d3, 1u, false, nullptr, 0, GARNET_DSV_OK) == kFbStartOk);

        FbAperture sap {};
        check("fb_state_aperture offline returns offline backing",
              fb_state_aperture(&stOff, 0, &sap) && sap.phys == stOff.offlineAperPhys && sap.len == stOff.offlineAperLen);
        check("fb_state_aperture online returns live snap aperture",
              fb_state_aperture(&stOn, 0, &sap) && sap.phys == s1.aperPhys && sap.len == s1.aperLen);
        check("fb_state_mode_count offline=0 online=1",
              fb_state_mode_count(false) == 0u && fb_state_mode_count(true) == 1u);

        uint64_t sval = 99u;
        check("fb_connection_attr_state offline enab=0",
              fb_connection_attr_state(0, kFbAttrEnable, false, 256u, &sval) == kFbAttrHandled && sval == 0u);
        check("fb_connection_attr_state offline cena=0",
              fb_connection_attr_state(0, kFbAttrCheckEnable, false, 256u, &sval) == kFbAttrHandled && sval == 0u);
        check("fb_connection_attr_state chng handled",
              fb_connection_attr_state(0, kFbAttrChanged, false, 0u, &sval) == kFbAttrHandled && sval == 0u);
        check("fb_connection_attr_state offline hddc unsupported",
              fb_connection_attr_state(0, kFbAttrHLDDC, false, 256u, nullptr) == kFbAttrUnsupported);
        check("fb_connection_attr_state online enab=1",
              fb_connection_attr_state(0, kFbAttrEnable, true, 256u, &sval) == kFbAttrHandled && sval == 1u);
        check("fb_connection_attr_state online hddc handled",
              fb_connection_attr_state(0, kFbAttrHLDDC, true, 256u, nullptr) == kFbAttrHandled);
        check("fb_has_ddc_state offline=false online=true",
              !fb_has_ddc_state(0, false, 256u) && fb_has_ddc_state(0, true, 256u) && !fb_has_ddc_state(0, true, 0u));
    }
}

void test_metadata_and_header_parity() {
    const std::string bringRoot = BRING_ROOT;
    const std::string accelRoot = ACCEL_ROOT;

    std::string mCore, mAccel, dCore, dAccel;
    check("read GarnetMetalOps.h both copies",
          read_file_bytes(bringRoot + "/src/garnet/src/GarnetMetalOps.h", mCore) &&
          read_file_bytes(accelRoot + "/src/GarnetMetalOps.h", mAccel));
    check("GarnetMetalOps.h byte-identical", mCore == mAccel);

    check("read GarnetDisplayOps.h both copies",
          read_file_bytes(bringRoot + "/src/garnet/src/GarnetDisplayOps.h", dCore) &&
          read_file_bytes(accelRoot + "/src/GarnetDisplayOps.h", dAccel));
    check("GarnetDisplayOps.h byte-identical", dCore == dAccel);

    std::string plist, kmod, installMd;
    check("read Info.plist", read_file_bytes(accelRoot + "/Info.plist", plist));
    check("Info.plist bundle id", plist.find("<string>org.garnet.accel</string>") != std::string::npos);
    check("Info.plist matches the driver version",
          garnet_test_ver::plist_matches_version(bringRoot, plist));
    check("Info.plist has no OSBundleRequired (AuxKC only)", plist.find("OSBundleRequired") == std::string::npos);
    check("Info.plist has Garnet,AccelLink", plist.find("<key>Garnet,AccelLink</key>") != std::string::npos);
    check("Info.plist has MetalPluginName GarnetMetal", plist.find("<string>GarnetMetal</string>") != std::string::npos);
    check("Info.plist has GarnetFramebuffer + GarnetFramebuffer2",
          plist.find("<key>GarnetFramebuffer</key>") != std::string::npos &&
          plist.find("<key>GarnetFramebuffer2</key>") != std::string::npos);
    check("Info.plist sets IOMatchCategory IOFramebuffer for framebuffers",
          plist.find("<string>IOFramebuffer</string>") != std::string::npos);
    check("Info.plist OSBundleLibraries versions and unsupported KPI",
          plist.find("<key>com.apple.iokit.IOAcceleratorFamily2</key>") != std::string::npos &&
          plist.find("<string>2.0.0</string>") != std::string::npos &&
          plist.find("<key>com.apple.iokit.IOGraphicsFamily</key>") != std::string::npos &&
          plist.find("<string>1.0</string>") != std::string::npos &&
          plist.find("<key>com.apple.kpi.unsupported</key>") != std::string::npos &&
          plist.find("<string>20.0.0</string>") != std::string::npos);

    check("read kmod_info.c", read_file_bytes(accelRoot + "/src/kmod_info.c", kmod));
    check("GarnetAccel uses the shared kext version",
          kmod.find("KMOD_EXPLICIT_DECL(org.garnet.accel, GARNET_KEXT_VERSION_STR,") != std::string::npos);

    check("read INSTALL.md", read_file_bytes(accelRoot + "/INSTALL.md", installMd));
    check("INSTALL.md preserves kmutil safety anchor",
          installMd.find("NEVER `kmutil install --update-all`") != std::string::npos);
}

struct RecordedChannelCall {
    uint64_t id;
    uint64_t val;
    const char *name;
};

void test_ioreport_statistics() {
    using namespace garnetaccel;

    StatsReportState st {};
    stats_report_state_init(&st);
    check("ioreport init clears ready and enabledMask",
          st.channelsReady == 0u && st.enabledMask == 0u && st.lastUptimeNs == 0ull);

    static std::vector<RecordedChannelCall> gAddCalls;
    static std::vector<RecordedChannelCall> gSetCalls;
    gAddCalls.clear();
    gSetCalls.clear();

    stats_register_all_channels(&st, reinterpret_cast<void *>(0x1234u),
        [](void *, const char *name, uint64_t chId) {
            gAddCalls.push_back({ chId, 0ull, name });
        });
    check("ioreport registers all 10 AMD busy/total channels and marks ready",
          st.channelsReady == 1u && gAddCalls.size() == 10u &&
          gAddCalls[0].id == kIoRepChGpuBusy && strcmp(gAddCalls[0].name, "Overall GPU Busy") == 0 &&
          gAddCalls[1].id == kIoRepChGpuTotal && strcmp(gAddCalls[1].name, "Overall GPU total time") == 0 &&
          gAddCalls[6].id == kIoRepChVideoBusy && gAddCalls[9].id == kIoRepChDmaTotal);

    // configureReport enable/disable including modifier bits (kIOReportNotifyHubOnChange = 0x10).
    const uint64_t chList[] = { kIoRepChGpuBusy, kIoRepChGpuTotal, kIoRepChVideoBusy, 0x9999ull };
    stats_configure_channel_list(&st, kIoRepOpEnable | 0x10u, chList, 4u);
    check("ioreport configure enable sets bits for matching channels only",
          (st.enabledMask & (1u << 0u)) != 0u &&
          (st.enabledMask & (1u << 1u)) != 0u &&
          (st.enabledMask & (1u << 6u)) != 0u &&
          (st.enabledMask & (1u << 2u)) == 0u);

    // GetDimensions (0x2) must not mutate enabledMask.
    const uint32_t savedMask = st.enabledMask;
    stats_configure_channel_list(&st, 0x2u, chList, 4u);
    check("ioreport configure get-dimensions leaves enabledMask intact", st.enabledMask == savedMask);

    // Sample 1 at 1000s sets baseline without giant jump from 0.
    GarnetTelemetryV2 v2 {};
    v2.valid_mask = GARNET_TELEM2_DEVICE_UTIL | GARNET_TELEM2_GPU_ACTIVITY |
                    GARNET_TELEM2_VRAM_USED | GARNET_TELEM2_SYS_USED;
    v2.device_util_pct = 50u;
    v2.gpu_activity_pct = 150u; // intentionally >100 to verify clamping
    v2.vram_used_bytes = 256ull * 1024ull * 1024ull;
    v2.sys_used_bytes = 64ull * 1024ull * 1024ull;

    GarnetTelemetryV3 v3 {};
    v3.valid_mask = GARNET_TELEM3_VCN_ACTIVITY;
    v3.vcn_activity_pct = 25u;

    StatsChannelSample s1 {};
    stats_sample_step(&st, 1000000000000ull, &v2, &v3, &s1);
    check("ioreport first sample establishes baseline with zero busy jump",
          s1.totalTimeNs == 1000000000000ull &&
          s1.busyNs[kStatsEngOverall] == 0ull &&
          s1.hasVramUsed && s1.vramUsedBytes == 256ull * 1024ull * 1024ull &&
          s1.hasSysUsed && s1.sysUsedBytes == 64ull * 1024ull * 1024ull);

    // Sample 2 at +1s accumulates 50% overall (0.5s), 100% clamped 3D/Compute (1.0s), 25% VCN (0.25s).
    StatsChannelSample s2 {};
    stats_sample_step(&st, 1001000000000ull, &v2, &v3, &s2);
    check("ioreport second sample accumulates bounded monotonic engine busy ns",
          s2.busyNs[kStatsEngOverall] == 500000000ull &&
          s2.busyNs[kStatsEng3d] == 1000000000ull &&
          s2.busyNs[kStatsEngCompute] == 1000000000ull &&
          s2.busyNs[kStatsEngVideo] == 250000000ull &&
          s2.busyNs[kStatsEngDma] == 0ull);

    // Non-monotonic / backwards timestamp must not decrease accumulators or regress lastUptimeNs.
    StatsChannelSample sBack {};
    stats_sample_step(&st, 1000500000000ull, &v2, &v3, &sBack);
    check("ioreport backwards timestamp preserves monotonic accumulators",
          sBack.busyNs[kStatsEngOverall] == 500000000ull &&
          st.lastUptimeNs == 1001000000000ull);

    // Large dt mul_div100 avoids overflow even on huge uptime deltas.
    check("stats_mul_div100_u64 avoids u64 overflow",
          stats_mul_div100_u64(1000000000000000000ull, 50u) == 500000000000000000ull &&
          stats_mul_div100_u64(1000000000000000000ull, 200u) == 1000000000000000000ull);

    stats_emit_sample(&s2, reinterpret_cast<void *>(0x1234u),
        [](void *, uint64_t chId, uint64_t val) {
            gSetCalls.push_back({ chId, val, nullptr });
        });
    check("ioreport emit writes memory channels plus enabled custom channels only",
          gSetCalls.size() == 5u &&
          gSetCalls[0].id == kIoRepChVramUsed && gSetCalls[0].val == 256ull * 1024ull * 1024ull &&
          gSetCalls[1].id == kIoRepChSysUsed && gSetCalls[1].val == 64ull * 1024ull * 1024ull &&
          gSetCalls[2].id == kIoRepChGpuBusy && gSetCalls[2].val == 500000000ull &&
          gSetCalls[3].id == kIoRepChGpuTotal && gSetCalls[3].val == 1001000000000ull &&
          gSetCalls[4].id == kIoRepChVideoBusy && gSetCalls[4].val == 250000000ull);

    // Disable Overall GPU Busy and verify it is no longer emitted.
    const uint64_t disList[] = { kIoRepChGpuBusy };
    stats_configure_channel_list(&st, kIoRepOpDisable, disList, 1u);
    check("ioreport configure disable clears target bit only",
          (st.enabledMask & (1u << 0u)) == 0u &&
          (st.enabledMask & (1u << 1u)) != 0u);

    // Secondary multi-mode / HDR10 and multi-head DDC platform function ABI invariants.
    check("GARNET_DISP_FN_MODES ABI struct sizes and op constants",
          strcmp(GARNET_DISP_FN_MODES, "garnet.disp.modes-v1") == 0 &&
          sizeof(GarnetDispModeInfo) == 24u &&
          sizeof(GarnetDispCapsProps) == 632u &&
          GARNET_DISP_MODE_OP_PROPS == 12u);
    check("GARNET_DISP_FN_DDC ABI struct size and op constants",
          strcmp(GARNET_DISP_FN_DDC, "garnet.disp.ddc-v1") == 0 &&
          GARNET_DISP_DDC_ABI == 1u &&
          GARNET_DISP_DDC_OP_ATTACH_FB == 1u &&
          GARNET_DISP_DDC_OP_DETACH_FB == 2u &&
          GARNET_DISP_DDC_OP_I2C_REQ == 3u &&
          sizeof(GarnetDispDdcReq) == 24u);
}

void test_secondary_vrr_rotation_and_hdrm_parity() {
    using namespace garnetaccel;
    // 1. Secondary 'hdrm' / Garnet,HdrMetaV1 payload classification parity with primary FB.
    check("hdrm 64-byte OSData classifies as Apply",
          classify_hdr_meta_payload(true, 64u, false) == HdrMetaPayloadAction::Apply);
    check("hdrm 0-byte OSData classifies as Clear",
          classify_hdr_meta_payload(true, 0u, false) == HdrMetaPayloadAction::Clear);
    check("hdrm OSBoolean false classifies as Clear",
          classify_hdr_meta_payload(false, 0u, true) == HdrMetaPayloadAction::Clear);
    check("hdrm 63-byte OSData classifies as Invalid",
          classify_hdr_meta_payload(true, 63u, false) == HdrMetaPayloadAction::Invalid);
    check("hdrm 65-byte OSData classifies as Invalid",
          classify_hdr_meta_payload(true, 65u, false) == HdrMetaPayloadAction::Invalid);
    check("hdrm non-data non-false classifies as Invalid",
          classify_hdr_meta_payload(false, 0u, false) == HdrMetaPayloadAction::Invalid);

    // 2. 4-way rotation flag validation on secondary FB.
    check("secondary fb_rotate_flags_valid accepts 0/90/180/270",
          fb_rotate_flags_valid(0x00u) && fb_rotate_flags_valid(0x30u) &&
          fb_rotate_flags_valid(0x60u) && fb_rotate_flags_valid(0x50u));
    check("secondary fb_rotate_flags_valid rejects malformed masks",
          !fb_rotate_flags_valid(0x10u) && !fb_rotate_flags_valid(0x20u) &&
          !fb_rotate_flags_valid(0x40u) && !fb_rotate_flags_valid(0x70u) &&
          !fb_rotate_flags_valid(0x80u));

    // 2b. Secondary IOFBProbeOptions derivation from IODisplayScalerInformation.scalerFeatures @ +0x10.
    uint8_t scalerWithRotate[48] {};
    scalerWithRotate[16] = static_cast<uint8_t>(0x02u | 0x04u | kFbScalerFeatureRotate);
    uint8_t scalerNoRotate[48] {};
    scalerNoRotate[16] = 0x06u;
    uint8_t scalerWrongOffset[48] {};
    scalerWrongOffset[17] = static_cast<uint8_t>(kFbScalerFeatureRotate);
    check("secondary fb_probe_options_for_scaler returns kIOFBSetTransform (0x400) when rotate bit set at +0x10",
          kFbProbeOptionSetTransform == 0x00000400u &&
          kFbScalerFeatureRotate == 0x00000020u &&
          fb_probe_options_for_scaler(1u, scalerWithRotate) == kFbProbeOptionSetTransform);
    check("secondary fb_probe_options_for_scaler returns 0 when rotate bit is absent",
          fb_probe_options_for_scaler(1u, scalerNoRotate) == 0u &&
          fb_probe_options_for_scaler(1u, scalerWrongOffset) == 0u);
    check("secondary fb_probe_options_for_scaler fails closed to 0 when hasScaler=0 or scalerInfo is null",
          fb_probe_options_for_scaler(0u, scalerWithRotate) == 0u &&
          fb_probe_options_for_scaler(1u, nullptr) == 0u &&
          fb_probe_options_for_scaler(0u, nullptr) == 0u);

    // 3. Attribute forwarding filter to GarnetDisplayNub.
    check("fb_attr_forwards_to_nub matches 'vrr?', 'trfm', 'hdrm' only",
          fb_attr_forwards_to_nub(kFbAttrVrr) &&
          fb_attr_forwards_to_nub(kFbAttrTransform) &&
          fb_attr_forwards_to_nub(kFbAttrHdrMeta) &&
          !fb_attr_forwards_to_nub(kFbAttrHWCursor) &&
          !fb_attr_forwards_to_nub(kFbAttrPower));

    // 4. Secondary DCN hardware cursor attribute, dimension guard, and platform-fn ABI.
    uint64_t crsrOut = 99u;
    check("fb_attr_with_cursor advertises 'crsr'=1 when hardware cursor is ready",
          fb_attr_with_cursor(kFbAttrHWCursor, true, &crsrOut) == kFbAttrHandled && crsrOut == 1u);
    check("fb_attr_with_cursor fails closed ('crsr'=0) when unavailable or rotated",
          fb_attr_with_cursor(kFbAttrHWCursor, false, &crsrOut) == kFbAttrHandled && crsrOut == 0u);
    check("fb_attr_with_cursor rejects null output pointer",
          fb_attr_with_cursor(kFbAttrHWCursor, true, nullptr) == kFbAttrUnsupported);
    check("fb_cursor_image_valid accepts 1..128 and rejects 0 or >128",
          fb_cursor_image_valid(1u, 1u) &&
          fb_cursor_image_valid(64u, 128u) &&
          fb_cursor_image_valid(128u, 128u) &&
          !fb_cursor_image_valid(0u, 64u) &&
          !fb_cursor_image_valid(64u, 0u) &&
          !fb_cursor_image_valid(129u, 64u) &&
          !fb_cursor_image_valid(64u, 129u));
    check("GARNET_DISP_FN_CURSOR ABI struct size and op constants",
          strcmp(GARNET_DISP_FN_CURSOR, "garnet.disp.cursor-v1") == 0 &&
          GARNET_DISP_CURSOR_ABI == 1u &&
          GARNET_DISP_CURSOR_OP_QUERY == 1u &&
          GARNET_DISP_CURSOR_OP_IMAGE == 2u &&
          GARNET_DISP_CURSOR_OP_STATE == 3u &&
          GARNET_DISP_CURSOR_OP_CLEAR == 4u &&
          GARNET_DISP_CURSOR_CAP_READY == 1u &&
          sizeof(GarnetDispCursorReq) == 56u);
}

void test_abi8_lifecycle_alloc_purge_triage_vrr() {
    using namespace garnetaccel;

    // 1. ABI 8 capability gating and null-pointer guards.
    GarnetMetalOps v8 = make_valid_ops(8u, GARNET_METAL_OPS_V8);
    v8.caps = GARNET_CAP_ACCEL_LIFECYCLE;
    v8.set_gpu_restart_callback = [](void *, GarnetGpuRestartCallback, void *) {};
    v8.describe_allocations = [](void *, GarnetAllocEntry *, uint32_t, uint32_t *, GarnetAllocSummary *) -> int32_t { return 0; };
    v8.set_resource_purgeable = [](void *, void *, uint32_t, uint32_t *) -> int32_t { return 0; };
    v8.get_display_triage = [](void *, void *, char *, uint32_t, uint32_t *) -> int32_t { return 0; };
    v8.get_vrr_stamp_info = [](void *, void *, GarnetVrrStampSnapshot *) -> int32_t { return 0; };
    v8.notify_lifecycle = [](void *, uint32_t, uint64_t, uint64_t) {};
    v8.submit_swap_copy = [](void *, void *, void *, void *, void *) -> int32_t { return 0; };

    check("ABI 8 all 7 helpers enabled with V8 + cap + fns",
          restart_cb_enabled(&v8) && describe_allocs_enabled(&v8) && purgeable_enabled(&v8) &&
          display_triage_enabled(&v8) && vrr_stamp_enabled(&v8) && lifecycle_enabled(&v8) &&
          swap_copy_enabled(&v8));

    GarnetMetalOps v8NoCap = v8;
    v8NoCap.caps = 0u;
    check("ABI 8 helpers disabled without GARNET_CAP_ACCEL_LIFECYCLE",
          !restart_cb_enabled(&v8NoCap) && !describe_allocs_enabled(&v8NoCap) &&
          !purgeable_enabled(&v8NoCap) && !display_triage_enabled(&v8NoCap) &&
          !vrr_stamp_enabled(&v8NoCap) && !lifecycle_enabled(&v8NoCap) &&
          !swap_copy_enabled(&v8NoCap));

    GarnetMetalOps v8Short = v8;
    v8Short.size = GARNET_METAL_OPS_V7;
    check("ABI 8 helpers fail closed when size == V7", !restart_cb_enabled(&v8Short));

    // 2. Apple <-> Garnet purgeable enum translation.
    uint32_t gSt = 99u;
    check("apple KeepCurrent(1) -> garnet KeepCurrent(3)",
          apple_to_garnet_purge_state(kApplePurgeKeepCurrent, gSt) && gSt == GARNET_PURGE_KEEP_CURRENT);
    check("apple NonVolatile(2) -> garnet NonVolatile(0)",
          apple_to_garnet_purge_state(kApplePurgeNonVolatile, gSt) && gSt == GARNET_PURGE_NONVOLATILE);
    check("apple Volatile(3) -> garnet Volatile(1)",
          apple_to_garnet_purge_state(kApplePurgeVolatile, gSt) && gSt == GARNET_PURGE_VOLATILE);
    check("apple Empty(4) -> garnet Empty(2)",
          apple_to_garnet_purge_state(kApplePurgeEmpty, gSt) && gSt == GARNET_PURGE_EMPTY);
    check("apple invalid purgeable states fail closed",
          !apple_to_garnet_purge_state(0u, gSt) && !apple_to_garnet_purge_state(5u, gSt));
    check("garnet -> apple reverse mapping",
          garnet_to_apple_purge_state(GARNET_PURGE_NONVOLATILE) == kApplePurgeNonVolatile &&
          garnet_to_apple_purge_state(GARNET_PURGE_VOLATILE) == kApplePurgeVolatile &&
          garnet_to_apple_purge_state(GARNET_PURGE_EMPTY) == kApplePurgeEmpty &&
          garnet_to_apple_purge_state(GARNET_PURGE_KEEP_CURRENT) == kApplePurgeKeepCurrent);

    // 3. Driver allocation accounting emitter.
    struct EmitRec { uint64_t bytes; int32_t pid; std::string desc; };
    std::vector<EmitRec> emitted;
    GarnetAllocEntry ents[3] = {
        { 100, 2u, 4096ull, 8192ull, 0ull },
        { 0,   1u, 1024ull, 0ull,    0ull }, // pid <= 0 skipped
        { 200, 1u, 0ull,    2048ull, 0ull }, // VRAM=0 skipped, GTT emitted
    };
    GarnetAllocSummary sum {};
    sum.driver_vram_bytes = 65536ull;
    sum.driver_gtt_bytes  = 16384ull;
    const uint32_t nEmit = emit_driver_allocations(
        ents, 3u, &sum, &emitted,
        [](void *ctx, uint64_t bytes, int32_t pid, const char *desc) {
            static_cast<std::vector<EmitRec> *>(ctx)->push_back({ bytes, pid, desc ? desc : "" });
        });
    check("emit_driver_allocations emits per-PID VRAM/GTT + driver VRAM/GTT",
          nEmit == 5u && emitted.size() == 5u &&
          emitted[0].pid == 100 && emitted[0].bytes == 4096ull && emitted[0].desc == "Garnet VRAM" &&
          emitted[1].pid == 100 && emitted[1].bytes == 8192ull && emitted[1].desc == "Garnet GTT" &&
          emitted[2].pid == 200 && emitted[2].bytes == 2048ull && emitted[2].desc == "Garnet GTT" &&
          emitted[3].pid == 0   && emitted[3].bytes == 65536ull && emitted[3].desc == "Garnet Driver VRAM" &&
          emitted[4].pid == 0   && emitted[4].bytes == 16384ull && emitted[4].desc == "Garnet Driver GTT");

    // 4. DisplayPipe triage bounded append.
    char tbuf[32] {};
    char *p = tbuf;
    uint64_t rem = sizeof(tbuf);
    check("triage_append_line fits cleanly",
          triage_append_line(&p, &rem, "otg=0 ok") &&
          strcmp(tbuf, "\ngarnet: otg=0 ok\n") == 0 &&
          rem == sizeof(tbuf) - strlen(tbuf));
    char small[12] {};
    char *ps = small;
    uint64_t remS = sizeof(small);
    check("triage_append_line truncates safely without overrun",
          !triage_append_line(&ps, &remS, "very-long-triage-string") &&
          remS == 1ull && small[sizeof(small) - 1u] == '\0');

    // 5. VRR stamp wire packing & deduplication.
    GarnetVrrStampSnapshot vs {};
    vs.version = GARNET_VRR_STAMP_VERSION;
    vs.flags = GARNET_VRR_FLAG_SUPPORTED | GARNET_VRR_FLAG_OS_ENABLED | GARNET_VRR_FLAG_ACTIVE;
    vs.min_hz = 48u;
    vs.max_hz = 160u;
    vs.vbl_period_us = 6250u;
    vs.vbl_count = 42ull;
    vs.last_vbl_ns = 123456789ull;
    VrrStampWire wire {};
    check("pack_vrr_stamp_wire packs active VRR stamp",
          pack_vrr_stamp_wire(&vs, 0ull, &wire) &&
          wire.lastVblNs == 123456789ull &&
          wire.vblPeriodNs == 6250000ull &&
          wire.minPeriodNs == 1000000000ull / 160ull &&
          wire.maxPeriodNs == 1000000000ull / 48ull &&
          wire.vblCount == 42ull);
    check("pack_vrr_stamp_wire deduplicates identical last_vbl_ns",
          !pack_vrr_stamp_wire(&vs, 123456789ull, &wire));
    vs.flags &= ~GARNET_VRR_FLAG_ACTIVE;
    check("pack_vrr_stamp_wire skips inactive VRR",
          !pack_vrr_stamp_wire(&vs, 0ull, &wire));

    // 6. Software lifecycle epoch helpers.
    AccelLifecycleState als {};
    check("accel_on_will_sleep sets suspended and advances sleepEpoch",
          accel_on_will_sleep(&als) == 1ull && als.suspended == 1u && als.sleepEpoch == 1ull);
    check("accel_on_did_wake clears suspended and advances wakeEpoch",
          accel_on_did_wake(&als) == 1ull && als.suspended == 0u && als.wakeEpoch == 1ull);
    DisplayMachineLifecycleState dmls {};
    check("dm_on_mode_will_change/did_change advance epoch",
          dm_on_mode_will_change(&dmls) == 1ull && dmls.inModeChange == 1u &&
          dm_on_mode_did_change(&dmls) == 2ull && dmls.inModeChange == 0u);
    check("restart_ring_name labels all ring kinds",
          strcmp(restart_ring_name(GARNET_RESTART_RING_GFX), "GFX") == 0 &&
          strcmp(restart_ring_name(GARNET_RESTART_RING_KCQ), "KCQ") == 0 &&
          strcmp(restart_ring_name(GARNET_RESTART_RING_LATCH), "LATCH") == 0);
}

} // namespace

int main() {
    test_boot_arg_gates();
    test_metal_ops_and_asan_short_buffers();
    test_gate_compare_and_text_window();
    test_em_and_task_window();
    test_display_ops_and_framebuffer_policy();
    test_metadata_and_header_parity();
    test_ioreport_statistics();
    test_secondary_vrr_rotation_and_hdrm_parity();
    test_abi8_lifecycle_alloc_purge_triage_vrr();

    printf("host_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
