/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_heap_sync_gfx.cpp - ASan+UBSan offline host test suite for:
 *   - gm_native_mtl_heap_sync_state (MTLHeap allocator, placement, coalescence,
 *     aliasable overlap preservation, storage mode validation, TimelineEventState,
 *     deadlock guard, FenceState, MSAA resolve validation)
 *   - gm_native_mtl_gfx_state (Depth24Unorm_Stencil8 -> D32F_S8 mapping)
 *   - gm_native_gfx_state (MSAA 1x/2x/4x/8x PA_SC_AA_CONFIG / DB_EQAA /
 *     sample locations, depth-only ps_code_va==0 pipeline encoding)
 */
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_gfx_state.h"
#include "native/gm_native_mtl_gfx_state.h"
#include "native/gm_native_mtl_heap_sync_state.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace gm::native::mtl;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int test_heap_desc_and_buffer_align() {
    std::string err;
    ValidatedHeapDesc out;
    HeapDescInput in;

    in.size = 0;
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::InvalidArgument);

    in.size = 4096;
    in.type = static_cast<uint64_t>(MtlHeapType::Sparse);
    in.storage_mode = static_cast<uint64_t>(MtlStorageMode::Private);
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::Ok);
    CHECK(out.type == MtlHeapType::Sparse);
    CHECK(out.aligned_size == 65536ull);
    CHECK(out.sparse_page_size_bytes == 65536u);

    in.sparse_page_size = 101ull; /* MTLSparsePageSize16 */
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::Ok);
    CHECK(out.aligned_size == 65536ull);
    CHECK(out.sparse_page_size_bytes == 16384u);

    in.sparse_page_size = 103ull; /* MTLSparsePageSize256 unsupported */
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::Unsupported);
    in.sparse_page_size = 0ull;

    in.storage_mode = static_cast<uint64_t>(MtlStorageMode::Shared);
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::InvalidArgument);

    in.storage_mode = static_cast<uint64_t>(MtlStorageMode::Memoryless);
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::Unsupported);

    in.type = static_cast<uint64_t>(MtlHeapType::Automatic);
    in.storage_mode = static_cast<uint64_t>(MtlStorageMode::Memoryless);
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::Unsupported);

    /* Sparse MtlHeapAllocator allows Private/64KiB metadata init and rejects auto/placement allocs. */
    MtlHeapAllocator sp_alloc;
    CHECK(sp_alloc.init(65536ull, 0x300000000ull, MtlStorageMode::Shared,
                        MtlCpuCacheMode::DefaultCache, MtlHeapType::Sparse, err) == MtlStatus::InvalidArgument);
    CHECK(sp_alloc.init(4096ull, 0x300000000ull, MtlStorageMode::Private,
                        MtlCpuCacheMode::DefaultCache, MtlHeapType::Sparse, err) == MtlStatus::InvalidArgument);
    CHECK(sp_alloc.init(65536ull, 0x300000000ull, MtlStorageMode::Private,
                        MtlCpuCacheMode::DefaultCache, MtlHeapType::Sparse, err) == MtlStatus::Ok);
    uint64_t sp_off = 0, sp_h = 0;
    CHECK(sp_alloc.alloc_automatic(4096ull, 4096ull, sp_off, sp_h, err) == MtlStatus::InvalidArgument);
    CHECK(sp_alloc.alloc_placement(0ull, 65536ull, 65536ull, sp_h, err) == MtlStatus::InvalidArgument);
    CHECK(sp_alloc.validate_child_storage_mode(static_cast<uint64_t>(MtlStorageMode::Private), err) == MtlStatus::Ok);
    CHECK(sp_alloc.validate_child_storage_mode(static_cast<uint64_t>(MtlStorageMode::Shared), err) == MtlStatus::InvalidArgument);

    in.storage_mode = static_cast<uint64_t>(MtlStorageMode::Private);
    in.size = UINT64_MAX;
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::OutOfBounds);

    in.size = 10000;
    in.max_device_bytes = 8192;
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::OutOfBounds);

    in.max_device_bytes = 1024 * 1024;
    CHECK(validate_heap_desc(in, out, err) == MtlStatus::Ok);
    CHECK(out.aligned_size == 12288ull);

    uint64_t sz = 0, al = 0;
    compute_heap_buffer_size_and_align(100, sz, al);
    CHECK(sz == 256ull && al == 256ull);
    compute_heap_buffer_size_and_align(512, sz, al);
    CHECK(sz == 512ull && al == 256ull);
    return 0;
}

