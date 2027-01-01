/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_runtime_fixes.cpp - Offline ASan+UBSan regressions covering:
 *  1. Compute timeline wait preservation with 'GRTL' RO elision and >8 spill.
 *  2. Private texture Inline DCC allocation planning vs heap/oversize downgrade.
 *  3. Write-combined store fence, sub-page host_import span planning, and recursive
 *     Mach VM submap read-only classification (resetting cur = query_addr).
 *  4. Multi-PSO CB blend control, SX_MRT_BLEND_OPT, CB_TARGET_MASK, and
 *     CB_SHADER_MASK register updates across draw switches inside one render pass.
 */
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_mem.h"
#include "native/gm_native_sync.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (cond) {                                                            \
            ++g_pass;                                                          \
        } else {                                                               \
            ++g_fail;                                                          \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__,     \
                         (msg));                                               \
        }                                                                      \
    } while (0)

using namespace gm::native;

/* ---- 1. Compute kernel timeline wait planning ---- */

struct MockSyncBackend {
    rdna4n_timeline_ro_page ro_page = {};
    uint32_t next_handle = 1u;
    uint32_t query_traps = 0u;
    uint32_t wait_traps = 0u;
    int force_wait_rc = 0;
};

static int mock_tl_create(void *ctx, uint64_t initial_value, uint32_t, uint32_t *out_handle) {
    auto *b = static_cast<MockSyncBackend *>(ctx);
    if (!b || b->next_handle > RDNA4N_TIMELINE_RO_MAX_SLOTS) return -28;
    const uint32_t h = b->next_handle++;
    b->ro_page.slots[h - 1u].value = initial_value;
    __atomic_store_n(&b->ro_page.slots[h - 1u].handle_gen,
                     static_cast<uint64_t>(h) | (1ull << 32), __ATOMIC_RELEASE);
    *out_handle = h;
    return 0;
}

static int mock_tl_destroy(void *ctx, uint32_t handle) {
    auto *b = static_cast<MockSyncBackend *>(ctx);
    if (b && handle > 0u && handle <= RDNA4N_TIMELINE_RO_MAX_SLOTS) {
        __atomic_store_n(&b->ro_page.slots[handle - 1u].handle_gen, 0ull, __ATOMIC_RELEASE);
    }
    return 0;
}

static int mock_tl_query(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) {
    auto *b = static_cast<MockSyncBackend *>(ctx);
    ++b->query_traps;
    if (out_value) *out_value = b->ro_page.slots[handle - 1u].value;
    if (out_flags) *out_flags = 0ull;
    return 0;
}

static int mock_tl_signal(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new) {
    auto *b = static_cast<MockSyncBackend *>(ctx);
    b->ro_page.slots[handle - 1u].value = value;
    if (out_new) *out_new = value;
    return 0;
}

static int mock_tl_wait(void *ctx, uint32_t handle, uint64_t target, uint64_t,
                        bool *out_sat, uint64_t *out_cur) {
    auto *b = static_cast<MockSyncBackend *>(ctx);
    ++b->wait_traps;
    if (b->force_wait_rc != 0) {
        if (out_sat) *out_sat = false;
        return b->force_wait_rc;
    }
    const uint64_t cur = b->ro_page.slots[handle - 1u].value;
    if (out_cur) *out_cur = cur;
    if (out_sat) *out_sat = (cur >= target);
    return 0;
}

static int mock_tl_submit(void *, uint32_t, const NativeSubmitIb *, uint32_t,
                          const NativeTimelineDep *, uint32_t,
                          const NativeTimelineDep *, uint32_t,
                          uint64_t, NativeTimelineSubmitOut *) {
    return 0;
}

