/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_counters.cpp - Linux/macOS ASan+UBSan host regression suite for
 * pure-native GFX12 MTLCounter / MTLCounterSet / MTLCounterSampleBuffer contracts
 * and PM4 RELEASE_MEM(TIMESTAMP) packet emission (zero Vulkan, zero SPIR-V).
 */
#include "native/gm_native_compute_pure.h"
#include "native/gm_native_counter_pure.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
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

void test_csb_descriptor_validation_and_error_codes() {
    using namespace gm::native;

    /* Valid storage modes (Shared and Private) and bounds. */
    const char *why = nullptr;
    EXPECT(native_counter_validate_desc(4u, RDNA4CNT_STORAGE_SHARED, &why) ==
               NativeCounterErrorCode::Ok,
           "Shared sampleCount=4 must succeed");
    EXPECT(native_counter_validate_desc(4u, RDNA4CNT_STORAGE_PRIVATE, &why) ==
               NativeCounterErrorCode::Ok,
           "Private sampleCount=4 must succeed");
    EXPECT(native_counter_validate_desc(RDNA4CNT_MAX_SAMPLES, RDNA4CNT_STORAGE_SHARED, &why) ==
               NativeCounterErrorCode::Ok,
           "sampleCount == RDNA4CNT_MAX_SAMPLES must succeed");

    /* Invalid descriptors map to MTLCounterSampleBufferErrorInvalid. */
    EXPECT(native_counter_validate_desc(0u, RDNA4CNT_STORAGE_SHARED, &why) ==
               NativeCounterErrorCode::Invalid,
           "sampleCount=0 must return Invalid");
    EXPECT(why != nullptr, "Invalid descriptor must supply reason");
    EXPECT(native_counter_validate_desc(8u, RDNA4CNT_STORAGE_MANAGED, &why) ==
               NativeCounterErrorCode::Invalid,
           "Managed storageMode must return Invalid");
    EXPECT(native_counter_validate_desc(8u, RDNA4CNT_STORAGE_MEMORYLESS, &why) ==
               NativeCounterErrorCode::Invalid,
           "Memoryless storageMode must return Invalid");
    EXPECT(native_counter_validate_desc(8u, 99u, &why) == NativeCounterErrorCode::Invalid,
           "Unknown storageMode must return Invalid");

    /* Exceeding device limit maps to MTLCounterSampleBufferErrorOutOfMemory. */
    EXPECT(native_counter_validate_desc(static_cast<uint64_t>(RDNA4CNT_MAX_SAMPLES) + 1u,
                                        RDNA4CNT_STORAGE_SHARED, &why) ==
               NativeCounterErrorCode::OutOfMemory,
           "sampleCount > MAX_SAMPLES must return OutOfMemory");

    /* Kill-switch helper (default ON; =0 disables). */
    EXPECT(native_counters_enabled(nullptr), "default counters enabled");
    EXPECT(native_counters_enabled(""), "empty env keeps counters enabled");
    EXPECT(native_counters_enabled("1"), "env=1 keeps counters enabled");
    EXPECT(!native_counters_enabled("0"), "GARNET_NATIVE_COUNTERS=0 disables counters");

    ++g_pass;
    std::printf("[PASS] test_csb_descriptor_validation_and_error_codes\n");
}