static int test_heap_automatic_coalesce() {
    std::string err;
    MtlHeapAllocator alloc;
    CHECK(alloc.init(16384ull, 0x100000000ull, MtlStorageMode::Shared,
                     MtlCpuCacheMode::DefaultCache, MtlHeapType::Automatic, err) == MtlStatus::Ok);
    CHECK(alloc.used_size() == 0ull);
    CHECK(alloc.current_allocated_size() == 16384ull);
    CHECK(alloc.max_available_size_with_alignment(4096ull) == 16384ull);
    CHECK(alloc.max_available_size_with_alignment(300ull) == 0ull); /* non-pow2 */

    /* Storage mode check */
    CHECK(alloc.validate_child_storage_mode(static_cast<uint64_t>(MtlStorageMode::Shared), err) == MtlStatus::Ok);
    CHECK(alloc.validate_child_storage_mode(static_cast<uint64_t>(MtlStorageMode::Private), err) == MtlStatus::InvalidArgument);

    uint64_t off1 = 0, h1 = 0, off2 = 0, h2 = 0, off3 = 0, h3 = 0;
    CHECK(alloc.alloc_automatic(256ull, 256ull, off1, h1, err) == MtlStatus::Ok);
    CHECK(off1 == 0ull);
    CHECK(alloc.alloc_automatic(4096ull, 4096ull, off2, h2, err) == MtlStatus::Ok);
    CHECK(off2 == 4096ull);
    CHECK(alloc.alloc_automatic(256ull, 256ull, off3, h3, err) == MtlStatus::Ok);
    /* Best-fit places off3 in the 3840-byte gap between 256 and 4096! */
    CHECK(off3 == 256ull);
    CHECK(alloc.used_size() == 4608ull);
    CHECK(alloc.live_allocation_count() == 3u);

    /* Freeing invalid / double-free must fail cleanly. */
    CHECK(!alloc.free(0ull));
    CHECK(!alloc.free(9999ull));
    CHECK(alloc.free(h2));
    CHECK(!alloc.free(h2));
    CHECK(alloc.free(h1));
    CHECK(alloc.free(h3));

    /* Full coalescence restores a single 16 KiB free block. */
    CHECK(alloc.used_size() == 0ull);
    CHECK(alloc.free_block_count() == 1u);
    CHECK(alloc.max_available_size_with_alignment(4096ull) == 16384ull);

    /* OOM rejected */
    CHECK(alloc.alloc_automatic(32768ull, 256ull, off1, h1, err) == MtlStatus::OutOfBounds);
    return 0;
}