static void test_compute_kernel_wait_planning() {
    MockSyncBackend backend;
    backend.ro_page.magic = RDNA4N_TIMELINE_RO_MAGIC;
    backend.ro_page.version = RDNA4N_TIMELINE_RO_VERSION;
    backend.ro_page.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS;

    NativeTimelineBackendOps ops{};
    ops.ctx = &backend;
    ops.create = mock_tl_create;
    ops.destroy = mock_tl_destroy;
    ops.query = mock_tl_query;
    ops.signal = mock_tl_signal;
    ops.wait = mock_tl_wait;
    ops.submit_timeline = mock_tl_submit;

    NativeTimelineRoPage ro;
    CHECK(ro.attach_raw(&backend.ro_page, sizeof(backend.ro_page)), "RO page attach_raw");

    NativeTimelineEvent ev_done, ev_pend;
    std::string err;
    CHECK(ev_done.create(ops, 0ull, false, err), "ev_done create");
    CHECK(ev_pend.create(ops, 0ull, false, err), "ev_pend create");
    ev_done.set_ro_page(&ro);
    ev_pend.set_ro_page(&ro);

    /* Simulate GPU writing completion=5 directly into 'GRTL' RO page for ev_done. */
    __atomic_store_n(&backend.ro_page.slots[ev_done.kernel_handle() - 1u].value, 5ull, __ATOMIC_RELEASE);

    /* Unsatisfied GPU waits MUST survive Compute scheduling (zero premature CPU waits). */
    const std::vector<NativeTimelineSubmitWait> waits = {
        {&ev_done, 5ull, 0u},
        {&ev_pend, 9ull, 0u},
    };
    const ComputeWaitPlan gpu_plan = plan_compute_kernel_waits(waits, true, kTimelineMaxDeps);
    CHECK(gpu_plan.ok, "gpu_plan valid");
    CHECK(gpu_plan.elided_ro_waits == 1u, "RO page elided already-satisfied ev_done with 0 traps");
    CHECK(!gpu_plan.needs_cpu_flush && gpu_plan.cpu_fallback_waits.empty(),
          "Compute path must not flush unsatisfied kernel waits on CPU");
    CHECK(gpu_plan.gpu_submit_waits.size() == 1u && gpu_plan.gpu_submit_waits[0].event == &ev_pend &&
              gpu_plan.gpu_submit_waits[0].value == 9ull,
          "unsatisfied wait preserved for GPU SUBMIT_TIMELINE");
    CHECK(backend.wait_traps == 0u && backend.query_traps == 0u,
          "0 kernel traps while planning Compute waits");

    /* Non-timeline engines fall back cleanly on unsatisfied waits while still eliding RO hits. */
    const ComputeWaitPlan cpu_plan = plan_compute_kernel_waits(waits, false, kTimelineMaxDeps);
    CHECK(cpu_plan.ok && cpu_plan.elided_ro_waits == 1u && cpu_plan.needs_cpu_flush &&
              cpu_plan.cpu_fallback_waits.size() == 1u && cpu_plan.gpu_submit_waits.empty(),
          "non-timeline fallback keeps unsatisfied wait in cpu_fallback_waits");

    /* >kTimelineMaxDeps unsatisfied waits spill only the excess prefix. */
    std::vector<NativeTimelineSubmitWait> many(10u, {&ev_pend, 7ull, 0u});
    const ComputeWaitPlan spill_plan = plan_compute_kernel_waits(many, true, 8u);
    CHECK(spill_plan.ok && spill_plan.needs_cpu_flush &&
              spill_plan.cpu_fallback_waits.size() == 2u && spill_plan.gpu_submit_waits.size() == 8u,
          ">max_gpu_waits spills prefix 2 to CPU and keeps 8 on GPU");

    /* Poisoned or null event MUST fail closed. */
    backend.force_wait_rc = -ECANCELED; /* -ECANCELED poisons event on device loss */
    (void)ev_pend.wait(99ull, 1000ull, nullptr);
    backend.force_wait_rc = 0;
    CHECK(ev_pend.is_poisoned(), "ev_pend poisoned by -ECANCELED wait");
    const ComputeWaitPlan bad_poison = plan_compute_kernel_waits({{&ev_pend, 1ull, 0u}}, true, 8u);
    CHECK(!bad_poison.ok, "poisoned wait fails closed");
    const ComputeWaitPlan bad_null = plan_compute_kernel_waits({{nullptr, 1ull, 0u}}, true, 8u);
    CHECK(!bad_null.ok, "null event wait fails closed");
}

