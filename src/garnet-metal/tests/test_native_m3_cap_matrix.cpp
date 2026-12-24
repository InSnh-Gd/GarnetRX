/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_cap_matrix.cpp - Host ASan+UBSan+LSan truth-table regression
 * test for REL-003:
 *   - All 8 NativeCapabilityMatrix *_ready bits x Mac1/2, Common1..3,
 *     MacCatalyst1..2, Metal3 (5001), Metal4 (5002), Apple1..10 (1001..1010,
 *     always false), unknown enums (always false), and WindowServer isolation
 *     (Metal4 always false; GARNET_NATIVE_CAP_OVERRIDE ignored in WS).
 *   - All pure-native opt-in gates: default OFF, exact "1" only, WS always false.
 */
#include "native/gm_native_ai_wmma.h"
#include "native/gm_native_binary_archive_pure.h"
#include "native/gm_native_counter_pure.h"
#include "native/gm_native_dynlib_pure.h"
#include "native/gm_native_io_queue_pure.h"
#include "native/gm_native_mem.h"
#include "native/gm_native_mesh_gang_pure.h"
#include "native/gm_native_mesh_stage_a_pure.h"
#include "native/gm_native_mesh_tess.h"
#include "native/gm_native_mtl_state.h"
#include "native/gm_native_rt_accel_pure.h"
#include "native/gm_native_rt_cm_pure.h"
#include "native/gm_native_tile.h"
#include "native/gm_native_vft_pure.h"

#include <cstdio>
#include <cstdlib>

using namespace gm::native;
using namespace gm::native::mtl;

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

void set_bit(NativeCapabilityMatrix &m, int bit, bool v) {
    switch (bit) {
    case 0: m.compute_ready = v; break;
    case 1: m.render_ready = v; break;
    case 2: m.tiled_blit_ready = v; break;
    case 3: m.sparse_heap_ready = v; break;
    case 4: m.mesh_tess_ready = v; break;
    case 5: m.rt_ready = v; break;
    case 6: m.fx_ready = v; break;
    case 7: m.wmma_ready = v; break;
    default: break;
    }
}

void test_family_truth_table() {
    /* Exhaustively test all 2^8 = 256 readiness masks x both WS states. */
    const int64_t kMacCommon[] = {2001, 2002, 3001, 3002, 3003, 4001, 4002};
    for (int ws = 0; ws <= 1; ++ws) {
        for (int mask = 0; mask < 256; ++mask) {
            NativeCapabilityMatrix caps{};
            caps.is_window_server = (ws != 0);
            for (int b = 0; b < 8; ++b) {
                set_bit(caps, b, (mask & (1 << b)) != 0);
            }
            const bool want_mac2 = (mask & 0x0Fu) == 0x0Fu;
            const bool want_metal3 = (mask & 0x3Fu) == 0x3Fu;
            const bool want_metal4 = !caps.is_window_server && (mask == 0xFF);

            for (int64_t fam : kMacCommon) {
                check(eval_supports_gpu_family(fam, caps, nullptr) == want_mac2,
                      "Mac/Common family mismatch");
            }
            check(eval_supports_gpu_family(5001, caps, nullptr) == want_metal3,
                  "Metal3 family mismatch");
            check(eval_supports_gpu_family(5002, caps, nullptr) == want_metal4,
                  "Metal4 family mismatch");

            /* Apple1..10 ALWAYS false regardless of readiness or override. */
            for (int64_t apple = 1001; apple <= 1010; ++apple) {
                check(!eval_supports_gpu_family(apple, caps, nullptr), "Apple family must be false");
                check(!eval_supports_gpu_family(apple, caps, "1"),
                      "Apple family must stay false even under override");
            }
            check(!eval_supports_gpu_family(9999, caps, "1"), "unknown family must be false");
            check(!eval_supports_gpu_family(0, caps, "1"), "family 0 must be false");
        }
    }

    /* Override enables known families on non-WS, NEVER in WindowServer. */
    NativeCapabilityMatrix empty{};
    check(eval_supports_gpu_family(2002, empty, "1"), "non-WS override enables Mac2");
    check(eval_supports_gpu_family(5001, empty, "1"), "non-WS override enables Metal3");
    check(eval_supports_gpu_family(5002, empty, "1"), "non-WS override enables Metal4");
    check(!eval_supports_gpu_family(2002, empty, "true"), "override requires exact '1'");
    check(!eval_supports_gpu_family(2002, empty, "1 "), "override rejects trailing space");

    NativeCapabilityMatrix ws_empty{};
    ws_empty.is_window_server = true;
    check(!eval_supports_gpu_family(2002, ws_empty, "1"), "WS ignores override on Mac2");
    check(!eval_supports_gpu_family(5001, ws_empty, "1"), "WS ignores override on Metal3");
    check(!eval_supports_gpu_family(5002, ws_empty, "1"), "WS forbids Metal4 even under override");
}