void test_supports_counter_sampling_matrix() {
    using namespace gm::native;

    /* Unsupported or bogus clock_crystal_freq (incl. Mesa fallback sentinel 1 kHz) must fail closed. */
    const NativeCounterCaps cap_no_kext = native_counter_caps_from_clock(false, 100000u, 64u);
    EXPECT(!cap_no_kext.supported, "no kext timestamp must be unsupported");
    for (uint64_t sp = 0u; sp <= 5u; ++sp) {
        EXPECT(!native_counter_supports_sampling_point(cap_no_kext, sp),
               "all sampling points must be false without kext timestamp");
    }

    const NativeCounterCaps cap_zero_clk = native_counter_caps_from_clock(true, 0u, 64u);
    EXPECT(!cap_zero_clk.supported, "clock_crystal_freq=0 must fail closed");

    const NativeCounterCaps cap_sentinel_clk = native_counter_caps_from_clock(true, 1u, 64u);
    EXPECT(!cap_sentinel_clk.supported,
           "clock_crystal_freq=1 Mesa sentinel must fail closed (avoids 10^5x ns error)");

    const NativeCounterCaps cap_bad_bits = native_counter_caps_from_clock(true, 100000u, 0u);
    EXPECT(!cap_bad_bits.supported, "valid_bits=0 must fail closed");

    const NativeCounterCaps cap_bad_bits_hi = native_counter_caps_from_clock(true, 100000u, 65u);
    EXPECT(!cap_bad_bits_hi.supported, "valid_bits=65 must fail closed");

    /* Real Navi44/Navi48 100 MHz REFCLK (100,000 kHz -> 10.0 ns/tick). */
    const NativeCounterCaps cap_ok = native_counter_caps_from_clock(true, 100000u, 64u);
    EXPECT(cap_ok.supported, "100 MHz + kext timestamp must be supported");
    EXPECT(cap_ok.valid_bits == 64u, "valid_bits preserved");
    EXPECT(cap_ok.period_ns == 10.0, "100,000 kHz must yield 10.0 ns/tick");

    /* Honest matrix: Stage (Compute/Blit/Render pass start/end), Draw (render in-IB),
     * Dispatch, and Blit YES; TileDispatch remains NO. */
    EXPECT(native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_STAGE),
           "AtStageBoundary supported across compute/blit/render passes");
    EXPECT(native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_DISPATCH),
           "AtDispatchBoundary supported on compute");
    EXPECT(native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_BLIT),
           "AtBlitBoundary supported via SampleTimestamp batch");
    EXPECT(native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_DRAW),
           "AtDrawBoundary supported via inline render GFX RELEASE_MEM");
    EXPECT(!native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_TILE_DISPATCH),
           "AtTileDispatchBoundary must stay false");
    EXPECT(!native_counter_supports_sampling_point(cap_ok, 99u),
           "unknown sampling point must stay false");

    /* Kill-switch suppresses all points even with valid caps. */
    EXPECT(!native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_STAGE, "0"),
           "kill-switch disables AtStageBoundary");
    EXPECT(!native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_DRAW, "0"),
           "kill-switch disables AtDrawBoundary");
    EXPECT(!native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_DISPATCH, "0"),
           "kill-switch disables AtDispatchBoundary");
    EXPECT(!native_counter_supports_sampling_point(cap_ok, RDNA4CNT_SP_BLIT, "0"),
           "kill-switch disables AtBlitBoundary");

    ++g_pass;
    std::printf("[PASS] test_supports_counter_sampling_matrix\n");
}

