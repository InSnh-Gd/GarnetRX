// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for Garnet Metal bridge pure logic: IOAccelConfig
// atomic population, vhook dispatch and rate limiting, buffer-cap scaling,
// AppleGVA publication policy, and GarnetMetalOps ABI checks.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "GarnetNativeABI.h"
#include "amd/garnet_boot_default_pure.h"
#include "amd/native_metal_pure.h"

namespace {

using namespace garnetmetal;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

void test_config_and_open_verdicts(Suite &s) {
    // Readiness sticky latch and open verdicts
    s.check(ready_at_publish(false, false) == kReadyYes && ready_at_publish(true, false) == kReadyNo &&
            ready_at_publish(false, true) == kReadyNo, "ready_at_publish respects sticky and live hang");
    s.check(ready_sticky_after(false, true) && ready_sticky_after(true, false), "sticky hang never clears");

    s.check(native_open_verdict(false, true, true, true) == kUnsupported, "bad type unsupported");
    s.check(native_open_verdict(true, false, true, true) == kNotReady, "dead device not ready");
    s.check(native_open_verdict(true, true, false, true) == kBadArg, "non-accel bad arg");
    s.check(native_open_verdict(true, true, true, false) == kNotReady, "unlinked bridge not ready");
    s.check(native_open_verdict(true, true, true, true) == kOk, "healthy bridge admits open");

    // Atomic IOAccelConfig population (pre-existing limit at 0x4c required;
    // +0x50 alignment mask and +0x54 max bytesPerRow are populated by kCfgStores).
    std::array<uint8_t, kCfgBytes> cfg{};
    const uint64_t name_ptr = 0xFFFFFF8012345000ull;
    // Missing +0x4c limit field -> atomic failure leaves cfg untouched
    s.check(config_populate(cfg.data(), kCfgBytes, name_ptr) == static_cast<int>(10u + kCfgLimit4c),
            "config_populate fails when limit4c is zero");
    s.check(ld_le(cfg.data() + kOffName, 8u) == 0ull &&
            ld_le(cfg.data() + kOffLim50, 4u) == 0ull &&
            ld_le(cfg.data() + kOffLim54, 4u) == 0ull,
            "failed config_populate leaves target untouched");

    // Populate required pre-existing +0x4c limit -> succeeds, forces headless pipeUC=0,
    // and advertises +0x50 = 255 (256B row alignment mask) and +0x54 = 0x7fffffff.
    st_le(cfg.data(), kOffLim4c, 4u, 0x100u);
    cfg[kOffPipeUC] = 1u;
    s.check(config_populate(cfg.data(), kCfgBytes, name_ptr) == 0, "config_populate succeeds with valid limit4c");
    s.check(ld_le(cfg.data() + kOffName, 8u) == name_ptr && cfg[kOffPipeUC] == 0u,
            "config_populate writes name pointer and clears pipeUC");
    s.check(ld_le(cfg.data() + kOffLim50, 4u) == 255ull &&
            ld_le(cfg.data() + kOffLim54, 4u) == 0x7fffffffull,
            "config_populate advertises +0x50=255 and +0x54=0x7fffffff by default");
    s.check(config_populate(cfg.data(), kCfgBytes - 1u, name_ptr) == 1, "wrong struct size rejected");

    // Boot-arg override helper: accepts 63/127/255, rejects/defaults invalid masks to 255.
    s.check(resolve_ioaccel_align_mask(false, 127u) == 255u, "absent align mask defaults to 255");
    s.check(resolve_ioaccel_align_mask(true, 63u) == 63u &&
            resolve_ioaccel_align_mask(true, 127u) == 127u &&
            resolve_ioaccel_align_mask(true, 255u) == 255u,
            "valid power-of-two-minus-one align masks accepted");
    s.check(resolve_ioaccel_align_mask(true, 0u) == 255u &&
            resolve_ioaccel_align_mask(true, 31u) == 255u &&
            resolve_ioaccel_align_mask(true, 64u) == 255u &&
            resolve_ioaccel_align_mask(true, 100u) == 255u &&
            resolve_ioaccel_align_mask(true, 128u) == 255u &&
            resolve_ioaccel_align_mask(true, 256u) == 255u &&
            resolve_ioaccel_align_mask(true, 511u) == 255u &&
            resolve_ioaccel_align_mask(true, 0xffffffffu) == 255u,
            "invalid align masks rejected and defaulted to 255");
    s.check(config_populate(cfg.data(), kCfgBytes, name_ptr, 0ull, 127u) == 0 &&
            ld_le(cfg.data() + kOffLim50, 4u) == 127ull &&
            ld_le(cfg.data() + kOffLim54, 4u) == 0x7fffffffull,
            "config_populate applies valid 127 align mask rollback override");
    s.check(config_populate(cfg.data(), kCfgBytes, name_ptr, 0ull, 100u) == 0 &&
            ld_le(cfg.data() + kOffLim50, 4u) == 255ull,
            "config_populate rejects invalid align mask and falls back to 255");

    // Real VRAM propagation preserves discrete GPU flag (bit 21 = 0) and keeps
    // IOAccelConfig +0x88 (peer_group_id) strictly 0 so SPDisplaysReporter never
    // fabricates bogus GPU Peer Group / Infinity Fabric Link entries.
    const uint64_t vram16g = 16ull << 30;
    st_le(cfg.data(), kOffPeerGroupId, 8u, 0x3C5800000ull);
    s.check(config_populate(cfg.data(), kCfgBytes, name_ptr, vram16g) == 0,
            "config_populate accepts explicit VRAM size");
    s.check(ld_le(cfg.data() + kOffVramRam, 8u) == vram16g &&
            ld_le(cfg.data() + kOffPeerGroupId, 8u) == 0ull &&
            (ld_le(cfg.data() + kOffF0, 4u) & (1u << 21)) == 0u,
            "config_populate reports real VRAM with discrete bit 21 = 0 and peer_group_id = 0");

    // Stamp page & task window (reserves [0x0000..0x3FFFF] including 2-page SQ trap TBA/TMA)
    s.check(stamp_page_ok(0x200000ull, 0x1000u, 0x1000u) && !stamp_page_ok(0x200004ull, 0x1000u, 0x1000u),
            "stamp page requires 4KiB alignment");
    uint64_t win_sz = 0u, win_res = 0u;
    s.check(task_window(0u, &win_sz, &win_res) == 0 &&
                win_sz == 0x400000000ull &&
                win_res == kTaskVaReserve &&
                win_res == 0x40000ull &&
                kTaskSqTrapTbaVa == 0x3E000ull &&
                kTaskSqTrapTmaVa == 0x3F000ull &&
                kTaskSqTrapPages == 2u &&
                kTaskSqTrapTbaVa + kTaskSqTrapPages * 0x1000ull <= win_res,
            "task window is 16 GiB with 256 KiB reserve covering 2-page SQ trap TBA/TMA");
    s.check(task_window(2u, &win_sz, &win_res) == -1, "invalid task window kind rejected");
}

void test_vhook_buffers_and_gva(Suite &s) {
    // Vhook rate limiter buckets
    VhookCounts vc{};
    for (uint32_t i = 1u; i <= 5u; ++i) {
        const uint32_t n = vhook_count(vc, GARNET_VC_RESOURCE, 60u);
        s.check(n == i, "vhook count increments per (class, slot)");
        s.check(vhook_log_kind(n) == (i <= kVhookLogFirst ? kVhLogFull : kVhLogNone),
                "first 4 calls log full, 5th suppressed");
    }
    s.check(vhook_log_kind(kVhookLogEvery) == kVhLogCount, "every 4096th call logs count");

    // Vhook safe out-parameter handler
    uint64_t out64 = 0xDEADBEEFull;
    uint64_t ret = 99u;
    const uint64_t vm_args[2] = {0u, reinterpret_cast<uintptr_t>(&out64)};
    s.check(vhook_handle(GARNET_FACT_VIDMEMORY, GARNET_VC_VIDMEMORY, 43u, vm_args, 2u, &ret, 0x1000ull) == 1 &&
            out64 == 0ull && ret == 0ull, "vidmemory slot 43 zeroes out64");
    s.check(vhook_handle(GARNET_FACT_VIDMEMORY, GARNET_VC_VIDMEMORY, 43u, vm_args, 2u, &ret, ~0ull) == 0,
            "vhook rejects pointer below kmin");
    ret = 0u;
    s.check(vhook_handle(GARNET_FACT_VIDMEMORY, GARNET_VC_VIDMEMORY, 61u, nullptr, 0u, &ret, 0x1000ull) == 1 &&
            ret == 1ull, "vidmemory slot 61 accepts BootKC nullptr args when nargs == 0 and returns 1");

    uint64_t a = 1u, b = 2u;
    const uint64_t res_same[2] = {reinterpret_cast<uintptr_t>(&a), reinterpret_cast<uintptr_t>(&a)};
    const uint64_t res_diff[2] = {reinterpret_cast<uintptr_t>(&a), reinterpret_cast<uintptr_t>(&b)};
    s.check(vhook_handle(GARNET_FACT_RESOURCE, GARNET_VC_RESOURCE, 62u, res_same, 2u, &ret, 0x1000ull) == 0,
            "resource slot 62 rejects aliased output pointers");
    s.check(vhook_handle(GARNET_FACT_RESOURCE, GARNET_VC_RESOURCE, 62u, res_diff, 2u, &ret, 0x1000ull) == 1 &&
            a == 0u && b == 0u, "resource slot 62 zeroes both distinct outputs");

    // Buffer cap scaling
    s.check(max_buffer_bytes(2ull << 30) == (2ull << 30) && max_buffer_bytes(16ull << 30) == kMaxSingleBuffer,
            "max_buffer_bytes clamps at 4 GiB");
    s.check(composite_max_buffer_bytes(16ull << 30, 12ull << 30) == (12ull << 30),
            "composite buffer cap expands to clamped budget");

    // AppleGVA publication policy
    s.check(gva_boot_enabled(false, 0u) && !gva_boot_enabled(true, 0u), "GVA boot arg defaults ON");
    s.check(gva_publish_enabled(true, 1u, true, false) && !gva_publish_enabled(true, 0u, true, false) &&
            !gva_publish_enabled(true, 1u, false, false) && !gva_publish_enabled(true, 1u, true, true),
            "GVA requires bootOn + VCN submit + VT + not hung");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_config_and_open_verdicts(s);
    test_vhook_buffers_and_gva(s);
    std::printf("native_metal_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