void test_opt_in_gates() {
    auto verify_default_on_gate = [](auto fn, const char *env_name, const char *name) {
        if (!std::getenv(env_name)) {
            if (!fn(nullptr)) { std::fprintf(stderr, "[FAIL] %s nullptr\n", name); ++g_fail; } else ++g_pass;
        }
        if (!fn("")) { std::fprintf(stderr, "[FAIL] %s empty\n", name); ++g_fail; } else ++g_pass;
        if (fn("0")) { std::fprintf(stderr, "[FAIL] %s 0\n", name); ++g_fail; } else ++g_pass;
        if (!fn("1")) { std::fprintf(stderr, "[FAIL] %s 1\n", name); ++g_fail; } else ++g_pass;
    };

    /* Default-ON gates with =0 kill-switch. */
    static_assert(ws_feature_allowed(WsFeature::Tessellation) && ws_feature_allowed(WsFeature::Mesh) &&
                  ws_feature_allowed(WsFeature::MeshObject) && ws_feature_allowed(WsFeature::Tile) &&
                  ws_feature_allowed(WsFeature::VisibleFunctionTables) &&
                  ws_feature_allowed(WsFeature::DynamicLibraries) &&
                  ws_feature_allowed(WsFeature::BinaryArchives) &&
                  ws_feature_allowed(WsFeature::HostImport) && ws_feature_allowed(WsFeature::DiskCache),
                  "features a client asks for stay available in WindowServer");
    static_assert(!ws_feature_allowed(WsFeature::AsyncRender) && !ws_feature_allowed(WsFeature::CommitHold) &&
                  !ws_feature_allowed(WsFeature::IoSurfaceZeroCopy),
                  "display ordering hazards stay off until verified");
    static_assert(!ws_refuses(false, WsFeature::AsyncRender), "apps are never affected");
    verify_default_on_gate([](const char *e) { return dynlib::native_dynlib_ready(false, e); }, "GARNET_NATIVE_DYNLIB", "dynlib");
    check(dynlib::native_dynlib_ready(true, nullptr), "dynlib WS on");
    check(!dynlib::native_dynlib_ready(true, "0"), "dynlib WS =0");

    verify_default_on_gate([](const char *e) { return vft::native_vft_ready(false, e); }, "GARNET_NATIVE_VFT", "vft");
    check(vft::native_vft_ready(true, nullptr), "vft WS on");
    check(!vft::native_vft_ready(true, "0"), "vft WS =0");

    verify_default_on_gate([](const char *e) { return mesh::native_mesh_object_ready(false, nullptr, e); }, "GARNET_NATIVE_MESH_OBJECT", "mesh_object");
    check(mesh::native_mesh_object_ready(true, nullptr, "1"), "mesh_object WS on");
    check(!mesh::native_mesh_object_ready(false, "0", "1"), "mesh_object requires mesh base");

    check(!rt::native_rt_curves_ready(false, nullptr, true) && !rt::native_rt_curves_ready(false, "", true) &&
          !rt::native_rt_curves_ready(false, "0", true) && rt::native_rt_curves_ready(false, "1", true), "rt_curves is opt-in");
    check(!rt::native_rt_curves_ready(true, "1", true), "rt_curves WS always false");
    check(!rt::native_rt_curves_ready(false, "1", false), "rt_curves requires rt base");

    check(!rt::native_rt_motion_ready(false, nullptr, true) && !rt::native_rt_motion_ready(false, "", true) &&
          !rt::native_rt_motion_ready(false, "0", true) && rt::native_rt_motion_ready(false, "1", true), "rt_motion is opt-in");
    check(!rt::native_rt_motion_ready(true, "1", true), "rt_motion WS always false");
    check(!rt::native_rt_motion_ready(false, "1", false), "rt_motion requires rt base");

    verify_default_on_gate([](const char *e) { return native_tile_ready(false, e); }, "GARNET_NATIVE_TILE", "tile");
    check(native_tile_ready(true, nullptr) && !native_tile_ready(true, "0"), "tile WS on, =0 off");

    verify_default_on_gate([](const char *e) { return native_tess_ready(false, e); }, "GARNET_NATIVE_TESS", "tess");
    check(native_tess_ready(true, nullptr) && !native_tess_ready(true, "0"), "tess WS on, =0 off");

    verify_default_on_gate([](const char *e) { return native_host_import_ready(false, e); }, "GARNET_NATIVE_HOST_IMPORT", "host_import");
    check(native_host_import_ready(true, nullptr) && !native_host_import_ready(true, "0"), "host_import WS on, =0 off");

    /* Default-ON kill-switch gates (off only on "0" or WS where applicable). */
    check(native_ai_wmma_enabled(false, nullptr), "ai_wmma default ON non-WS");
    check(!native_ai_wmma_enabled(false, "0"), "ai_wmma kill-switch=0");
    check(!native_ai_wmma_enabled(true, nullptr), "ai_wmma WS always false");
    check(ba::native_binary_archive_enabled(nullptr), "binary_archive default ON");
    check(!ba::native_binary_archive_enabled("0"), "binary_archive kill-switch=0");
    check(gm::native::native_counters_enabled(nullptr), "counters default ON");
    check(!gm::native::native_counters_enabled("0"), "counters kill-switch=0");
    check(io::native_io_queue_enabled(nullptr), "io_queue default ON");
    check(!io::native_io_queue_enabled("0"), "io_queue kill-switch=0");
    check(rt::native_rt_enabled(nullptr), "rt default ON");
    check(!rt::native_rt_enabled("0"), "rt kill-switch=0");
    check(mesh::native_mesh_enabled(nullptr), "mesh default ON");
    check(!mesh::native_mesh_enabled("0"), "mesh kill-switch=0");
}

} // namespace

int main() {
    test_family_truth_table();
    test_opt_in_gates();
    std::printf("test_native_m3_cap_matrix: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