void test_unsampled_and_sampled_resolution_and_conversion() {
    using namespace gm::native;

    rdna4cnt_pool_state st = {};
    EXPECT(rdna4cnt_pool_init(&st, 8u, RDNA4CNT_STORAGE_SHARED, 48u, 10.0) != 0, "pool init");

    /* Backing slots initialized to MTLCounterErrorValue (~0ULL), except slot 1 left 0,
     * slot 2 marked sampled with real ticks (including upper garbage bits outside 48-bit mask),
     * slot 3 marked sampled with 0 (unwritten), slot 4 marked sampled with ~0ULL (aborted),
     * slot 5 marked sampled with max 48-bit ticks to verify scaling. */
    std::vector<uint64_t> raw(8u, RDNA4CNT_ERROR_VALUE);
    raw[0] = 12345u; /* NOT marked sampled -> must resolve as ERROR_VALUE */
    raw[1] = 0u;     /* NOT marked sampled -> must resolve as ERROR_VALUE */
    raw[2] = (0xABCDull << 48u) | 1000ull; /* sampled -> mask to 1000 -> 10000 ns */
    raw[3] = 0ull;   /* sampled but still 0 (not written by GPU) -> ERROR_VALUE */
    raw[4] = RDNA4CNT_ERROR_VALUE; /* sampled but still sentinel -> ERROR_VALUE */
    raw[5] = 0x0000FFFFFFFFFFFFull; /* valid 48-bit ticks */
    raw[6] = (0xABCDull << 48u);    /* upper garbage + masked 0 -> unavailable */

    EXPECT(rdna4cnt_slot_mark_sampled(&st, 2u) != 0, "mark slot 2");
    EXPECT(rdna4cnt_slot_mark_sampled(&st, 3u) != 0, "mark slot 3");
    EXPECT(rdna4cnt_slot_mark_sampled(&st, 4u) != 0, "mark slot 4");
    EXPECT(rdna4cnt_slot_mark_sampled(&st, 5u) != 0, "mark slot 5");
    EXPECT(rdna4cnt_slot_mark_sampled(&st, 6u) != 0, "mark slot 6");

    std::vector<uint64_t> out(8u, 0x5555ull);
    EXPECT(native_counter_resolve_slots(st, raw.data(), 0u, 8u, out.data()), "resolve full range");
    EXPECT(out[0] == RDNA4CNT_ERROR_VALUE, "unsampled slot 0 must be unavailable even if memory nonzero");
    EXPECT(out[1] == RDNA4CNT_ERROR_VALUE, "unsampled slot 1 must be unavailable");
    EXPECT(out[2] == 10000ull, "sampled slot 2 must mask valid_bits=48 and multiply by 10 ns/tick");
    EXPECT(out[3] == RDNA4CNT_ERROR_VALUE, "sampled slot 3 with raw 0 must fail closed to unavailable");
    EXPECT(out[4] == RDNA4CNT_ERROR_VALUE, "sampled slot 4 with raw ~0ULL must remain unavailable");
    EXPECT(out[5] == 0x0000FFFFFFFFFFFFull * 10ull, "sampled slot 5 exact 48-bit * 10 ns");
    EXPECT(out[6] == RDNA4CNT_ERROR_VALUE, "sampled slot 6 with masked ticks == 0 must be unavailable");
    EXPECT(out[7] == RDNA4CNT_ERROR_VALUE, "unsampled slot 7 must be unavailable");

    /* Overflow saturation never collides with MTLCounterErrorValue (~0ULL). */
    rdna4cnt_pool_state st64 = {};
    EXPECT(rdna4cnt_pool_init(&st64, 2u, RDNA4CNT_STORAGE_SHARED, 64u, 10.0) != 0, "pool64 init");
    EXPECT(rdna4cnt_slot_mark_sampled(&st64, 0u) != 0, "mark slot 0");
    EXPECT(rdna4cnt_slot_mark_sampled(&st64, 1u) != 0, "mark slot 1");
    uint64_t raw64[2] = {UINT64_MAX - 1ull, 500ull};
    uint64_t out64[2] = {0u, 0u};
    EXPECT(native_counter_resolve_slots(st64, raw64, 0u, 2u, out64), "resolve64");
    EXPECT(out64[0] == RDNA4CNT_MAX_VALID_NS, "overflow saturates at UINT64_MAX - 1");
    EXPECT(out64[1] == 5000ull, "500 ticks * 10 ns");

    /* Fractional period conversion (e.g., 27 MHz -> 37.037037... ns/tick). */
    const double p27 = 1e6 / 27000.0;
    const uint64_t ns27 = rdna4cnt_ticks_to_ns(27000000ull, 64u, p27);
    EXPECT(ns27 >= 999999990ull && ns27 <= 1000000010ull, "27 MHz * 27M ticks ~= 1s");

    /* Sub-range resolve (location=2, length=2). */
    uint64_t sub[2] = {0u, 0u};
    EXPECT(native_counter_resolve_slots(st, raw.data(), 2u, 2u, sub), "subrange resolve");
    EXPECT(sub[0] == 10000ull && sub[1] == RDNA4CNT_ERROR_VALUE, "subrange values");

#ifndef HAVE_AMDGPU_DARWIN
    /* Linux offline path cannot submit to real GPU; verify pure logic above covers
     * non-zero resolved values and GPU submission/live ticks remain Darwin-only. */
    std::printf("[INFO] Linux offline: skipping live GPU RELEASE_MEM submission check\n");
#endif

    rdna4cnt_pool_destroy(&st64);
    rdna4cnt_pool_destroy(&st);
    ++g_pass;
    std::printf("[PASS] test_unsampled_and_sampled_resolution_and_conversion\n");
}