/* ---- 2. Private texture DCC BO vs CB/T# consistency ---- */

static void test_private_texture_dcc_planning() {
    CHECK(compute_radeon_has_gfx12_dcc(true, 60u, false), "GFX12 drm_minor>=60 enables DCC");
    CHECK(compute_radeon_has_gfx12_dcc(true, 55u, true), "GFX12 dcc_write_compress_disable enables DCC");
    CHECK(!compute_radeon_has_gfx12_dcc(true, 55u, false), "GFX12 drm_minor<60 without cap disables DCC");
    CHECK(!compute_radeon_has_gfx12_dcc(false, 60u, true), "non-GFX12 disables DCC");

    const auto ok_plan = plan_private_texture_dcc_alloc(
        true, false, true, true, false, 65536ull, 65536ull);
    CHECK(ok_plan.allow_dcc && !ok_plan.downgraded &&
              ok_plan.alignment == kDccMinAlignBytes && ok_plan.alloc_size == kDccMinAlignBytes,
          "standalone Private tiled <=128MiB upgrades alignment & size to >=256KiB with DCC");

    const auto align_keep = plan_private_texture_dcc_alloc(
        true, false, true, true, false, 512ull * 1024ull, 512ull * 1024ull);
    CHECK(align_keep.allow_dcc && align_keep.alignment == 512ull * 1024ull &&
              align_keep.alloc_size == 512ull * 1024ull,
          "stricter 512KiB alignment preserved");

    const auto max_ok = plan_private_texture_dcc_alloc(
        true, false, true, true, false, kDccMaxBoBytes, 65536ull);
    CHECK(max_ok.allow_dcc && max_ok.alloc_size == kDccMaxBoBytes, "exact 128MiB allowed");

    const auto over_cap = plan_private_texture_dcc_alloc(
        true, false, true, true, false, kDccMaxBoBytes + 4096ull, 65536ull);
    CHECK(!over_cap.allow_dcc && over_cap.downgraded, ">128MiB downgraded (clears DCC)");

    const auto no_cap = plan_private_texture_dcc_alloc(
        true, false, true, false, false, 65536ull, 65536ull);
    CHECK(!no_cap.allow_dcc && no_cap.downgraded, "missing device DCC cap downgrades");

    const auto heap_child = plan_private_texture_dcc_alloc(
        true, false, true, true, true, 65536ull, 65536ull);
    CHECK(!heap_child.allow_dcc && heap_child.downgraded,
          "mixed MTLHeap sub-allocated texture disables DCC cleanly");

    const auto shared_tex = plan_private_texture_dcc_alloc(
        false, false, true, true, false, 65536ull, 65536ull);
    CHECK(!shared_tex.allow_dcc && shared_tex.downgraded,
          "Shared/Managed texture never requests PTE.DCC");

    const auto linear_tex = plan_private_texture_dcc_alloc(
        true, true, true, true, false, 65536ull, 4096ull);
    CHECK(!linear_tex.allow_dcc && linear_tex.downgraded,
          "linear texture never requests PTE.DCC");
}

/* ---- 3. Sub-page host_import + WC store fence + mach_vm_region_recurse submap walk ---- */

struct MockVmMap {
    struct StepCall {
        uint64_t passed_addr = 0ull;
        uint32_t passed_depth = 0u;
    };
    std::vector<StepCall> calls;
    struct Region {
        uint32_t depth = 0u;
        uint64_t addr = 0ull;
        uint64_t size = 0ull;
        bool readable = false;
        bool writable = false;
        bool is_submap = false;
        uint64_t buggy_overwrite_addr = 0ull; /* Simulates XNU rewriting cur = submap_start! */
        bool external_pager = false;
    };
    std::vector<Region> regions;
};

