/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_tile.cpp - Host ASan+UBSan+LSan regression tests for GEO-004:
 * Decision 4 GARNET_NATIVE_TILE opt-in gate, imageblock layout & 64 KiB LDS
 * budget enforcement, dispatchThreadsPerTile bounds checks, stage-table pack,
 * and strict PM4 emission/validation.
 */
#include "native/gm_native_tile.h"

#include <cstdio>
#include <cstdlib>
#include <string>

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

void test_decision4_gate() {
    check(!native_tile_enabled(nullptr) || std::getenv("GARNET_NATIVE_TILE") != nullptr,
          "default env unset disables tile");
    check(!native_tile_enabled(""), "empty env disables tile");
    check(!native_tile_enabled("0"), "env=0 disables tile");
    check(!native_tile_enabled("true"), "env=true disables tile");
    check(!native_tile_enabled("1 "), "env='1 ' disables tile");
    check(native_tile_enabled("1"), "exact env=1 enables tile");
    check(native_tile_ready(false, "1"), "non-WS with env=1 ready");
    check(!native_tile_ready(true, "1"), "WindowServer with env=1 always disabled");
}

void test_imageblock_and_dispatch_validation() {
    TileImageblockLayout layout{};
    std::string err;
    check(plan_tile_imageblock_layout(16u, 16u, 1u, 16u, 0u, layout, &err) == TileStatus::Ok,
          "16x16x1 16B/sample fits in 64 KiB LDS");
    check(layout.tile_imageblock_bytes == 4096u && layout.total_lds_bytes == 4096u,
          "16x16x1 imageblock byte calculation exact");

    check(plan_tile_imageblock_layout(12u, 12u, 1u, 16u, 0u, layout, &err) ==
              TileStatus::InvalidTileSize,
          "non-standard 12x12 tile size rejected");
    check(plan_tile_imageblock_layout(16u, 16u, 3u, 16u, 0u, layout, &err) ==
              TileStatus::InvalidSampleCount,
          "invalid sample count 3 rejected");
    check(plan_tile_imageblock_layout(32u, 32u, 4u, 32u, 0u, layout, &err) ==
              TileStatus::LdsBudgetExceeded,
          "32x32x4 32B/sample > 64 KiB LDS rejected fail-closed");

    check(plan_tile_imageblock_layout(32u, 16u, 1u, 16u, 1024u, layout, &err) == TileStatus::Ok,
          "32x16x1 16B/sample + 1 KiB TG mem accepted");
    check(validate_tile_dispatch_threads(layout, 32u, 16u, 1u, &err) == TileStatus::Ok,
          "exact 32x16x1 dispatchThreadsPerTile accepted");
    check(validate_tile_dispatch_threads(layout, 0u, 16u, 1u, &err) ==
              TileStatus::ThreadgroupOutOfBounds,
          "zero width dispatchThreadsPerTile rejected");
    check(validate_tile_dispatch_threads(layout, 33u, 16u, 1u, &err) ==
              TileStatus::ThreadgroupOutOfBounds,
          "width > tile_width rejected");
    check(validate_tile_dispatch_threads(layout, 16u, 16u, 2u, &err) ==
              TileStatus::ThreadgroupOutOfBounds,
          "depth > 1 rejected");

    uint8_t stage[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES] = {};
    check(pack_tile_stage_table_imageblock(stage, layout, &err) == TileStatus::Ok,
          "pack_tile_stage_table_imageblock succeeded");
}

void test_tile_pm4_plan_emit_validate() {
    gm_native_gpu_profile_t prof{};
    check(gm_native_gpu_profile_from_geometry(&prof, 0x0C0000u, 2u, 32u),
          "gm_native_gpu_profile_from_geometry OK");
    TilePipelineDescriptor desc{};
    desc.tile_width = 16u;
    desc.tile_height = 16u;
    desc.raster_sample_count = 1u;
    desc.imageblock_bytes_per_sample = 16u;
    desc.code_va = 0x80000100ull;
    desc.wave_size = 32u;

    TilePipelinePlan plan{};
    std::string err;
    check(plan_tile_pipeline(&prof, desc, plan, &err) == TileStatus::Ok, "plan_tile_pipeline OK");

    uint32_t ib_buf[256] = {};
    gm_native_compute_ib_t ib{};
    gm_native_ib_init(&ib, ib_buf, 256u);
    gm_native_hazard_tracker_t hazard{};
    gm_native_hazard_init(&hazard, true);
    gm_native_compute_encoder_t enc{};
    check(gm_native_encoder_init(&enc, &ib, &hazard), "gm_native_encoder_init OK");
    TileDispatchRequest req{};
    req.fb_width = 64u;
    req.fb_height = 64u;
    req.fb_layers = 1u;
    req.threads_per_tile[0] = 16u;
    req.threads_per_tile[1] = 16u;
    req.threads_per_tile[2] = 1u;
    req.require_imageblock_barrier = true;

    TileDispatchResult res{};
    check(emit_tile_dispatch_pm4(&enc, plan, req, res, &err) == TileStatus::Ok,
          "emit_tile_dispatch_pm4 OK");
    check(res.tile_groups[0] == 4u && res.tile_groups[1] == 4u && res.tile_groups[2] == 1u,
          "64x64 / 16x16 = 4x4x1 tile groups");
    const TilePm4ValidationResult val = validate_tile_dispatch_pm4(ib_buf, ib.len_dw);
    check(val.valid && val.dispatch_direct_pkts == 1u,
          "emitted tile PM4 stream passes strict validator");

    req.partial_tg_requested = true;
    check(emit_tile_dispatch_pm4(&enc, plan, req, res, &err) == TileStatus::PartialTgForbidden,
          "PARTIAL_TG forbidden on tile dispatch");
}

} // namespace

int main() {
    test_decision4_gate();
    test_imageblock_and_dispatch_validation();
    test_tile_pm4_plan_emit_validate();
    std::printf("test_native_m3_tile: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