void test_resolve_counter_range_rejections() {
    using namespace gm::native;

    uint64_t raw[4] = {100u, 200u, 300u, 400u};
    uint64_t out[4] = {0u, 0u, 0u, 0u};

    /* Private storageMode must reject CPU resolve. */
    rdna4cnt_pool_state st_priv = {};
    EXPECT(rdna4cnt_pool_init(&st_priv, 4u, RDNA4CNT_STORAGE_PRIVATE, 64u, 10.0) != 0, "priv init");
    EXPECT(!native_counter_resolve_slots(st_priv, raw, 0u, 2u, out),
           "Private storageMode resolveCounterRange must fail closed");
    rdna4cnt_pool_destroy(&st_priv);

    /* Shared out-of-bounds, zero-length, overflow, and null pointer rejections. */
    rdna4cnt_pool_state st = {};
    EXPECT(rdna4cnt_pool_init(&st, 4u, RDNA4CNT_STORAGE_SHARED, 64u, 10.0) != 0, "shared init");
    EXPECT(!native_counter_resolve_slots(st, raw, 0u, 0u, out), "length=0 rejected");
    EXPECT(!native_counter_resolve_slots(st, raw, 4u, 1u, out), "location==count rejected");
    EXPECT(!native_counter_resolve_slots(st, raw, 2u, 3u, out), "location+length>count rejected");
    EXPECT(!native_counter_resolve_slots(st, raw, std::numeric_limits<uint64_t>::max() - 1ull, 4u, out),
           "overflow range rejected");
    EXPECT(!native_counter_resolve_slots(st, nullptr, 0u, 1u, out), "null raw rejected");
    EXPECT(!native_counter_resolve_slots(st, raw, 0u, 1u, nullptr), "null out rejected");
    rdna4cnt_pool_destroy(&st);

    ++g_pass;
    std::printf("[PASS] test_resolve_counter_range_rejections\n");
}

void test_sample_timestamps_midpoint_and_fail_closed() {
    using namespace gm::native;

    struct MockClock {
        uint64_t calls[4] = {1000ull, 1200ull, 2000ull, 2500ull};
        size_t idx = 0u;
        uint64_t now() { return calls[idx++]; }
    } clk;

    const NativeCounterCaps cap_ok = native_counter_caps_from_clock(true, 100000u, 64u);
    uint64_t cpu0 = 0ull, gpu0 = 999ull;
    native_counter_sample_timestamps_pair(
        [&]() { return clk.now(); },
        [](uint64_t &ticks) {
            ticks = 5000ull;
            return true;
        },
        cap_ok, &cpu0, &gpu0);
    EXPECT(cpu0 == 1100ull, "first cpu midpoint must be (1000+1200)/2");
    EXPECT(gpu0 == 50000ull, "first gpu ns must be 5000 * 10 ns");

    uint64_t cpu1 = 0ull, gpu1 = 999ull;
    native_counter_sample_timestamps_pair(
        [&]() { return clk.now(); },
        [](uint64_t &ticks) {
            ticks = 6000ull;
            return true;
        },
        cap_ok, &cpu1, &gpu1);
    EXPECT(cpu1 == 2250ull && cpu1 >= cpu0, "second cpu midpoint monotonic");
    EXPECT(gpu1 == 60000ull && gpu1 >= gpu0, "second gpu ns monotonic");

    /* GPU read failure must fail closed to gpu=0 (never fake with CPU time). */
    uint64_t cpu_fail = 0ull, gpu_fail = 123456ull;
    native_counter_sample_timestamps_pair(
        []() { return 7777ull; },
        [](uint64_t &ticks) {
            ticks = 999999ull;
            return false;
        },
        cap_ok, &cpu_fail, &gpu_fail);
    EXPECT(cpu_fail == 7777ull, "cpu timestamp still populated on GPU read failure");
    EXPECT(gpu_fail == 0ull, "gpu timestamp must be 0 on read failure");

    /* Unsupported caps must fail closed to gpu=0 without invoking GPU callback. */
    bool gpu_called = false;
    uint64_t gpu_unsup = 987654ull;
    const NativeCounterCaps cap_bad = native_counter_caps_from_clock(false, 100000u, 64u);
    native_counter_sample_timestamps_pair(
        []() { return 8888ull; },
        [&](uint64_t &) {
            gpu_called = true;
            return true;
        },
        cap_bad, &cpu_fail, &gpu_unsup);
    EXPECT(!gpu_called, "GPU callback must not run when caps unsupported");
    EXPECT(gpu_unsup == 0ull, "gpu timestamp must be 0 when caps unsupported");

    ++g_pass;
    std::printf("[PASS] test_sample_timestamps_midpoint_and_fail_closed\n");
}