static bool mock_vm_step(void *ctx,
                         uint64_t &in_out_addr,
                         uint32_t &in_out_depth,
                         HostVmRecurseEntry &out_entry) {
    auto *m = static_cast<MockVmMap *>(ctx);
    m->calls.push_back({in_out_addr, in_out_depth});
    for (const auto &r : m->regions) {
        if (r.depth == in_out_depth &&
            in_out_addr >= r.addr &&
            (r.size > UINT64_MAX - r.addr || in_out_addr < r.addr + r.size)) {
            out_entry.addr = r.addr;
            out_entry.size = r.size;
            out_entry.readable = r.readable;
            out_entry.writable = r.writable;
            out_entry.is_submap = r.is_submap;
            out_entry.external_pager = r.external_pager;
            if (r.is_submap && r.buggy_overwrite_addr != 0ull) {
                /* Mimic mach_vm_region_recurse mutating in_out_addr = submap_start. */
                in_out_addr = r.buggy_overwrite_addr;
            }
            return true;
        }
    }
    return false;
}

static void test_host_import_subpage_and_vm_recurse() {
    flush_write_combined_store_fence();

    /* Strict page-aligned API remains strict for legacy callers. */
    std::string err;
    CHECK(!validate_host_import_params(reinterpret_cast<const void *>(0x10000100ull), 4096ull, 4096ull, err),
          "legacy validate_host_import_params keeps strict alignment");

    /* Sub-page span planner handles unaligned pointers and lengths cleanly. */
    HostImportSpanPlan p{};
    CHECK(plan_host_import_subpage_span(reinterpret_cast<const void *>(0x10000180ull), 1024ull, 4096ull,
                                        kMaxHostImportSpanBytes, p, err),
          "same-page sub-page plan ok");
    CHECK(p.page_base == 0x10000000ull && p.page_offset == 0x180ull && p.page_span == 4096ull,
          "same-page span equals 4096");

    CHECK(plan_host_import_subpage_span(reinterpret_cast<const void *>(0x10000F00ull), 1024ull, 4096ull,
                                        kMaxHostImportSpanBytes, p, err),
          "cross-page sub-page plan ok");
    CHECK(p.page_base == 0x10000000ull && p.page_offset == 0xF00ull && p.page_span == 8192ull,
          "cross-page span rounds up to 8192");

    CHECK(!plan_host_import_subpage_span(nullptr, 64ull, 4096ull, kMaxHostImportSpanBytes, p, err),
          "null pointer rejected");
    CHECK(!plan_host_import_subpage_span(reinterpret_cast<const void *>(0x10000100ull), 0ull, 4096ull,
                                         kMaxHostImportSpanBytes, p, err),
          "zero length rejected");
    CHECK(!plan_host_import_subpage_span(reinterpret_cast<const void *>(UINTPTR_MAX - 16ull), 64ull, 4096ull,
                                         kMaxHostImportSpanBytes, p, err),
          "overflow rejected");
    CHECK(kMaxHostImportSpanBytes == (4096ull << 20), "host_import span cap is 4 GiB");

    /* Buffers of 2 MiB and more start on a 2 MiB GPU address, so they can use 2 MiB pages. */
    CHECK(preferred_gpu_va_alignment(4096ull, 4096ull) == 4096ull, "one page keeps page alignment");
    CHECK(preferred_gpu_va_alignment(100ull << 10, 4096ull) == (64ull << 10), "100 KiB aligns to 64 KiB");
    CHECK(preferred_gpu_va_alignment(2ull << 20, 4096ull) == (2ull << 20), "2 MiB aligns to 2 MiB");
    CHECK(preferred_gpu_va_alignment((183ull << 20) + 4096ull, 4096ull) == (2ull << 20), "large sizes stop at 2 MiB");
    CHECK(preferred_gpu_va_alignment(8192ull, 256ull << 10) == (256ull << 10), "a larger request is kept");
    CHECK(plan_host_import_subpage_span(reinterpret_cast<const void *>(0x10000000ull),
                                        kMaxHostImportSpanBytes, 4096ull,
                                        kMaxHostImportSpanBytes, p, err) &&
              p.page_span == kMaxHostImportSpanBytes && p.page_offset == 0ull,
          "exact 4 GiB page-aligned span accepted");
    CHECK(!plan_host_import_subpage_span(reinterpret_cast<const void *>(0x10000000ull),
                                         kMaxHostImportSpanBytes + 4096ull, 4096ull,
                                         kMaxHostImportSpanBytes, p, err),
          ">4 GiB span rejected");

    /* Nested submap probe MUST reset cur = query_addr before every depth++ descent. */
    MockVmMap vm;
    vm.regions = {
        /* Depth 0 submap [0x100000000, +0x2000000) overwrites cur to 0x100000000! */
        {0u, 0x100000000ull, 0x2000000ull, false, false, true, 0x100000000ull, false},
        /* Unreadable trap leaf at submap_start (only hit if caller forgets to reset cur). */
        {1u, 0x100000000ull, 0x10000ull, false, false, false, 0ull, false},
        /* Depth 1 inner submap covering query_addr 0x100500000..0x100600000. */
        {1u, 0x100500000ull, 0x100000ull, false, false, true, 0x100500000ull, false},
        /* Depth 2 file-backed RO leaf at 0x100500000..0x100502000. */
        {2u, 0x100500000ull, 0x2000ull, true, false, false, 0ull, true},
        /* Depth 2 RW leaf at 0x100502000..0x100504000. */
        {2u, 0x100502000ull, 0x2000ull, true, true, false, 0ull, true},
        /* Depth 2 anonymous/shm RO leaf (external_pager=false) at 0x100508000..0x10050A000. */
        {2u, 0x100508000ull, 0x2000ull, true, false, false, 0ull, false},
    };
    bool read_only = false;
    HostVmRangeProps props{};
    CHECK(probe_host_vm_range_props(0x100500100ull, 0x1000ull, 8u, mock_vm_step, &vm, props, err),
          "pure file-backed RO submap probe succeeded");
    CHECK(props.any_read_only && props.fully_read_only && props.all_external_pager,
          "file-backed RO range sets fully_read_only and all_external_pager");

    CHECK(probe_host_vm_range_props(0x100508000ull, 0x2000ull, 8u, mock_vm_step, &vm, props, err),
          "anonymous/shm RO submap probe succeeded");
    CHECK(props.any_read_only && props.fully_read_only && !props.all_external_pager,
          "cross-process shm RO range reports all_external_pager=false");

    vm.calls.clear();
    CHECK(probe_host_vm_range_props(0x100500100ull, 0x3000ull, 8u, mock_vm_step, &vm, props, err),
          "nested submap probe spanning RO + RW succeeded");
    CHECK(props.any_read_only && !props.fully_read_only,
          "mixed RO + RW range classifies any_read_only=true, fully_read_only=false");
    vm.calls.clear();
    CHECK(probe_host_vm_range_readonly(0x100500100ull, 0x3000ull, 8u, mock_vm_step, &vm, read_only, err),
          "nested submap probe spanning RO + RW succeeded");
    CHECK(read_only, "mixed RO + RW range classifies conservatively as read-only");
    CHECK(vm.calls.size() >= 4u &&
              vm.calls[0].passed_addr == 0x100500100ull && vm.calls[0].passed_depth == 0u &&
              vm.calls[1].passed_addr == 0x100500100ull && vm.calls[1].passed_depth == 1u &&
              vm.calls[2].passed_addr == 0x100500100ull && vm.calls[2].passed_depth == 2u,
          "resolve_host_vm_leaf_region reset cur = query_addr at depth 1 and depth 2");

    /* Pure RW leaf range classifies as writable (read_only=false). */
    vm.calls.clear();
    CHECK(probe_host_vm_range_readonly(0x100502000ull, 0x1000ull, 8u, mock_vm_step, &vm, read_only, err),
          "nested RW submap probe succeeded");
    CHECK(!read_only, "RW range classifies as read_only=false");

    /* Unmapped hole fails closed. */
    CHECK(!probe_host_vm_range_readonly(0x100503000ull, 0x4000ull, 8u, mock_vm_step, &vm, read_only, err),
          "unmapped hole fails closed");

    /* Exceeding max_depth fails closed. */
    CHECK(!probe_host_vm_range_readonly(0x100500000ull, 0x1000ull, 1u, mock_vm_step, &vm, read_only, err),
          "submap exceeding max_depth fails closed");
}

