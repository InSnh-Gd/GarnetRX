// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for user-client open admission, route/role selector
// policy, WindowServer/app privilege separation, video helper isolation, and
// the complete 'GRNT' selector 0..45 wire-ABI dispatch contract.

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#define GARNET_NATIVE_WIRE_SPEC_ONLY 1
#include "GarnetNativeABI.h"
#include "GarnetNativeClient.hpp"
#include "amd/garnet_submit_pure.h"
#include "amd/native_metal_pure.h"
#include "amd/native_open_policy_pure.h"

namespace {

using namespace rdna4native::policy;
using namespace garnet::native_abi;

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

std::string slurp_file(const std::string &path) {
    std::ifstream in(path);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void test_open_and_selector_policy(Suite &s) {
    // Open admission for root, WindowServer (uid 88), and applications (uid >= 501)
    s.check(open_decision(true, 0u, false, true).admit, "root always admitted");
    s.check(open_decision(false, kWindowServerUid, true, false).reason == kReasonWindowServer,
            "WS admitted when enabled and not already open");
    s.check(!open_decision(false, kWindowServerUid, false, false).admit &&
            open_decision(false, kWindowServerUid, false, false).reason == kReasonWsArgOff,
            "WS refused when boot-arg disabled");
    s.check(!open_decision(false, kWindowServerUid, true, true).admit &&
            open_decision(false, kWindowServerUid, true, true).reason == kReasonWsAlreadyOpen,
            "duplicate WS open refused");

    const auto base_app = open_decision(false, 501u, true, false);
    s.check(!base_app.admit && base_app.reason == kReasonNotPrivileged, "unprivileged app needs refinement");
    s.check(app_refine(base_app, 501u, true, true).admit &&
            app_refine(base_app, 501u, true, true).reason == kReasonApp, "allowed uid>=501 app admitted");
    s.check(!app_refine(base_app, 501u, true, false).admit &&
            app_refine(base_app, 501u, true, false).reason == kReasonAppNotAllowed, "policy-denied app refused");
    s.check(!app_refine(base_app, 500u, true, true).admit, "system uid < 501 not promoted as app");

    // Provider route binding
    s.check(start_provider_ok(kRouteBringup, true, false) && !start_provider_ok(kRouteBringup, false, true),
            "bringup route requires GarnetDriver owner");
    s.check(start_provider_ok(kRouteAccelerator, false, true) && !start_provider_ok(kRouteAccelerator, true, false),
            "accelerator route requires GarnetAccel provider");

    // Selector isolation: apps cannot call bringup/display/reg-read selectors on accelerator route
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_QUERYINFO, false),
            "app allowed QueryInfo");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_SUBMIT, false),
            "app allowed CS submit");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BUFFER_COPY_APP, false),
            "app allowed buffer copy alias");
    s.check(!selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_READREGS, false),
            "app blocked from ReadRegs");
    s.check(!selector_permitted(kRouteAccelerator, false, true, 9u, false),
            "app blocked from retired scanout slot 9");

    // ABI 2.0 SDMA, IOSurface shadow, and timeline selectors for Admin, WS, and apps
    for (uint32_t sel = RDNA4N_SEL_SDMA_RING_ALLOC; sel <= RDNA4N_SEL_SUBMIT_TIMELINE; ++sel) {
        s.check(selector_permitted(kRouteBringup, true, false, sel, false),
                "admin allowed ABI 2.0 selector on bringup route");
        s.check(selector_permitted(kRouteBringup, false, false, sel, false),
                "WS allowed ABI 2.0 selector on bringup route");
        s.check(selector_permitted(kRouteAccelerator, false, true, sel, false),
                "app allowed ABI 2.0 selector on accelerator route");
    }
    // MES 12.1 UMQ selectors: allowed for Admin and regular Apps (both routes); strictly denied for WindowServer and VideoHelpers
    for (uint32_t sel = RDNA4N_SEL_UMQ_CREATE; sel <= RDNA4N_SEL_UMQ_DESTROY; ++sel) {
        s.check(selector_permitted(kRouteBringup, true, false, sel, false),
                "admin allowed MES UMQ selector on bringup route");
        s.check(!selector_permitted(kRouteBringup, false, false, sel, false),
                "WindowServer strictly denied MES UMQ selector on bringup route");
        s.check(selector_permitted(kRouteBringup, false, true, sel, false),
                "app allowed MES UMQ selector on bringup route");
        s.check(!selector_permitted(kRouteBringup, false, true, sel, true),
                "video helper blocked from MES UMQ on bringup route");
        s.check(selector_permitted(kRouteAccelerator, false, true, sel, false),
                "app allowed MES UMQ selector on accelerator route");
        s.check(!selector_permitted(kRouteAccelerator, false, true, sel, true),
                "video helper blocked from MES UMQ creation/destruction");
    }
    s.check(!selector_permitted(kRouteBringup, false, true, RDNA4N_SEL_READREGS, false) &&
            !selector_permitted(kRouteBringup, false, true, 9u, false) &&
            !selector_permitted(kRouteBringup, false, true, RDNA4N_SEL_TRACE_CTRL, false),
            "app on bringup route remains blocked from privileged/display/trace selectors");
    s.check(selector_permitted(kRouteBringup, false, false, RDNA4N_SEL_READREGS, false),
            "WS allowed ReadRegs on bringup route");
    s.check(!selector_permitted(kRouteBringup, false, false, RDNA4N_SEL_DAL_STEP, false),
            "WS blocked from DAL_STEP");

    // Video helper processes are restricted from display-sync/buffer-copy, while allowed
    // zero-trust multi-consumer IOSurface shadow and timeline syncobj selectors
    s.check(video_helper_name("VTDecoderXPCService") && video_helper_name("GarnetVideoDecoder") &&
            video_helper_name("replayd") && !video_helper_name("WindowServer"),
            "video helper process matching");
    s.check(!selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BUFFER_COPY_APP, true),
            "video helper blocked from buffer copy");
    s.check(!selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_READREGS, true),
            "video helper blocked from ReadRegs");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_IOSURF_SHADOW_BIND, true) &&
            selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_IOSURF_SHADOW_SEED, true),
            "video helper allowed zero-trust IOSurface shadow bind/seed");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_TIMELINE_CREATE, true) &&
            selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_SUBMIT_TIMELINE, true),
            "video helper allowed timeline syncobj selectors");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_BO_IMPORT_HOST_APP, true),
            "video helper allowed host import");
    s.check(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_SDMA_QUERY, true),
            "video helper allowed SDMA query");

    // ABI 2.1 trace ring selectors (57..58): admin-only on kRouteBringup.
    s.check(selector_permitted(kRouteBringup, true, false, RDNA4N_SEL_TRACE_CTRL, false) &&
            selector_permitted(kRouteBringup, true, false, RDNA4N_SEL_TRACE_READ, false),
            "admin on kRouteBringup allowed TRACE_CTRL and TRACE_READ");
    s.check(!selector_permitted(kRouteBringup, false, false, RDNA4N_SEL_TRACE_CTRL, false) &&
            !selector_permitted(kRouteBringup, false, false, RDNA4N_SEL_TRACE_READ, false) &&
            !selector_permitted(kRouteAccelerator, true, false, RDNA4N_SEL_TRACE_CTRL, false) &&
            !selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_TRACE_CTRL, false) &&
            !selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_TRACE_READ, true),
            "WS, accelerator route, apps, and video helpers blocked from TRACE_CTRL/TRACE_READ");

    // Canonical selector aliasing
    s.check(canonical_app_selector(RDNA4N_SEL_BOCREATE_APP) == RDNA4N_SEL_BOCREATE &&
            canonical_app_selector(RDNA4N_SEL_BO_IMPORT_HOST_APP) == RDNA4N_SEL_BO_IMPORT_HOST &&
            canonical_app_selector(RDNA4N_SEL_BUFFER_COPY_APP) == RDNA4N_SEL_BUFFER_COPY,
            "APP selector aliases canonicalize cleanly");

    // Host-import caller task ownership guard
    int task_a = 1, task_b = 2;
    s.check(import_caller_ok(&task_a, &task_a) && !import_caller_ok(&task_a, &task_b) &&
            !import_caller_ok(nullptr, &task_a), "import_caller_ok enforces exact task match");
}

