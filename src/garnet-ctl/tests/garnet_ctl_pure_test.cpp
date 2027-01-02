// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host tests for GarnetControlABI wire encode/decode, allowlist parsing/safety,
// peer authorization, and token-bucket rate limiting.

#include <stdio.h>
#include <string.h>

#include "../include/GarnetControlABI.h"
#include "../src/garnet_ctl_pure.h"

namespace {

int gChecks = 0;
int gFails  = 0;

void check(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFails;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

using namespace garnet_ctl;

void test_od_v2_wire_roundtrip_and_rejection() {
    garnet_ctl_od_v2_request_t req {};
    req.struct_size = sizeof(req);
    req.op          = RDNA4_OD_OP_SET_V2;
    req.v2_flags    = RDNA4_OD_V2_FLAG_HAS_VF_OFFSET | RDNA4_OD_V2_FLAG_HAS_GFXCLK_OFFSET |
                      RDNA4_OD_V2_FLAG_HAS_SOFT_GFXCLK | RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST;
    for (uint32_t i = 0u; i < GARNET_CTL_VF_ZONES; ++i) req.vf_offset_mv[i] = -45;
    req.gfxclk_foffset_mhz = 100;
    req.soft_min_mhz = 700u;
    req.soft_max_mhz = 2700u;
    req.busy_boost = 1u;

    RDNA4OdRequestV2 wire {};
    check(encode_od_v2_wire(&req, &wire) == GARNET_CTL_OK, "valid OD V2 request encodes");
    check(wire.base.version == RDNA4_OD_V2_ABI_VERSION, "wire sets V2 ABI version");
    check(wire.vf_offset_mv[0] == -45 && wire.vf_offset_mv[5] == -45, "VF offsets preserved");
    check(wire.gfxclk_foffset_mhz == 100 && wire.soft_min_mhz == 700u && wire.soft_max_mhz == 2700u,
          "clock offset and soft range preserved");

    // Undersized struct_size rejected with ABI_MISMATCH.
    garnet_ctl_od_v2_request_t smallReq = req;
    smallReq.struct_size = 8u;
    check(encode_od_v2_wire(&smallReq, &wire) == GARNET_CTL_ERR_ABI_MISMATCH,
          "undersized struct_size rejected");

    // Positive voltage offset and undervolt below -120 mV rejected before hitting kernel.
    garnet_ctl_od_v2_request_t ovReq = req;
    ovReq.vf_offset_mv[2] = 5;
    check(encode_od_v2_wire(&ovReq, &wire) == GARNET_CTL_ERR_INVALID_ARG,
          "positive voltage offset rejected by control layer");
    garnet_ctl_od_v2_request_t lowReq = req;
    lowReq.vf_offset_mv[4] = -125;
    check(encode_od_v2_wire(&lowReq, &wire) == GARNET_CTL_ERR_INVALID_ARG,
          "undervolt below -120 mV rejected by control layer");

    // Decode RDNA4OdStateV2 -> garnet_ctl_od_v2_state_t.
    RDNA4OdStateV2 kst {};
    kst.base.caps_mask = RDNA4_OD_CAP_FAN_CURVE | RDNA4_OD_CAP_GFX_UNDERVOLT;
    kst.vf_offset_min_mv = -90;
    kst.vf_offset_max_mv = 0;
    kst.rollback_state = RDNA4_OD_ROLLBACK_TRIPPED;
    kst.rollback_reason = RDNA4_OD_ROLLBACK_REASON_GPU_RESET;
    kst.unclean_boot_count = 2u;

    garnet_ctl_od_v2_state_t out {};
    out.struct_size = sizeof(out);
    check(decode_od_v2_wire(&kst, &out) == GARNET_CTL_OK, "decode OD V2 state succeeds");
    check(out.vf_offset_min_mv == -90 && out.vf_offset_max_mv == 0, "VF bounds decoded");
    check(out.rollback_state == RDNA4_OD_ROLLBACK_TRIPPED &&
          out.rollback_reason == RDNA4_OD_ROLLBACK_REASON_GPU_RESET &&
          out.unclean_boot_count == 2u, "rollback metadata decoded");
}

void test_allowlist_and_peer_auth() {
    check(allowlist_file_mode_safe(true, false, 0u, 0644u), "root-owned 0644 regular file accepted");
    check(!allowlist_file_mode_safe(true, true, 0u, 0644u), "symlink allowlist rejected");
    check(!allowlist_file_mode_safe(true, false, 501u, 0644u), "non-root allowlist rejected");
    check(!allowlist_file_mode_safe(true, false, 0u, 0664u), "group-writable allowlist rejected");
    check(!allowlist_file_mode_safe(true, false, 0u, 0646u), "world-writable allowlist rejected");

    AllowlistEntry e {};
    check(!parse_allowlist_line("# comment\n", 10u, &e), "comment line skipped");
    check(!parse_allowlist_line("   \n", 4u, &e), "blank line skipped");
    check(!parse_allowlist_line("../bad/id\n", 10u, &e), "path traversal token rejected");
    check(parse_allowlist_line("com.example.hud ABC123DEF0\n", 27u, &e), "valid signingId + teamId parsed");
    check(strcmp(e.signingId, "com.example.hud") == 0 && strcmp(e.teamId, "ABC123DEF0") == 0,
          "parsed allowlist fields match");

    // Built-in Garnet.app/garnetctl authorized only when code signature + trust anchor/path match.
    check(peer_authorized("org.garnet.app", "TEAM1", true, nullptr, 0u, true), "Garnet.app authorized");
    check(peer_authorized("org.garnet.cli", "", true, nullptr, 0u, true), "garnetctl authorized");
    check(!peer_authorized("org.garnet.app", "TEAM1", true, nullptr, 0u, false),
          "spoofed ad-hoc org.garnet.app rejected");
    check(!peer_authorized("org.garnet.app", "TEAM1", false, nullptr, 0u, true), "unsigned Garnet.app rejected");

    const uint8_t rootA[4] = {0x30, 0x82, 0x01, 0xAA};
    const uint8_t rootB[4] = {0x30, 0x82, 0x01, 0xBB};
    check(builtin_peer_trust_matches(true, rootA, sizeof(rootA), false, rootA, sizeof(rootA), false),
          "CA-signed daemon accepts built-in peer chaining to identical root cert");
    check(!builtin_peer_trust_matches(true, rootA, sizeof(rootA), true, rootA, sizeof(rootA), true),
          "CA-signed daemon rejects ad-hoc spoof even in /Applications");
    check(!builtin_peer_trust_matches(true, rootA, sizeof(rootA), false, rootB, sizeof(rootB), true),
          "CA-signed daemon rejects built-in peer with different root cert");
    check(builtin_peer_trust_matches(false, nullptr, 0u, true, nullptr, 0u, true),
          "ad-hoc dev daemon accepts built-in peer in root-trusted install path");
    check(!builtin_peer_trust_matches(false, nullptr, 0u, true, nullptr, 0u, false),
          "ad-hoc dev daemon rejects built-in peer in /tmp");

    check(peer_authorized("com.example.hud", "ABC123DEF0", true, &e, 1u), "allowlisted app + matching team authorized");
    check(!peer_authorized("com.example.hud", "WRONGTEAM", true, &e, 1u), "mismatched teamId rejected");
    check(!peer_authorized("com.evil.tuner", "ABC123DEF0", true, &e, 1u), "unlisted app rejected");

    check(validate_profile_name("quiet-gaming_1.0"), "valid profile name accepted");
    check(!validate_profile_name("../etc/passwd"), "path traversal profile name rejected");
    check(!validate_profile_name(""), "empty profile name rejected");
}

void test_named_smu_profiles() {
    RDNA4OdRequestV2 wire {};
    check(resolve_named_smu_profile("default", nullptr, 0u, &wire) == GARNET_CTL_OK &&
          wire.base.op == RDNA4_OD_OP_RESET_STOCK,
          "built-in default profile resets stock");
    check(resolve_named_smu_profile("quiet", nullptr, 0u, &wire) == GARNET_CTL_OK &&
          wire.base.op == RDNA4_OD_OP_SET_V2 &&
          wire.base.ppt_offset_pct == -10 &&
          wire.busy_boost == 0u,
          "built-in quiet profile reduces PPT and disables busy boost");
    check(resolve_named_smu_profile("performance", nullptr, 0u, &wire) == GARNET_CTL_OK &&
          wire.base.op == RDNA4_OD_OP_SET_V2 &&
          wire.busy_boost == 1u,
          "built-in performance profile enables busy boost");
    check(resolve_named_smu_profile("unknown-profile", nullptr, 0u, &wire) == GARNET_CTL_ERR_NOT_FOUND,
          "unconfigured profile returns NOT_FOUND");
    check(resolve_named_smu_profile("../bad", nullptr, 0u, &wire) == GARNET_CTL_ERR_INVALID_ARG,
          "invalid profile name rejected");

    const char *conf =
        "# Root-owned custom profiles\n"
        "[render-uv]\n"
        "ppt_offset_pct = -8\n"
        "vf_offset_mv = -35\n"
        "gfxclk_offset_mhz = 50\n"
        "busy_boost = 1\n"
        "fan_curve = 40:25,55:40,70:60,80:80,90:100\n"
        "\n"
        "[bad-overvolt]\n"
        "vf_offset_mv = 15\n";
    check(resolve_named_smu_profile("render-uv", conf, strlen(conf), &wire) == GARNET_CTL_OK &&
          wire.base.ppt_offset_pct == -8 &&
          wire.vf_offset_mv[0] == -35 && wire.vf_offset_mv[5] == -35 &&
          wire.gfxclk_foffset_mhz == 50 &&
          wire.base.point_count == RDNA4_OD_FAN_POINTS &&
          wire.base.curve_pwm_pct[4] == 100u,
          "custom smu-profiles.conf profile resolves cleanly");
    check(resolve_named_smu_profile("bad-overvolt", conf, strlen(conf), &wire) == GARNET_CTL_ERR_INVALID_ARG,
          "positive vf_offset_mv in smu-profiles.conf rejected fail-closed");
}

void test_rate_limiter() {
    RateLimiter rl {};
    uint64_t t = 1000000000ULL;
    for (uint32_t i = 0u; i < RateLimiter::kBurst; ++i) {
        check(rl.allow(t), "burst write allowed");
    }
    check(!rl.allow(t), "burst+1 write rate-limited");
    check(rl.allow(t + RateLimiter::kRefillUnitNs), "1 token refilled after 50 ms");
}

} // namespace

int main() {
    test_od_v2_wire_roundtrip_and_rejection();
    test_allowlist_and_peer_auth();
    test_named_smu_profiles();
    test_rate_limiter();
    printf("garnet_ctl_pure_test: %d checks, %d failed\n", gChecks, gFails);
    return gFails ? 1 : 0;
}