/* ---- 4. Multi-PSO CB blend register updates in encode_gfx_render_pass ---- */

static gm_native_gfx_pipeline_state_t make_pso(uint64_t gs_va, uint64_t ps_va) {
    gm_native_gfx_pipeline_state_t p = {};
    p.gs_code_va = gs_va;
    p.gs_rsrc1 = 0x10u;
    p.gs_rsrc2 = 0x8u;
    p.gs_rsrc4 = 0x3FFu;
    p.gs_wave32 = true;
    p.ps_code_va = ps_va;
    p.ps_rsrc1 = 0x10u;
    p.ps_rsrc2 = 0x8u;
    p.ps_rsrc4 = 0x3FFu;
    p.ps_wave32 = true;
    p.spi_ps_input_ena = 0x2u;
    p.spi_ps_input_addr = 0x2u;
    p.spi_shader_col_format = 0x4u;
    return p;
}

static bool scan_ctx_reg_history(const gm_native_gfx_ib_chain_t &chain,
                                 uint32_t target_reg_addr,
                                 std::vector<uint32_t> &out_values) {
    out_values.clear();
    const gm_native_gfx_ib_chunk_t *ch = &chain.chunks[0];
    uint32_t pos = 0u;
    while (pos < ch->len_dw) {
        const uint32_t hdr = ch->buf[pos];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++pos;
            continue;
        }
        if ((hdr >> 30u) != GM_NATIVE_PM4_TYPE3) {
            return false;
        }
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
        if (pos + 1u + cnt > ch->len_dw) {
            return false;
        }
        if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u) {
            const uint32_t base_addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + (ch->buf[pos + 1u] << 2u);
            for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                if (base_addr + j * 4u == target_reg_addr) {
                    out_values.push_back(ch->buf[pos + 2u + j]);
                }
            }
        } else if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS && cnt >= 2u) {
            for (uint32_t j = 0u; j + 1u < cnt; j += 2u) {
                const uint32_t reg_addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + (ch->buf[pos + 1u + j] << 2u);
                if (reg_addr == target_reg_addr) {
                    out_values.push_back(ch->buf[pos + 2u + j]);
                }
            }
        }
        pos += 1u + cnt;
    }
    return true;
}