void test_selector_wire_contract_0_to_58(Suite &s) {
    // Every slot 0..62 must self-identify its exact selector index.
    for (uint32_t i = 0u; i < RDNA4N_SEL_COUNT_MAX; ++i) {
        s.check(kSelectorWireTable[i].selector == i, "wire table index matches selector number");
    }

    // 0: HELLO (2 scalar in, 4 scalar out, no structs)
    s.check(selector_wire_args_ok(RDNA4N_SEL_HELLO, 2u, 4u, 0u, 0u, false, false),
            "sel 0 HELLO exact (2,4,0,0)");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_HELLO, 2u, 3u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_HELLO, 2u, 4u, 8u, 0u, true, false),
            "sel 0 HELLO rejects mismatched shape");

    // 1: QUERYINFO (0 scalar in, 0 or 8 scalar out, 0 struct in, 192 B struct out)
    s.check(selector_wire_args_ok(RDNA4N_SEL_QUERYINFO, 0u, 0u, 0u, sizeof(rdna4n_info), false, true) &&
            selector_wire_args_ok(RDNA4N_SEL_QUERYINFO, 0u, RDNA4N_CHIP_INFO_WORDS, 0u, sizeof(rdna4n_info), false, true),
            "sel 1 QUERYINFO accepts 0 or 8 scalar out with 192 B rdna4n_info");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_QUERYINFO, 0u, 4u, 0u, sizeof(rdna4n_info), false, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_QUERYINFO, 0u, 0u, 0u, sizeof(rdna4n_info) - 4u, false, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_QUERYINFO, 0u, RDNA4N_CHIP_INFO_WORDS, 0u, sizeof(rdna4n_info), false, true, false),
            "sel 1 QUERYINFO rejects bad scalarOutCount, short structOut, or null scalarOutput");

    // 2: READREGS (3 scalar in, 0 scalar out, 0 struct in, si[1]*4 struct out for 1..16)
    s.check(selector_wire_args_ok(RDNA4N_SEL_READREGS, 3u, 0u, 0u, 4u, false, true, false, 1ull) &&
            selector_wire_args_ok(RDNA4N_SEL_READREGS, 3u, 0u, 0u, 64u, false, true, false, 16ull),
            "sel 2 READREGS accepts 1..16 dwords via structureOutput");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_READREGS, 2u, 4u, 0u, 0u, false, false, true, 1ull) &&
            !selector_wire_args_ok(RDNA4N_SEL_READREGS, 3u, 0u, 0u, 0u, false, false, false, 0ull) &&
            !selector_wire_args_ok(RDNA4N_SEL_READREGS, 3u, 0u, 0u, 68u, false, true, false, 17ull) &&
            !selector_wire_args_ok(RDNA4N_SEL_READREGS, 3u, 0u, 0u, 8u, false, true, false, 1ull),
            "sel 2 READREGS rejects legacy scalar output or mismatched count*4");

    // 3 & 30: BOCREATE / BOCREATE_APP (0, 4, 32, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_BOCREATE, 0u, 4u, sizeof(rdna4n_gem_create_in), 0u, true, false) &&
            selector_wire_args_ok(RDNA4N_SEL_BOCREATE_APP, 0u, 4u, sizeof(rdna4n_gem_create_in), 0u, true, false) &&
            kSelectorWireTable[RDNA4N_SEL_BOCREATE_APP].canonical == RDNA4N_SEL_BOCREATE,
            "sel 3/30 BOCREATE exact (0,4,32,0)");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_BOCREATE, 0u, 3u, sizeof(rdna4n_gem_create_in), 0u, true, false),
            "sel 3 BOCREATE rejects wrong scalarOut");

    // 4: BOFREE (1, 0, 0, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_BOFREE, 1u, 0u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_BOFREE, 2u, 0u, 0u, 0u, false, false),
            "sel 4 BOFREE exact (1,0,0,0)");

    // 5: GEMVA (0, 0, 64, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_GEMVA, 0u, 0u, sizeof(rdna4n_gem_va), 0u, true, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_GEMVA, 0u, 0u, sizeof(rdna4n_gem_va) - 8u, 0u, true, false),
            "sel 5 GEMVA exact (0,0,64,0)");

    // 6: CTX (0, 0, 16, 16) — critical regression check!
    s.check(selector_wire_args_ok(RDNA4N_SEL_CTX, 0u, 0u, sizeof(rdna4n_ctx), sizeof(rdna4n_ctx), true, true),
            "sel 6 CTX exact (0,0,16,16) structureOutput");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_CTX, 0u, 1u, sizeof(rdna4n_ctx), 0u, true, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_CTX, 0u, 0u, sizeof(rdna4n_ctx), 0u, true, false),
            "sel 6 CTX rejects scalarOutput-only regression shape");

    // 7: SUBMIT (0, 1, 64..2080, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_SUBMIT, 0u, 1u, kSubmitStructInMin, 0u, true, false) &&
            selector_wire_args_ok(RDNA4N_SEL_SUBMIT, 0u, 1u, kSubmitStructInMax, 0u, true, false),
            "sel 7 SUBMIT exact (0,1,64..2080,0)");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_SUBMIT, 0u, 1u, sizeof(rdna4n_cs_in), 0u, true, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_SUBMIT, 0u, 1u, kSubmitStructInMax + 32u, 0u, true, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_SUBMIT, 0u, 2u, kSubmitStructInMin, 0u, true, false),
            "sel 7 SUBMIT rejects 0-IB, >64-IB, or extra scalarOut");

    // 8: WAITSEQ (3, 3, 0, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_WAITSEQ, 3u, 3u, 0u, 0u, false, false),
            "sel 8 WAITSEQ exact (3,3,0,0)");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_WAITSEQ, 2u, 1u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_WAITSEQ, 3u, 4u, 0u, 0u, false, false),
            "sel 8 WAITSEQ rejects mismatched scalar counts");

    // 9..14: Retired scanout selector slots are tombstoned (defined==false, active==false, fail-closed Unsupported)
    for (uint32_t sel = 9u; sel <= 14u; ++sel) {
        s.check(!kSelectorWireTable[sel].defined &&
                !kSelectorWireTable[sel].active &&
                selector_is_retired_unsupported(sel) &&
                selector_permitted(kRouteBringup, false, false, sel, false) &&
                !selector_wire_args_ok(sel, 0u, 0u, 0u, 0u, false, false),
                "sel 9..14 retired scanout slots tombstoned and rejected fail-closed (kIOReturnUnsupported for WS)");
    }

    // 15..20: Retired DAL/mode/nub slots retain exact ABI shapes and active==false
    s.check(!kSelectorWireTable[RDNA4N_SEL_DAL_STEP].active &&
            selector_wire_args_ok(RDNA4N_SEL_DAL_STEP, 2u, 0u, 0u, sizeof(rdna4n_dal_result), false, true) &&
            !kSelectorWireTable[RDNA4N_SEL_MODE_TRIAL].active &&
            selector_wire_args_ok(RDNA4N_SEL_MODE_TRIAL, 3u, 0u, 0u, sizeof(rdna4n_mode_result), false, true) &&
            !kSelectorWireTable[RDNA4N_SEL_MODE_HOLD].active &&
            selector_wire_args_ok(RDNA4N_SEL_MODE_HOLD, 2u, 0u, 0u, sizeof(rdna4n_mode_result), false, true) &&
            !kSelectorWireTable[RDNA4N_SEL_MODE_RELEASE].active &&
            selector_wire_args_ok(RDNA4N_SEL_MODE_RELEASE, 1u, 0u, 0u, sizeof(rdna4n_mode_result), false, true) &&
            !kSelectorWireTable[RDNA4N_SEL_METAL_NUB_PUBLISH].active &&
            !kSelectorWireTable[RDNA4N_SEL_METAL_NUB_WITHDRAW].active,
            "sel 15..20 retired DAL/mode/nub specs match ABI sizes and are inactive");

    // 21 & 31: BO_IMPORT_HOST / BO_IMPORT_HOST_APP (4, 4, 0, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_BO_IMPORT_HOST, 4u, 4u, 0u, 0u, false, false) &&
            selector_wire_args_ok(RDNA4N_SEL_BO_IMPORT_HOST_APP, 4u, 4u, 0u, 0u, false, false) &&
            kSelectorWireTable[RDNA4N_SEL_BO_IMPORT_HOST_APP].canonical == RDNA4N_SEL_BO_IMPORT_HOST,
            "sel 21/31 BO_IMPORT_HOST exact (4,4,0,0)");

    // 22..26: Retired secondary scanout selector slots are tombstoned (defined==false, active==false, fail-closed Unsupported)
    for (uint32_t sel = 22u; sel <= 26u; ++sel) {
        s.check(!kSelectorWireTable[sel].defined &&
                !kSelectorWireTable[sel].active &&
                selector_is_retired_unsupported(sel) &&
                selector_permitted(kRouteBringup, false, false, sel, false) &&
                !selector_wire_args_ok(sel, 0u, 0u, 0u, 0u, false, false),
                "sel 22..26 retired secondary scanout slots tombstoned and rejected fail-closed (kIOReturnUnsupported for WS)");
    }

    // 27, 28, 39: BUFFER_COPY / BUFFER_FILL / BUFFER_COPY_APP (0, 1, 48, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_BUFFER_COPY, 0u, 1u, sizeof(rdna4n_buffer_op), 0u, true, false) &&
            selector_wire_args_ok(RDNA4N_SEL_BUFFER_FILL, 0u, 1u, sizeof(rdna4n_buffer_op), 0u, true, false) &&
            selector_wire_args_ok(RDNA4N_SEL_BUFFER_COPY_APP, 0u, 1u, sizeof(rdna4n_buffer_op), 0u, true, false) &&
            kSelectorWireTable[RDNA4N_SEL_BUFFER_COPY_APP].canonical == RDNA4N_SEL_BUFFER_COPY,
            "sel 27/28/39 BUFFER_OP exact (0,1,48,0)");
    s.check(!selector_wire_args_ok(RDNA4N_SEL_BUFFER_COPY, 0u, 2u, sizeof(rdna4n_buffer_op), 0u, true, false),
            "sel 27 BUFFER_COPY rejects soc=2 regression");

    // 29: QUERY_VIDEO (0, 0, 0, 64)
    s.check(selector_wire_args_ok(RDNA4N_SEL_QUERY_VIDEO, 0u, 0u, 0u, sizeof(rdna4n_video_info), false, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_QUERY_VIDEO, 0u, 0u, 0u, 32u, false, true),
            "sel 29 QUERY_VIDEO exact (0,0,0,64)");

    // 32: QUERY_TIMESTAMP (0, 1, 0, 0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_QUERY_TIMESTAMP, 0u, 1u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_QUERY_TIMESTAMP, 0u, 4u, 0u, 0u, false, false),
            "sel 32 QUERY_TIMESTAMP exact (0,1,0,0) and rejects soc=4 regression");

    // 33..38: Unassigned selector gap rejected
    for (uint32_t sel = 33u; sel <= 38u; ++sel) {
        s.check(!kSelectorWireTable[sel].defined &&
                !selector_wire_args_ok(sel, 0u, 0u, 0u, 0u, false, false),
                "unassigned selector 33..38 rejected");
    }

    // 40..43: Async SDMA transfer ring selectors (ABI 1.17)
    s.check(selector_wire_args_ok(RDNA4N_SEL_SDMA_RING_ALLOC, 0u, 0u,
                                  sizeof(rdna4n_sdma_ring_alloc_in), sizeof(rdna4n_sdma_ring_alloc_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_SDMA_RING_ALLOC, 0u, 0u, 16u, sizeof(rdna4n_sdma_ring_alloc_out), true, true),
            "sel 40 SDMA_RING_ALLOC exact (0,0,32,64)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_SDMA_RING_FREE, 1u, 0u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_SDMA_RING_FREE, 0u, 0u, 0u, 0u, false, false),
            "sel 41 SDMA_RING_FREE exact (1,0,0,0)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_SDMA_SUBMIT, 0u, 0u,
                                  kSdmaSubmitStructInMin, sizeof(rdna4n_sdma_submit_out), true, true) &&
            selector_wire_args_ok(RDNA4N_SEL_SDMA_SUBMIT, 0u, 0u,
                                  kSdmaSubmitStructInMax, sizeof(rdna4n_sdma_submit_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_SDMA_SUBMIT, 0u, 0u,
                                   sizeof(rdna4n_sdma_submit_in), sizeof(rdna4n_sdma_submit_out), true, true),
            "sel 42 SDMA_SUBMIT exact (0,0,160..2176,32)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_SDMA_QUERY, 0u, 0u, 0u, sizeof(rdna4n_sdma_query_out), false, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_SDMA_QUERY, 0u, 1u, 0u, sizeof(rdna4n_sdma_query_out), false, true),
            "sel 43 SDMA_QUERY exact (0,0,0,32)");

    // 44..45: Retired IOSurface shadow slots stay reserved in the ABI wire table (never
    // renumbering selectors 46..60) and return kIOReturnUnsupported in externalMethod().
    static_assert(RDNA4N_SEL_IOSURF_SHADOW_BIND == 44, "slot 44 must remain reserved");
    static_assert(RDNA4N_SEL_IOSURF_SHADOW_SEED == 45, "slot 45 must remain reserved");
    static_assert(RDNA4N_SEL_TIMELINE_CREATE == 46, "slot 46 must not shift");
    static_assert(RDNA4N_SEL_IOACCEL_RES_IMPORT == 59, "slot 59 must not shift");
    static_assert(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE == 60, "slot 60 must not shift");
    s.check(kSelectorWireTable[RDNA4N_SEL_IOSURF_SHADOW_BIND].defined &&
            !kSelectorWireTable[RDNA4N_SEL_IOSURF_SHADOW_BIND].active &&
            kSelectorWireTable[RDNA4N_SEL_IOSURF_SHADOW_BIND].canonical == 44u &&
            selector_is_retired_unsupported(RDNA4N_SEL_IOSURF_SHADOW_BIND) &&
            kSelectorWireTable[RDNA4N_SEL_IOSURF_SHADOW_SEED].defined &&
            !kSelectorWireTable[RDNA4N_SEL_IOSURF_SHADOW_SEED].active &&
            kSelectorWireTable[RDNA4N_SEL_IOSURF_SHADOW_SEED].canonical == 45u &&
            selector_is_retired_unsupported(RDNA4N_SEL_IOSURF_SHADOW_SEED) &&
            !selector_is_retired_unsupported(RDNA4N_SEL_TIMELINE_CREATE) &&
            !selector_is_retired_unsupported(RDNA4N_SEL_IOACCEL_RES_IMPORT) &&
            !selector_is_retired_unsupported(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE),
            "sel 44..45 stay reserved/retired (returning kIOReturnUnsupported) without shifting 46..60");
    s.check(selector_wire_args_ok(RDNA4N_SEL_IOSURF_SHADOW_BIND, 0u, 0u,
                                  sizeof(rdna4n_iosurf_shadow_bind_in), kShadowBindOutV1Bytes, true, true) &&
            selector_wire_args_ok(RDNA4N_SEL_IOSURF_SHADOW_BIND, 0u, 0u,
                                  sizeof(rdna4n_iosurf_shadow_bind_in), sizeof(rdna4n_iosurf_shadow_bind_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_IOSURF_SHADOW_BIND, 0u, 0u, 24u, sizeof(rdna4n_iosurf_shadow_bind_out), true, true),
            "sel 44 reserved wire-spec stays well-formed");
    s.check(selector_wire_args_ok(RDNA4N_SEL_IOSURF_SHADOW_SEED, 0u, 0u,
                                  sizeof(rdna4n_iosurf_shadow_seed_in), sizeof(rdna4n_iosurf_shadow_seed_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_IOSURF_SHADOW_SEED, 0u, 0u, sizeof(rdna4n_iosurf_shadow_seed_in), 24u, true, true),
            "sel 45 reserved wire-spec stays well-formed");

    // 46..54: In-kernel 64-bit timeline syncobj & software dependency queue selectors (ABI 2.0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_CREATE, 0u, 0u,
                                  sizeof(rdna4n_timeline_create_in), sizeof(rdna4n_timeline_create_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_CREATE, 0u, 0u, 8u, sizeof(rdna4n_timeline_create_out), true, true),
            "sel 46 TIMELINE_CREATE exact (0,0,16,16)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_DESTROY, 1u, 0u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_DESTROY, 0u, 0u, 0u, 0u, false, false),
            "sel 47 TIMELINE_DESTROY exact (1,0,0,0)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_QUERY, 1u, 2u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_QUERY, 1u, 1u, 0u, 0u, false, false),
            "sel 48 TIMELINE_QUERY exact (1,2,0,0)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_SIGNAL, 2u, 1u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_SIGNAL, 2u, 0u, 0u, 0u, false, false),
            "sel 49 TIMELINE_SIGNAL exact (2,1,0,0)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_WAIT, 0u, 0u,
                                  sizeof(rdna4n_timeline_wait_in), sizeof(rdna4n_timeline_wait_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_WAIT, 0u, 0u, 16u, sizeof(rdna4n_timeline_wait_out), true, true),
            "sel 50 TIMELINE_WAIT exact (0,0,32,24)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_WAIT_ASYNC, 3u, 1u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_WAIT_ASYNC, 2u, 1u, 0u, 0u, false, false),
            "sel 51 TIMELINE_WAIT_ASYNC exact (3,1,0,0)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TIMELINE_EXPORT, 1u, 1u, 0u, 0u, false, false) &&
            selector_wire_args_ok(RDNA4N_SEL_TIMELINE_IMPORT, 1u, 2u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_TIMELINE_IMPORT, 1u, 1u, 0u, 0u, false, false),
            "sel 52..53 TIMELINE_EXPORT(1,1,0,0) / IMPORT(1,2,0,0) exact");
    s.check(selector_wire_args_ok(RDNA4N_SEL_SUBMIT_TIMELINE, 0u, 0u,
                                  kTimelineSubmitStructInMin, sizeof(rdna4n_cs_timeline_out), true, true) &&
            selector_wire_args_ok(RDNA4N_SEL_SUBMIT_TIMELINE, 0u, 0u,
                                  kTimelineSubmitStructInMax, sizeof(rdna4n_cs_timeline_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_SUBMIT_TIMELINE, 0u, 0u,
                                   sizeof(rdna4n_cs_timeline_in), sizeof(rdna4n_cs_timeline_out), true, true),
            "sel 54 SUBMIT_TIMELINE exact (0,0,min..max,32)");

    // 55..56: MES 12.1 User-Mode Queue (UMQ) exclusive BAR2 doorbell selectors (ABI 2.0)
    s.check(selector_wire_args_ok(RDNA4N_SEL_UMQ_CREATE, 0u, 0u,
                                  sizeof(rdna4n_umq_create_in), sizeof(rdna4n_umq_create_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_UMQ_CREATE, 0u, 0u, 16u, sizeof(rdna4n_umq_create_out), true, true),
            "sel 55 UMQ_CREATE exact (0,0,56,40)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_UMQ_DESTROY, 1u, 0u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(RDNA4N_SEL_UMQ_DESTROY, 0u, 0u, 0u, 0u, false, false),
            "sel 56 UMQ_DESTROY exact (1,0,0,0)");

    // 57..58: Admin-only GPU timeline trace ring selectors (ABI 2.1)
    s.check(selector_wire_args_ok(RDNA4N_SEL_TRACE_CTRL, 0u, 0u,
                                  sizeof(rdna4n_trace_ctrl_in), sizeof(rdna4n_trace_ctrl_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_TRACE_CTRL, 0u, 0u, 4u, sizeof(rdna4n_trace_ctrl_out), true, true),
            "sel 57 TRACE_CTRL exact (0,0,8,40)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_TRACE_READ, 0u, 0u,
                                  0u, sizeof(rdna4n_trace_read_out), false, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_TRACE_READ, 0u, 0u, 0u, 64u, false, true),
            "sel 58 TRACE_READ exact (0,0,0,4096)");

    // 59..60: IOAccelResource2 shared VRAM import & sync selectors (ABI 2.2)
    s.check(selector_wire_args_ok(RDNA4N_SEL_IOACCEL_RES_IMPORT, 0u, 0u,
                                  sizeof(rdna4n_ioaccel_res_import_in),
                                  sizeof(rdna4n_ioaccel_res_import_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_IOACCEL_RES_IMPORT, 0u, 0u,
                                   16u, sizeof(rdna4n_ioaccel_res_import_out), true, true),
            "sel 59 IOACCEL_RES_IMPORT exact (0,0,32,40)");
    s.check(selector_wire_args_ok(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, 0u, 0u,
                                  sizeof(rdna4n_ioaccel_res_sync_in),
                                  sizeof(rdna4n_ioaccel_res_sync_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, 0u, 0u,
                                   16u, sizeof(rdna4n_ioaccel_res_sync_out), true, true),
            "sel 60 IOACCEL_RES_SYNC_STATE exact (0,0,40,32)");

    // 61: Reserved unassigned gap for ABI 2.3 GEMVA_BATCH; 62: Protected IOSurface import (WS-only).
    s.check(!kSelectorWireTable[61u].defined && !kSelectorWireTable[61u].active &&
            selector_is_retired_unsupported(61u) &&
            !selector_wire_args_ok(61u, 0u, 0u, 0u, 0u, false, false),
            "slot 61 remains reserved/unassigned for GEMVA_BATCH");
    s.check(kSelectorWireTable[RDNA4N_SEL_PROTECTED_IOSURF_IMPORT].defined &&
            kSelectorWireTable[RDNA4N_SEL_PROTECTED_IOSURF_IMPORT].active &&
            !selector_is_retired_unsupported(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT) &&
            selector_wire_args_ok(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, 0u, 0u,
                                  sizeof(rdna4n_protected_iosurf_import_in),
                                  sizeof(rdna4n_protected_iosurf_import_out), true, true) &&
            !selector_wire_args_ok(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, 0u, 0u,
                                   16u, sizeof(rdna4n_protected_iosurf_import_out), true, true),
            "sel 62 PROTECTED_IOSURF_IMPORT exact (0,0,40,32)");

    // Bounds rejection >= 63 (RDNA4N_SEL_COUNT_MAX)
    s.check(!selector_wire_args_ok(RDNA4N_SEL_COUNT_MAX, 0u, 0u, 0u, 0u, false, false) &&
            !selector_wire_args_ok(0xFFFFFFFFu, 0u, 0u, 0u, 0u, false, false),
            "selectors >= 63 rejected");
}

void test_kernel_abi_source_pins(Suite &s, const std::string &root) {
    const std::string nc = slurp_file(root + "/src/garnet/src/GarnetNativeClient.cpp");
    const std::string vm = slurp_file(root + "/src/garnet/src/amd/garnet_session_vm.cpp");
    const std::string gfx = slurp_file(root + "/src/garnet/src/amd/garnet_ring_gfx.cpp");
    const std::string vram = slurp_file(root + "/src/garnet/src/amd/garnet_vram_alloc.cpp");

    s.check(!nc.empty() && !vm.empty() && !gfx.empty() && !vram.empty(),
            "kernel client and native engine sources readable");
    s.check(nc.find("selector_wire_args_ok(") != std::string::npos,
            "GarnetNativeClient.cpp enforces declarative selector_wire_args_ok table");
    {
        const size_t retPos = nc.find("selector_is_retired_unsupported(rawSelector)");
        const size_t wirePos = nc.find("selector_wire_args_ok(");
        s.check(retPos != std::string::npos && wirePos != std::string::npos && retPos < wirePos,
                "GarnetNativeClient.cpp rejects retired selectors (9..14, 22..26, 44..45) with kIOReturnUnsupported BEFORE payload wire checks");
    }
    s.check(nc.find("rawSelector >= RDNA4N_SEL_COUNT_MAX") != std::string::npos &&
            nc.find("rawSelector >= RDNA4N_SEL_COUNT_2_1") == std::string::npos &&
            nc.find("protected_iosurface_caller_allowed(") != std::string::npos,
            "GarnetNativeClient.cpp upper selector bound matches RDNA4N_SEL_COUNT_MAX (63) and enforces WindowServer-only protected IOSurface gate");
    s.check(nc.find("n1c_ctx(ref, &in, &out)") != std::string::npos &&
            vm.find("IOReturn n1c_ctx(const N1cRef &ref, const rdna4n_ctx *in, rdna4n_ctx *out)") != std::string::npos,
            "RDNA4N_SEL_CTX returns rdna4n_ctx via structureOutput");
    s.check(vm.find("IOReturn n1c_query_info(const N1cRef &ref, rdna4n_info *o, uint64_t *chipInfo)") != std::string::npos &&
            vm.find("asic_active_cus(") != std::string::npos,
            "RDNA4N_SEL_QUERYINFO populates 8-word chipInfo scalarOutput");
    s.check(gfx.find("out[0] = vout[0];") != std::string::npos &&
            gfx.find("seq_with_vcn(vout[0])") == std::string::npos,
            "RDNA4N_SEL_WAITSEQ preserves raw VCN busy boolean in out[0]");
    s.check(vram.find("RDNA4N_PLACED_CPU_MAPPABLE") != std::string::npos &&
            vram.find("RDNA4N_PLACED_HI_POOL") != std::string::npos &&
            vram.find("kIOMapCacheMask") != std::string::npos &&
            vram.find("kIOMapInhibitCache") != std::string::npos &&
            vram.find("kIOMapWriteCombineCache") != std::string::npos,
            "BO_CREATE placement_flags and VRAM-only cache-mode mapping enforced");
    s.check(vm.find("if (!s->ws && gMesUmq.isReady()) infoFlags |= RDNA4N_CAP_MES_UMQ;") != std::string::npos &&
            vm.find("garnetboot::on_unless_zero(umqPresent, umqArg)") != std::string::npos &&
            vm.find("flush_mes_vmids()") != std::string::npos &&
            vm.find("garnet_umq_pin_array_overlaps_range(") != std::string::npos &&
            vm.find("gMesUmq.activeCount()") != std::string::npos &&
            vm.find("gMesUmq.hasQueue(tok, out->queue_id)") != std::string::npos &&
            vm.find("gMesUmq.sessionHasLeakedQueue(tok)") != std::string::npos,
            "MES UMQ WS cap denial, default-ON boot switch, MES VMID TLB flush, RunPM activity, pin race guard, and multi-queue pins wired");
    s.check(gfx.find("gMesUmq.anyQueueBusy()") != std::string::npos &&
            gfx.find("gMesUmq.activeCount() > 0u") == std::string::npos,
            "n1c_rings_busy inspects zero-MMIO sysmem UMQ activity instead of unconditional activeCount");
}

}  // namespace

int main(int argc, char **argv) {
    const std::string root = (argc > 1 && argv[1] && argv[1][0] != '\0') ? argv[1] : "../../..";
    Suite s;
    test_open_and_selector_policy(s);
    test_selector_wire_contract_0_to_58(s);
    test_kernel_abi_source_pins(s, root);
    std::printf("native_ws_open_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