static int test_heap_placement_and_aliasing() {
    std::string err;
    MtlHeapAllocator alloc;
    CHECK(alloc.init(131072ull, 0x200000000ull, MtlStorageMode::Private,
                     MtlCpuCacheMode::DefaultCache, MtlHeapType::Placement, err) == MtlStatus::Ok);

    uint64_t off = 0, h = 0;
    /* Automatic disallowed on Placement heap. */
    CHECK(alloc.alloc_automatic(4096ull, 4096ull, off, h, err) == MtlStatus::InvalidArgument);

    /* Unaligned & OOB placement rejected. */
    CHECK(alloc.alloc_placement(128ull, 4096ull, 4096ull, h, err) == MtlStatus::InvalidArgument);
    CHECK(alloc.alloc_placement(131072ull, 4096ull, 4096ull, h, err) == MtlStatus::OutOfBounds);
    CHECK(alloc.alloc_placement(UINT64_MAX - 255ull, 4096ull, 256ull, h, err) == MtlStatus::OutOfBounds);

    uint64_t h1 = 0, h2 = 0, h3 = 0;
    CHECK(alloc.alloc_placement(0ull, 65536ull, 65536ull, h1, err) == MtlStatus::Ok);
    /* On MTLHeapTypePlacement, Metal permits explicit-offset overlapping placements. */
    CHECK(alloc.alloc_placement(32768ull, 65536ull, 4096ull, h2, err) == MtlStatus::Ok);
    CHECK(alloc.used_size() == 98304ull); /* union [0, 98304) */

    /* Freeing h1 must NOT release [32768, 65536) because h2 is still live! */
    CHECK(alloc.free(h1));
    CHECK(alloc.used_size() == 65536ull);
    CHECK(alloc.alloc_placement(32768ull, 4096ull, 4096ull, h3, err) == MtlStatus::Ok);
    CHECK(alloc.free(h3));

    CHECK(alloc.free(h2));
    CHECK(alloc.used_size() == 0ull);
    CHECK(alloc.free_block_count() == 1u);
    CHECK(alloc.max_available_size_with_alignment(65536ull) == 131072ull);

    MtlHeapAllocator shared;
    CHECK(shared.init(1024ull * 1024ull, 0x300000000ull, MtlStorageMode::Private,
                      MtlCpuCacheMode::DefaultCache, MtlHeapType::Placement, err) == MtlStatus::Ok);
    uint64_t aliasA = 0, aliasB = 0, neighbor = 0;
    CHECK(shared.alloc_placement(0ull, 65536ull, 65536ull, aliasA, err) == MtlStatus::Ok);
    CHECK(shared.mark_allocation_aliasable(aliasA) == MtlStatus::Ok);
    CHECK(shared.alloc_placement(32768ull, 65536ull, 4096ull, aliasB, err) == MtlStatus::Ok);
    CHECK(shared.alloc_placement(262144ull, 65536ull, 65536ull, neighbor, err) == MtlStatus::Ok);

    std::atomic<int> released{0};
    std::thread releaseA([&] {
        if (shared.free(aliasA)) released.fetch_add(1, std::memory_order_relaxed);
    });
    std::thread releaseB([&] {
        if (shared.free(neighbor)) released.fetch_add(1, std::memory_order_relaxed);
    });
    releaseA.join();
    releaseB.join();
    CHECK(released.load(std::memory_order_acquire) == 2);
    CHECK(shared.used_size() == 65536ull);

    uint64_t reclaimed = 0;
    CHECK(shared.alloc_placement(0ull, 32768ull, 4096ull, reclaimed, err) == MtlStatus::Ok);
    CHECK(shared.free(reclaimed));
    CHECK(shared.alloc_placement(32768ull, 4096ull, 4096ull, reclaimed, err) == MtlStatus::Ok);
    CHECK(shared.free(reclaimed));

    std::atomic<int> worker_failures{0};
    std::vector<std::thread> workers;
    for (size_t lane = 0; lane < 8u; ++lane) {
        workers.emplace_back([&, lane] {
            const uint64_t offset = 524288ull + lane * 65536ull;
            for (unsigned round = 0; round < 128u; ++round) {
                uint64_t handle = 0;
                std::string local_error;
                if (shared.alloc_placement(offset, 65536ull, 65536ull, handle, local_error) !=
                        MtlStatus::Ok ||
                    !shared.free(handle)) {
                    worker_failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto &worker : workers) worker.join();
    CHECK(worker_failures.load(std::memory_order_acquire) == 0);
    CHECK(shared.used_size() == 65536ull && shared.live_allocation_count() == 1u);
    CHECK(shared.free(aliasB));
    CHECK(shared.used_size() == 0ull);
    return 0;
}

static int test_timeline_event_and_fence() {
    TimelineEventState ev(1ull);
    CHECK(ev.value() == 1ull);

    std::vector<uint64_t> ready;
    std::string err;
    /* Non-monotonic rejected */
    CHECK(ev.signal(0ull, ready, err) == MtlStatus::InvalidArgument);

    /* Already satisfied listener returns immediately */
    uint64_t lid0 = 0;
    bool sat = false, poisoned = false;
    CHECK(ev.register_listener(1ull, lid0, sat, poisoned) == MtlStatus::Ok);
    CHECK(sat && !poisoned && ev.pending_listener_count() == 0u);

    /* Register pending listeners for values 3 and 5 */
    uint64_t lid3 = 0, lid5 = 0;
    CHECK(ev.register_listener(3ull, lid3, sat, poisoned) == MtlStatus::Ok);
    CHECK(!sat && !poisoned);
    CHECK(ev.register_listener(5ull, lid5, sat, poisoned) == MtlStatus::Ok);
    CHECK(!sat && !poisoned && ev.pending_listener_count() == 2u);

    /* Zero-timeout wait reports Timeout */
    uint64_t obs = 0;
    CHECK(ev.wait_until(3ull, 0ull, obs) == EventWaitResult::Timeout && obs == 1ull);

    /* Cross-thread wait woken by signal(3) */
    std::atomic<int> waiterDone{0};
    std::thread t([&]() {
        uint64_t wobs = 0;
        if (ev.wait_until(3ull, 2000ull, wobs) == EventWaitResult::Satisfied && wobs >= 3ull) {
            waiterDone.store(1, std::memory_order_release);
        }
    });

    CHECK(ev.signal(3ull, ready, err) == MtlStatus::Ok);
    CHECK(ready.size() == 1u && ready[0] == lid3);
    CHECK(ev.pending_listener_count() == 1u);
    t.join();
    CHECK(waiterDone.load(std::memory_order_acquire) == 1);

    /* Poison cancels remaining listener (lid5) and rejects future signals */
    std::vector<uint64_t> cancelled;
    ev.poison("simulated GPU fault", cancelled);
    CHECK(cancelled.size() == 1u && cancelled[0] == lid5);
    CHECK(ev.is_poisoned());
    CHECK(ev.wait_until(5ull, 100ull, obs) == EventWaitResult::Poisoned);
    CHECK(ev.signal(5ull, ready, err) == MtlStatus::InvalidState);

    /* Same-CB deadlock check */
    CHECK(!would_deadlock_same_cb(1, false, 0, true, 2, 1));  /* already satisfied */
    CHECK(!would_deadlock_same_cb(0, true, 2, false, 0, 2));  /* signaled before wait */
    CHECK(!would_deadlock_same_cb(0, false, 0, false, 0, 2)); /* cross-queue wait */
    CHECK(would_deadlock_same_cb(0, false, 0, true, 2, 2));   /* wait before signal = deadlock */

    /* FenceState */
    FenceState fence;
    CHECK(fence.generation() == 0ull);
    CHECK(FenceState::should_split_batch(true));
    CHECK(!FenceState::should_split_batch(false));
    std::thread ft([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        fence.complete(1);
    });
    const auto wait = fence.wait_generation(1, 2000, obs);
    ft.join();
    CHECK(wait == EventWaitResult::Satisfied && obs == 1);

    // Overlapping and duplicate notifications must never complete the next wait.
    std::vector<std::thread> notifications;
    for (uint64_t i = 0; i < 16; ++i)
        notifications.emplace_back([&, i] { fence.complete(8192 - i); });
    for (auto &thread : notifications) thread.join();
    fence.complete(8192);
    fence.complete(17);
    CHECK(fence.generation() == 8192);
    CHECK(fence.wait_generation(8193, 0, obs) == EventWaitResult::Timeout && obs == 8192);
    fence.poison("err");
    fence.complete(8193);
    CHECK(fence.wait_generation(8193, 100, obs) == EventWaitResult::Poisoned && obs == 8192);
    return 0;
}

static int test_depth24_msaa_resolve_and_gfx_packets() {
    /* A8Unorm storage/attachment format and Metal->AMD write-mask/blend mapping. */
    CHECK(mtl_format_to_gfx_format(1u) == GM_NATIVE_FMT_A8_UNORM);
    CHECK(mtl_format_to_color_attachment_fmt(1u) == 14u);
    uint8_t bf = 0u;
    CHECK(mtl_blend_factor_to_native(11u, bf) && bf == 11u); /* BlendColor */
    CHECK(mtl_blend_factor_to_native(12u, bf) && bf == 12u); /* OneMinusBlendColor */
    CHECK(mtl_blend_factor_to_native(13u, bf) && bf == 17u); /* BlendAlpha */
    CHECK(mtl_blend_factor_to_native(14u, bf) && bf == 18u); /* OneMinusBlendAlpha */
    CHECK(mtl_blend_factor_to_native(15u, bf) && bf == 13u); /* Source1Color */
    CHECK(mtl_blend_factor_to_native(16u, bf) && bf == 14u); /* OneMinusSource1Color */
    CHECK(mtl_blend_factor_to_native(17u, bf) && bf == 15u); /* Source1Alpha */
    CHECK(mtl_blend_factor_to_native(18u, bf) && bf == 16u); /* OneMinusSource1Alpha */
    {
        RenderPipelineDescInput rpi;
        rpi.has_vertex_function = true;
        rpi.vertex_function_type = 1u;
        rpi.has_fragment_function = true;
        rpi.fragment_function_type = 2u;
        rpi.color_count = 1u;
        rpi.colors[0].pixel_format = 70u; /* RGBA8Unorm */
        gm_native_gfx_blend_state_t ob[kGfx12MaxColorTargets] = {};
        std::string perr;
        rpi.colors[0].write_mask = 0x1u; /* Metal Alpha */
        CHECK(validate_render_pipeline_desc(rpi, ob, perr) == MtlStatus::Ok && ob[0].write_mask == 0x8u);
        rpi.colors[0].write_mask = 0x8u; /* Metal Red */
        CHECK(validate_render_pipeline_desc(rpi, ob, perr) == MtlStatus::Ok && ob[0].write_mask == 0x1u);
        rpi.colors[0].write_mask = 0xCu; /* Metal Red|Green */
        CHECK(validate_render_pipeline_desc(rpi, ob, perr) == MtlStatus::Ok && ob[0].write_mask == 0x3u);
        rpi.colors[0].write_mask = 0xFu;
        CHECK(validate_render_pipeline_desc(rpi, ob, perr) == MtlStatus::Ok && ob[0].write_mask == 0xFu);
    }

    /* Depth24Unorm_Stencil8 maps cleanly to GFX12 D32F_S8 */
    const auto *tr = lookup_mtl_format_traits(255u);
    CHECK(tr && tr->is_depth && tr->is_stencil);
    CHECK(mtl_format_to_gfx_format(255u) == GM_NATIVE_FMT_DEPTH32F_S8);

    /* MSAA resolve validation */
    bool needs = false;
    std::string err;
    MsaaResolveValidationInput rvi;
    rvi.color_enabled = true;
    rvi.store_action = 2ull; /* MultisampleResolve */
    rvi.src_w = 64; rvi.src_h = 64; rvi.src_samples = 1; rvi.src_format = 80;
    rvi.has_resolve = true;
    rvi.dst_w = 64; rvi.dst_h = 64; rvi.dst_samples = 1; rvi.dst_format = 80;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::InvalidArgument);

    rvi.src_samples = 4;
    rvi.has_resolve = false;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::InvalidArgument);

    rvi.has_resolve = true;
    rvi.dst_samples = 4;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::InvalidArgument);

    rvi.dst_samples = 1;
    rvi.dst_w = 32;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::InvalidArgument);

    rvi.dst_w = 64;
    rvi.dst_format = 70;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::InvalidArgument);

    rvi.dst_format = 80;
    rvi.dst_mip_level = 1; rvi.dst_mip_count = 1;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::OutOfBounds);

    rvi.dst_mip_level = 0;
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::Ok && needs);

    rvi.store_action = 3ull; /* StoreAndMultisampleResolve */
    CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::Ok && needs);

    /* Integer formats must reject Metal MSAA resolve (!drawn) and allow drawn (GL sample-0) resolve. */
    const uint32_t intFmts[] = {13u, 14u, 23u, 24u, 53u, 54u, 73u, 74u, 91u, 103u, 104u, 113u, 114u, 123u, 124u};
    for (uint32_t fmt : intFmts) {
        rvi.src_format = fmt;
        rvi.dst_format = fmt;
        rvi.src_samples = 4;
        rvi.drawn = false;
        CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::InvalidArgument && !needs);
        rvi.drawn = true;
        CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::Ok && needs);
    }
    rvi.drawn = false;

    /* Float/norm/sRGB formats (RG11B10F, R32F, RG32F, RGBA8Snorm, RGBA16, RGBA32F, sRGB) + 8x MSAA. */
    const uint32_t resolveFmts[] = {92u, 55u, 105u, 72u, 110u, 112u, 125u, 71u, 81u};
    for (uint32_t fmt : resolveFmts) {
        CHECK(mtl_format_to_gfx_format(fmt) != GM_NATIVE_FMT_INVALID);
        CHECK(mtl_format_to_color_attachment_fmt(fmt) != 0u);
        for (uint32_t sc : {4u, 8u}) {
            rvi.src_format = fmt;
            rvi.dst_format = fmt;
            rvi.src_samples = sc;
            CHECK(validate_msaa_resolve_attachment(rvi, needs, err) == MtlStatus::Ok && needs);
        }
    }

    /* MSAA packet emission & depth-only pipeline encoding via IB oracle */
    std::vector<uint32_t> ibWords(4096u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 64u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, ibWords.data(), 0x10000000ull,
                                           static_cast<uint32_t>(ibWords.size())));

    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, nullptr);

    auto ctx_val = [&](uint32_t reg) -> uint32_t {
        return enc.shadow.ctx_val[(reg - 0x00028000u) >> 2];
    };

    CHECK(!gm_native_gfx_encoder_set_msaa_state(&enc, 3u));
    CHECK(gm_native_gfx_encoder_set_msaa_state(&enc, 4u));
    CHECK((ctx_val(GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0) & GM_NATIVE_PA_SC_MODE0_MSAA_EN) != 0u);
    gm_native_gfx_raster_state_t rs = {};
    rs.point_size_px = 1.0f;
    rs.point_size_min_px = 1.0f;
    rs.point_size_max_px = 511.0f;
    rs.line_width_px = 1.0f;
    CHECK(gm_native_gfx_encoder_set_raster_state(&enc, &rs));
    CHECK(ctx_val(GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0) ==
          (GM_NATIVE_PA_SC_MODE0_MSAA_EN | GM_NATIVE_PA_SC_MODE0_VPORT_SCISSOR_EN |
           GM_NATIVE_PA_SC_MODE0_ALT_RBS_PER_TILE));
    CHECK(ctx_val(GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG) == (2u | (2u << 20)));
    CHECK(ctx_val(GM_NATIVE_R_028078_DB_EQAA) ==
          ((1u << 16) | (1u << 20) | (2u << 8) | (2u << 12)));
    CHECK(ctx_val(GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0) == 0x622AE6AEu);

    CHECK(gm_native_gfx_encoder_set_msaa_state(&enc, 8u));
    CHECK(ctx_val(GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG) == (3u | (3u << 20)));

    CHECK(gm_native_gfx_encoder_set_msaa_state(&enc, 1u));
    CHECK(ctx_val(GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0) ==
          (GM_NATIVE_PA_SC_MODE0_VPORT_SCISSOR_EN | GM_NATIVE_PA_SC_MODE0_ALT_RBS_PER_TILE));
    CHECK(ctx_val(GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG) == 0u);

    /* Depth-only pipeline (ps_code_va == 0) sets PS_INVOKE_DIS */
    gm_native_gfx_pipeline_state_t pso = {};
    pso.gs_code_va = 0x20000000ull;
    pso.ps_code_va = 0ull;
    pso.spi_shader_col_format = 4u;
    pso.spi_ps_input_ena = 1u;
    pso.spi_ps_input_addr = 1u;
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK((ctx_val(GM_NATIVE_R_028000_DB_RENDER_CONTROL) &
           GM_NATIVE_DB_RC_PS_INVOKE_DIS) != 0u);
    CHECK(ctx_val(GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT) == 0u);

    /* Switching to color+PS pipeline clears PS_INVOKE_DIS */
    pso.ps_code_va = 0x20001000ull;
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK((ctx_val(GM_NATIVE_R_028000_DB_RENDER_CONTROL) &
           GM_NATIVE_DB_RC_PS_INVOKE_DIS) == 0u);
    CHECK(ctx_val(GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT) == 4u);

    /* A shader writing attachments 0 and 2 exports two packed colors, whatever else is bound. */
    pso.spi_shader_col_format = 0x904u;
    CHECK(gm_native_gfx_encoder_set_pipeline(&enc, &pso));
    CHECK(ctx_val(GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT) == 0x94u);
    CHECK(ctx_val(GM_NATIVE_R_028854_CB_SHADER_MASK) == 0xF0Fu);
    gm_native_gfx_blend_state_t mrt_blends[GM_NATIVE_MAX_COLOR_TARGETS] = {};
    for (auto &bl : mrt_blends) bl.write_mask = 0xFu;
    CHECK(gm_native_gfx_encoder_set_blend_states(&enc, mrt_blends, 0x7u));
    CHECK(ctx_val(GM_NATIVE_R_028850_CB_TARGET_MASK) == 0xFFFu);
    CHECK(ctx_val(GM_NATIVE_R_028854_CB_SHADER_MASK) == 0xF0Fu);

    /* Tiled color target must reject non-64KiB-aligned VA and accept 64KiB-aligned VA. */
    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x30001000ull; /* misaligned 4 KiB */
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = 64u;
    ct.height = 64u;
    ct.depth = 1u;
    ct.sample_count = 4u;
    ct.swizzle_mode = 3u;
    ct.blend.write_mask = 0xFu;
    CHECK(!gm_native_gfx_encoder_set_color_targets(&enc, &ct, 1u));
    ct.gpu_va = 0x30010000ull; /* 64 KiB aligned */
    ct.tile_swizzle = 1u;
    ct.has_dcc_max_compressed_block_size = true;
    ct.dcc_max_compressed_block_size = GM_NATIVE_CB_FDCC_MAX_COM_256B;
    ct.dcc_enable = true;
    CHECK(gm_native_gfx_encoder_set_color_targets(&enc, &ct, 1u));
    CHECK(ctx_val(GM_NATIVE_R_028C60_CB_COLOR0_BASE) == ((0x30010000ull >> 8) | 1u));
    CHECK(ctx_val(GM_NATIVE_R_028C70_CB_COLOR0_FDCC_CONTROL) ==
          (GM_NATIVE_CB_FDCC_MAX_UCOM_256B |
           GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(GM_NATIVE_CB_FDCC_MAX_COM_256B) |
           GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD |
           GM_NATIVE_CB_FDCC_MAX_COMP_FRAGS(2u)));
    CHECK((ctx_val(GM_NATIVE_R_028C70_CB_COLOR0_FDCC_CONTROL) &
           GM_NATIVE_CB_FDCC_COMPRESSION_MODE(3u)) == 0u);
    CHECK(gm_native_gfx_encode_fdcc_control(true, false, 8u, GM_NATIVE_CB_FDCC_MAX_COM_128B, -1) ==
          (GM_NATIVE_CB_FDCC_MAX_UCOM_256B |
           GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(GM_NATIVE_CB_FDCC_MAX_COM_128B) |
           GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD |
           GM_NATIVE_CB_FDCC_MAX_COMP_FRAGS(3u)));
    CHECK(gm_native_gfx_encode_fdcc_control(true, false, 1u, GM_NATIVE_CB_FDCC_MAX_COM_128B, -1) ==
          (GM_NATIVE_CB_FDCC_MAX_UCOM_256B |
           GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(GM_NATIVE_CB_FDCC_MAX_COM_128B) |
           GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD |
           GM_NATIVE_CB_FDCC_MAX_COMP_FRAGS(0u)));
    CHECK(gm_native_gfx_encode_fdcc_control(true, false, 4u, GM_NATIVE_CB_FDCC_MAX_COM_128B, 0) ==
          GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS);

    /* Tiled depth/stencil target must reject non-64KiB-aligned Z or stencil VA. */
    gm_native_gfx_depth_target_t dt = {};
    dt.format = GM_NATIVE_FMT_DEPTH32F_S8;
    dt.width = 64u;
    dt.height = 64u;
    dt.sample_count = 1u;
    dt.z_swizzle_mode = 3u;
    dt.s_swizzle_mode = 3u;
    dt.hiz_enabled = false;
    dt.z_compress_disable = true;
    dt.s_compress_disable = true;

    dt.z_gpu_va = 0x40001000ull;
    dt.stencil_gpu_va = 0x40010000ull;
    CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &dt));

    dt.z_gpu_va = 0x40010000ull;
    dt.stencil_gpu_va = 0x40021000ull;
    CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &dt));

    /* Valid 64KiB-aligned D32F_S8 emits DB_DEPTH_VIEW1=0, compress-disable, and FORCE_STENCIL_READ
     * (FORCE_STENCIL_VALID is gated in set_depth_stencil_state on MSAA stencil pass != depth_fail). */
    dt.stencil_gpu_va = 0x40020000ull;
    CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
    CHECK(ctx_val(GM_NATIVE_R_028008_DB_DEPTH_VIEW1) == 0u);
    CHECK(ctx_val(GM_NATIVE_R_028000_DB_RENDER_CONTROL) ==
          (GM_NATIVE_DB_RC_DEPTH_COMPRESS_DIS | GM_NATIVE_DB_RC_STENCIL_COMPRESS_DIS));
    CHECK(ctx_val(GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE) ==
          GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ);

    /* Depth-only D32F clears FORCE_STENCIL_VALID while keeping FORCE_STENCIL_READ. */
    dt.format = GM_NATIVE_FMT_DEPTH32_FLOAT;
    dt.stencil_gpu_va = 0ull;
    CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
    CHECK(ctx_val(GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE) ==
          GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ);
    dt.mip_level = 3u;
    CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
    CHECK(ctx_val(GM_NATIVE_R_028008_DB_DEPTH_VIEW1) == 3u << 26); /* bits 24 and 25 are the read-only flags */

    /* GFX12 SW_256KB_2D (swizzle_mode=4) requires 256 KiB alignment on depth and color targets. */
    CHECK(gm_native_gfx12_swizzle_align_mask(0u) == 0ull);
    CHECK(gm_native_gfx12_swizzle_align_mask(1u) == 0xFFull);
    CHECK(gm_native_gfx12_swizzle_align_mask(2u) == 0xFFFull);
    CHECK(gm_native_gfx12_swizzle_align_mask(3u) == 0xFFFFull);
    CHECK(gm_native_gfx12_swizzle_align_mask(4u) == 0x3FFFFull);
    dt.z_swizzle_mode = 4u;
    dt.z_gpu_va = 0x40010000ull; /* 64 KiB only -> must reject */
    CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &dt));
    dt.z_gpu_va = 0x40040000ull; /* 256 KiB aligned -> must accept */
    CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));

    /* MtlHeapAllocator aligns automatic allocations to absolute GPU VA and rejects misaligned placement. */
    MtlHeapAllocator ha;
    std::string herr;
    CHECK(ha.init(1024ull * 1024ull, 0x40010000ull, MtlStorageMode::Private,
                  MtlCpuCacheMode::DefaultCache, MtlHeapType::Automatic, herr) == MtlStatus::Ok);
    uint64_t aoff = 0ull, ahdl = 0ull;
    CHECK(ha.alloc_automatic(262144ull, 262144ull, aoff, ahdl, herr) == MtlStatus::Ok);
    CHECK(((0x40010000ull + aoff) & 0x3FFFFull) == 0ull);
    MtlHeapAllocator hp;
    CHECK(hp.init(1024ull * 1024ull, 0x40010000ull, MtlStorageMode::Private,
                  MtlCpuCacheMode::DefaultCache, MtlHeapType::Placement, herr) == MtlStatus::Ok);
    CHECK(hp.alloc_placement(0ull, 262144ull, 262144ull, ahdl, herr) == MtlStatus::InvalidArgument);
    return 0;
}

int main() {
    if (test_heap_desc_and_buffer_align() != 0) return 1;
    if (test_heap_automatic_coalesce() != 0) return 1;
    if (test_heap_placement_and_aliasing() != 0) return 1;
    if (test_timeline_event_and_fence() != 0) return 1;
    if (test_depth24_msaa_resolve_and_gfx_packets() != 0) return 1;
    std::printf("PASS: test_native_m5_heap_sync_gfx (all 5 groups)\n");
    return 0;
}