static void test_multi_pso_cb_blend_updates() {
    const gm_native_gfx_blend_state_t b_opaque = {
        false, GM_NATIVE_BLEND_ONE, GM_NATIVE_BLEND_ZERO, GM_NATIVE_BLEND_OP_ADD,
        GM_NATIVE_BLEND_ONE, GM_NATIVE_BLEND_ZERO, GM_NATIVE_BLEND_OP_ADD, 0xFu
    };
    const gm_native_gfx_blend_state_t b_alpha = {
        true, GM_NATIVE_BLEND_SRC_ALPHA, GM_NATIVE_BLEND_ONE_MINUS_SRC_ALPHA, GM_NATIVE_BLEND_OP_ADD,
        GM_NATIVE_BLEND_ONE, GM_NATIVE_BLEND_ONE_MINUS_SRC_ALPHA, GM_NATIVE_BLEND_OP_ADD, 0x7u
    };
    const gm_native_gfx_blend_state_t b_dual = {
        true, GM_NATIVE_BLEND_ONE, GM_NATIVE_BLEND_SRC1_COLOR, GM_NATIVE_BLEND_OP_ADD,
        GM_NATIVE_BLEND_ONE, GM_NATIVE_BLEND_SRC1_ALPHA, GM_NATIVE_BLEND_OP_ADD, 0x3u
    };

    gm_native_gfx_pipeline_state_t pso_a = make_pso(0x100000ull, 0x200000ull);
    gm_native_gfx_pipeline_state_t pso_b = make_pso(0x300000ull, 0x400000ull);
    gm_native_gfx_pipeline_state_t pso_c = make_pso(0x500000ull, 0x600000ull);
    pso_a.spi_shader_col_format = pso_b.spi_shader_col_format = 0x4u;
    pso_c.spi_shader_col_format = 0x44u; /* both dual-source outputs */

    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x10000000ull;
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = 256u;
    ct.height = 256u;
    ct.sample_count = 1u;
    ct.swizzle_mode = 3u;
    ct.blend = b_opaque;

    NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 256u, 256u};
    spec.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 256u, 256u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    spec.initial_pipeline = pso_a;
    spec.color_targets.push_back(ct);
    spec.emit_preamble = false;
    spec.emit_host_end_barrier = false;
    spec.validate_with_oracle = true;

    auto make_draw = [&](const gm_native_gfx_pipeline_state_t &pso,
                         const gm_native_gfx_blend_state_t &blend,
                         bool switch_pso) {
        NativeGfxDrawCall dc;
        dc.kind = NativeGfxDrawKind::Auto;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        dc.has_pipeline = switch_pso;
        dc.pipeline = pso;
        dc.has_color_blends = true;
        dc.color_blends[0] = blend;
        return dc;
    };
    spec.draws.push_back(make_draw(pso_a, b_opaque, false));
    spec.draws.push_back(make_draw(pso_b, b_alpha, true));
    spec.draws.push_back(make_draw(pso_c, b_dual, true));
    spec.draws.push_back(make_draw(pso_c, b_dual, true)); /* Repeat same blend -> shadow elides! */

    std::vector<uint32_t> ib_words(4096u, 0u);
    gm_native_gfx_ib_chain_t chain = {};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ib_words.data(), 0x40000000ull,
                                           static_cast<uint32_t>(ib_words.size())),
          "add IB chunk");

    NativeGfxSubmitResult res;
    CHECK(encode_gfx_render_pass(spec, nullptr, chain, res), "multi-PSO blend pass encoded");
    CHECK(res.draws_emitted == 4u, "4 draws emitted");

    std::vector<uint32_t> cb_blend0, sx_opt0, tgt_mask, sh_mask;
    CHECK(scan_ctx_reg_history(chain, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, cb_blend0), "scan CB_BLEND0");
    CHECK(scan_ctx_reg_history(chain, GM_NATIVE_R_028760_SX_MRT0_BLEND_OPT, sx_opt0), "scan SX_MRT0");
    CHECK(scan_ctx_reg_history(chain, GM_NATIVE_R_028850_CB_TARGET_MASK, tgt_mask), "scan CB_TARGET_MASK");
    CHECK(scan_ctx_reg_history(chain, GM_NATIVE_R_028854_CB_SHADER_MASK, sh_mask), "scan CB_SHADER_MASK");

    CHECK(cb_blend0.size() == 3u, "CB_BLEND0_CONTROL updated exactly 3 times (draw 3 shadowed)");
    CHECK(cb_blend0[0] == gm_native_gfx_encode_blend_control(&b_opaque) &&
              cb_blend0[1] == gm_native_gfx_encode_blend_control(&b_alpha) &&
              cb_blend0[2] == gm_native_gfx_encode_blend_control(&b_dual),
          "CB_BLEND0_CONTROL tracks opaque -> alpha -> dual-source transitions");

    CHECK(sx_opt0.size() == 2u &&
              sx_opt0[0] == GM_NATIVE_SX_MRT_BLEND_OPT_DISABLED &&
              sx_opt0[1] == GM_NATIVE_SX_MRT_BLEND_OPT_NO_OPT,
          "SX_MRT0_BLEND_OPT switches DISABLED -> NO_OPT when blending turns on");

    CHECK(tgt_mask.size() == 3u && tgt_mask[0] == 0xFu && tgt_mask[1] == 0x7u && tgt_mask[2] == 0x3u,
          "CB_TARGET_MASK tracks writeMask 0xF -> 0x7 -> 0x3");

    CHECK(sh_mask.size() == 2u && sh_mask[0] == 0xFu && sh_mask[1] == 0xFFu,
          "CB_SHADER_MASK enables OUTPUT1 (0xFF) for dual-source blend");
}

} // namespace

int main() {
    test_compute_kernel_wait_planning();
    test_private_texture_dcc_planning();
    test_host_import_subpage_and_vm_recurse();
    test_multi_pso_cb_blend_updates();
    std::printf("test_native_m3_runtime_fixes: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