void test_pm4_release_mem_timestamp_encoding_and_guards() {
    uint32_t buf[64] = {};
    gm_native_compute_ib_t ib = {};
    EXPECT(gm_native_ib_init(&ib, buf, 64u), "ib init");

    const uint64_t dst_va = 0x0000000100203040ull;
    EXPECT(gm_native_ib_emit_release_mem_timestamp(&ib, dst_va, false, true), "emit release_mem ts");
    EXPECT(ib.len_dw == 8u, "RELEASE_MEM must be 8 dwords");

    const uint32_t hdr = buf[0];
    EXPECT((hdr >> 30) == 3u, "TYPE3 packet");
    EXPECT(((hdr >> 16) & 0x3FFFu) == 6u, "count_minus1 == 6");
    EXPECT(((hdr >> 8) & 0xFFu) == GM_NATIVE_PM4_OP_RELEASE_MEM, "opcode 0x49 RELEASE_MEM");
    EXPECT((hdr & GM_NATIVE_PM4_SHADER_TYPE_COMPUTE) != 0u,
           "compute ring RELEASE_MEM must set SHADER_TYPE_COMPUTE bit");

    const uint32_t dw1 = buf[1];
    EXPECT((dw1 & 0x3Fu) == GM_NATIVE_PM4_EVENT_BOTTOM_OF_PIPE_TS, "EVENT_TYPE BOTTOM_OF_PIPE_TS (0x28)");
    EXPECT(((dw1 >> 8) & 0xFu) == GM_NATIVE_PM4_EVENT_INDEX_TS_FENCE, "EVENT_INDEX == 5");
    EXPECT((dw1 & GM_NATIVE_RM_GL2_WB) != 0u, "GL2_WB set");
    EXPECT((dw1 & GM_NATIVE_RM_GL2_INV) == 0u, "GL2_INV clear when inv_l2=false");
    EXPECT((dw1 & GM_NATIVE_RM_SEQ_FORWARD) != 0u, "SEQ_FORWARD set");
    EXPECT((dw1 & GM_NATIVE_RM_CACHE_POLICY_BYPASS) == GM_NATIVE_RM_CACHE_POLICY_BYPASS,
           "CACHE_POLICY_BYPASS set");

    const uint32_t dw2 = buf[2];
    EXPECT(((dw2 >> 29) & 0x7u) == GM_NATIVE_RM_DATA_SEL_TIMESTAMP,
           "DATA_SEL must be TIMESTAMP (3), not 64BIT (2)");
    EXPECT(((dw2 >> 24) & 0x3u) == GM_NATIVE_RM_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM,
           "INT_SEL must be SEND_DATA_AFTER_WR_CONFIRM (3), not IRQ (2)");

    EXPECT(buf[3] == static_cast<uint32_t>(dst_va & 0xFFFFFFF8ull), "VA lo");
    EXPECT(buf[4] == static_cast<uint32_t>(dst_va >> 32), "VA hi");
    EXPECT(buf[5] == 0u && buf[6] == 0u && buf[7] == 0u, "data/ctxid zeroed");

    /* inv_l2=true sets GL2_INV. */
    EXPECT(gm_native_ib_emit_release_mem_timestamp(&ib, dst_va + 8ull, true, true), "emit with inv_l2");
    EXPECT((buf[9] & GM_NATIVE_RM_GL2_INV) != 0u, "GL2_INV set when inv_l2=true");

    /* Guard failures must reject without emitting partial dwords. */
    const uint32_t saved_len = ib.len_dw;
    EXPECT(!gm_native_ib_emit_release_mem_timestamp(&ib, 0ull, false, true), "null VA rejected");
    EXPECT(!gm_native_ib_emit_release_mem_timestamp(&ib, dst_va + 4ull, false, true), "unaligned VA rejected");
    EXPECT(!gm_native_ib_emit_release_mem_timestamp(&ib, 0x00FF000100203040ull, false, true),
           "non-canonical 48-bit VA rejected");
    EXPECT(!gm_native_ib_emit_release_mem_timestamp(nullptr, dst_va, false, true), "null ib rejected");
    EXPECT(ib.len_dw == saved_len, "failed emits must not advance len_dw");

    /* Tight capacity overflow guard. */
    uint32_t small[32] = {};
    gm_native_compute_ib_t small_ib = {};
    EXPECT(gm_native_ib_init(&small_ib, small, 32u), "small ib init");
    small_ib.len_dw = 28u; /* only 4 dwords free */
    EXPECT(!gm_native_ib_emit_release_mem_timestamp(&small_ib, dst_va, false, true),
           "insufficient space rejected");
    EXPECT(small_ib.overflowed && small_ib.len_dw == 28u, "overflow marked with no partial write");

    ++g_pass;
    std::printf("[PASS] test_pm4_release_mem_timestamp_encoding_and_guards\n");
}

void test_vertex_amplification_baseline() {
    using namespace gm::native;

    /* Device query: strictly baseline count == 1. */
    EXPECT(native_vertex_amp_supported_count(1u), "count=1 must be supported");
    EXPECT(!native_vertex_amp_supported_count(0u), "count=0 must be rejected");
    EXPECT(!native_vertex_amp_supported_count(2u), "count=2 must be rejected");
    EXPECT(!native_vertex_amp_supported_count(4u), "count=4 must be rejected");

    /* Pipeline descriptor maxVertexAmplificationCount validation. */
    const char *why = nullptr;
    EXPECT(native_vertex_amp_validate_pipeline(1u, &why), "pipeline max=1 must pass");
    why = nullptr;
    EXPECT(!native_vertex_amp_validate_pipeline(0u, &why) && why != nullptr,
           "pipeline max=0 must fail closed with reason");
    why = nullptr;
    EXPECT(!native_vertex_amp_validate_pipeline(2u, &why) && why != nullptr,
           "pipeline max=2 must fail closed with reason");

    /* Encoder setVertexAmplificationCount:viewMappings: validation. */
    const rdna4amp_mapping zero_map[1] = {{0u, 0u}};
    const rdna4amp_mapping bad_vp[1] = {{1u, 0u}};
    const rdna4amp_mapping bad_layer[1] = {{0u, 1u}};
    const rdna4amp_mapping two_maps[2] = {{0u, 0u}, {0u, 1u}};

    EXPECT(native_vertex_amp_validate_draw(1u, nullptr, &why), "count=1 nil mappings must pass");
    EXPECT(native_vertex_amp_validate_draw(1u, zero_map, &why), "count=1 {0,0} mapping must pass");
    why = nullptr;
    EXPECT(!native_vertex_amp_validate_draw(0u, nullptr, &why) && why != nullptr,
           "draw count=0 must fail closed");
    why = nullptr;
    EXPECT(!native_vertex_amp_validate_draw(2u, two_maps, &why) && why != nullptr,
           "draw count=2 must fail closed");
    why = nullptr;
    EXPECT(!native_vertex_amp_validate_draw(1u, bad_vp, &why) && why != nullptr,
           "non-zero viewport offset must fail closed");
    why = nullptr;
    EXPECT(!native_vertex_amp_validate_draw(1u, bad_layer, &why) && why != nullptr,
           "non-zero layer offset must fail closed");

    ++g_pass;
    std::printf("[PASS] test_vertex_amplification_baseline\n");
}

} // namespace

int main() {
    test_csb_descriptor_validation_and_error_codes();
    test_supports_counter_sampling_matrix();
    test_unsampled_and_sampled_resolution_and_conversion();
    test_resolve_counter_range_rejections();
    test_sample_timestamps_midpoint_and_fail_closed();
    test_pm4_release_mem_timestamp_encoding_and_guards();
    test_vertex_amplification_baseline();
    std::printf("native-m3-counters summary: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
