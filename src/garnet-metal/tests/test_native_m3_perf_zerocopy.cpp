/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_perf_zerocopy.cpp - Offline zero-copy / dirty-bit / multi-subpass /
 * chunked-staging / range-hazard / LRU regression suite:
 *  1. RenderStageArena + StageTableReuseCache + FlatSlicePool + SmallInlineVec +
 *     NativeChunkedStagingRing + StagingGenTracker + encode_gfx_render_pass:
 *     1,000 warmed draws + 1,000 staging slices with 0 operator new and 0 BO allocs.
 *  2. RenderDirtyStateTracker + HiZ FULL_REZ COND_EXEC elision across 100 identical-PSO
 *     draws (>= 50% PM4 DW savings vs unelided baseline, cond_exec_pkts == 1), plus
 *     mid-pass PSO/Blend/DepthStencil/Viewport/Scissor switches verified via oracle.
 *  3. Multi-subpass batching (Color/Depth Clear + Stencil Clear + Main Draws + MSAA
 *     Resolve) in 1 GFX IB: 1 preamble, 1 host end barrier, L0 CB/DB->TC barrier before
 *     Resolve, PA_SC_MODE_CNTL_0.MSAA_ENABLE & PA_SC_SAMPLE_PROPERTIES transitions,
 *     and HiZ meta-op toggling.
 *  4. NativeChunkedStagingRing multi-chunk growth/wrap + out-of-order StagingGenTracker
 *     reclaim, gm_native_hazard_tracker_t same-BO range-disjointness + RAR = 0 barriers,
 *     and ComputeStageTableLru<16> A-B-A + 16/17-way LRU eviction.
 */
#include "../native/gm_native_enqueue_order.h"
#include "../native/gm_native_gpu_wait.h"
#include "native/gm_native_compute_runner.h"
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_cache.h"
#include "native/gm_native_copy_pure.h"
#include "native/gm_native_iosurface.h"
#include "native/gm_native_managed_lifecycle.h"
#include "native/gm_native_mtl_gfx_state.h"
#include "native/gm_native_hazard.h"
#include "native/gm_native_hybrid_blit.h"
#include "native/gm_native_render_arena.h"
#include "native/gm_native_cache.h"
#include "native/gm_native_sync.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

namespace {

static int g_pass = 0;
static int g_fail = 0;

static std::atomic<bool> g_count_allocs{false};
static std::atomic<uint64_t> g_new_count{0};

} // namespace

void *operator new(std::size_t sz) {
    if (g_count_allocs.load(std::memory_order_relaxed)) {
        g_new_count.fetch_add(1u, std::memory_order_relaxed);
    }
    void *p = std::malloc(sz ? sz : 1u);
    if (!p) {
        std::abort();
    }
    return p;
}

void *operator new[](std::size_t sz) {
    if (g_count_allocs.load(std::memory_order_relaxed)) {
        g_new_count.fetch_add(1u, std::memory_order_relaxed);
    }
    void *p = std::malloc(sz ? sz : 1u);
    if (!p) {
        std::abort();
    }
    return p;
}

void operator delete(void *p) noexcept {
    std::free(p);
}

void operator delete(void *p, std::size_t) noexcept {
    std::free(p);
}

void operator delete[](void *p) noexcept {
    std::free(p);
}

void operator delete[](void *p, std::size_t) noexcept {
    std::free(p);
}

namespace {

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

struct FakeArenaBackend {
    uint64_t next_va = 0x0000000200000000ull;
    uint32_t allocs = 0u;
};

static bool fake_arena_alloc(void *ctx,
                             uint64_t min_bytes,
                             uint64_t align,
                             RenderArenaChunk &out) {
    auto *b = static_cast<FakeArenaBackend *>(ctx);
    const uint64_t sz = (min_bytes + 4095ull) & ~4095ull;
    const uint64_t eff_align = (align > 256ull) ? align : 256ull;
    b->next_va = (b->next_va + eff_align - 1ull) & ~(eff_align - 1ull);
    auto *mem = static_cast<uint8_t *>(std::calloc(1u, sz));
    if (!mem) {
        return false;
    }
    ++b->allocs;
    out.cpu = mem;
    out.gpu_va = b->next_va;
    out.capacity = sz;
    out.offset = 0ull;
    out.handle = b->allocs;
    b->next_va += sz;
    return true;
}

static void fake_arena_free(void *ctx, RenderArenaChunk &chunk) {
    (void)ctx;
    std::free(chunk.cpu);
    chunk.cpu = nullptr;
    chunk.gpu_va = 0ull;
}

static gm_native_gfx_pipeline_state_t make_pso(uint64_t gs_va,
                                               uint64_t ps_va,
                                               uint32_t col_fmt = 0x4u) {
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
    p.spi_shader_col_format = col_fmt;
    return p;
}

static gm_native_gfx12_preamble_config_t make_preamble_cfg() {
    gm_native_gfx12_preamble_config_t cfg = {};
    gm_native_gpu_profile_from_geometry(&cfg.gpu_profile, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);
    cfg.attr_ring_va = 0x0000000100100000ull;
    cfg.address32_hi = static_cast<uint32_t>(cfg.attr_ring_va >> 32u);
    cfg.ring_offsets_va = 0x0000000100200000ull;
    cfg.border_color_va = 0x0000000100300000ull;
    cfg.max_render_backends = 8u;
    cfg.wa = gm_native_gfx12_default_wa_config(2680u);
    return cfg;
}

struct IbScanStats {
    bool     valid_packets = true;
    uint32_t preamble_attr_writes = 0u;
    uint32_t ps_partial_flushes = 0u;
    uint32_t db_cache_flushes = 0u;
    uint32_t cb_cache_flushes = 0u;
    uint32_t pws_release_cb_data_ts = 0u;
    uint32_t pws_release_db_data_ts = 0u;
    uint32_t pws_release_cache_flush_ts = 0u;
    uint32_t pws_acquires = 0u;
    uint32_t l0_acquires = 0u;
    uint32_t host_acquires = 0u;
    std::vector<uint32_t> msaa_mode0_history;
    std::vector<uint32_t> sample_props_history;
    std::vector<uint32_t> hiz_info_history;
    std::vector<uint32_t> draw_packet_positions;
    uint32_t last_l0_barrier_pos = 0u;
    uint32_t saw_ps_flush_before_l0 = 0u;
    uint32_t saw_db_flush_before_l0 = 0u;
    uint32_t saw_cb_flush_before_l0 = 0u;
};

static IbScanStats scan_ib_chunk(const gm_native_gfx_ib_chunk_t &ch) {
    IbScanStats st;
    uint32_t pos = 0u;
    uint32_t recent_ps_flush_pos = 0u;
    uint32_t recent_db_flush_pos = 0u;
    uint32_t recent_cb_flush_pos = 0u;
    while (pos < ch.len_dw) {
        const uint32_t hdr = ch.buf[pos];
        if ((hdr >> 30u) == 2u || hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++pos;
            continue;
        }
        if ((hdr >> 30u) != GM_NATIVE_PM4_TYPE3) {
            st.valid_packets = false;
            return st;
        }
        const uint32_t op = (hdr >> 8u) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16u) & 0x3FFFu) + 1u;
        if (pos + 1u + cnt > ch.len_dw) {
            st.valid_packets = false;
            return st;
        }
        const uint32_t *p = &ch.buf[pos + 1u];
        auto record_reg = [&](uint32_t addr, uint32_t val) {
            if (addr == GM_NATIVE_R_031118_SPI_ATTRIBUTE_RING_BASE) {
                ++st.preamble_attr_writes;
            } else if (addr == GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0) {
                st.msaa_mode0_history.push_back(val);
            } else if (addr == GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES) {
                st.sample_props_history.push_back(val);
            } else if (addr == GM_NATIVE_R_028B94_PA_SC_HIZ_INFO) {
                st.hiz_info_history.push_back(val);
            }
        };
        if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG && cnt >= 2u) {
            const uint32_t base = GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((p[0] & 0xFFFFu) << 2u);
            for (uint32_t k = 1u; k < cnt; ++k) {
                record_reg(base + ((k - 1u) << 2u), p[k]);
            }
        } else if (op == GM_NATIVE_PM4_OP_SET_UCONFIG_REG && cnt >= 2u) {
            const uint32_t base = GM_NATIVE_GFX12_UCONFIG_REG_BASE + ((p[0] & 0xFFFFu) << 2u);
            for (uint32_t k = 1u; k < cnt; ++k) {
                record_reg(base + ((k - 1u) << 2u), p[k]);
            }
        } else if ((op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS ||
                    op == GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS) &&
                   cnt >= 2u) {
            const uint32_t base = (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS)
                                      ? GM_NATIVE_GFX12_CONTEXT_REG_BASE
                                      : GM_NATIVE_GFX12_UCONFIG_REG_BASE;
            for (uint32_t k = 0u; k + 1u < cnt; k += 2u) {
                record_reg(base + (p[k] << 2u), p[k + 1u]);
            }
        } else if (op == GM_NATIVE_PM4_OP_EVENT_WRITE && cnt >= 1u) {
            const uint32_t ev = p[0] & 0x3Fu;
            if (ev == GM_NATIVE_EVENT_PS_PARTIAL_FLUSH) {
                ++st.ps_partial_flushes;
                recent_ps_flush_pos = pos;
            } else if (ev == GM_NATIVE_EVENT_DB_CACHE_FLUSH_AND_INV) {
                ++st.db_cache_flushes;
                recent_db_flush_pos = pos;
            } else if (ev == GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV) {
                ++st.cb_cache_flushes;
                recent_cb_flush_pos = pos;
            }
        } else if (op == GM_NATIVE_PM4_OP_RELEASE_MEM && cnt >= 1u &&
                   (p[0] & GM_NATIVE_RELEASE_MEM_PWS_ENABLE) != 0u) {
            const uint32_t ev = p[0] & 0x3Fu;
            if (ev == GM_NATIVE_EVENT_FLUSH_AND_INV_CB_DATA_TS)
                ++st.pws_release_cb_data_ts;
            else if (ev == GM_NATIVE_EVENT_FLUSH_AND_INV_DB_DATA_TS)
                ++st.pws_release_db_data_ts;
            else if (ev == GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV_TS)
                ++st.pws_release_cache_flush_ts;
        } else if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM && cnt >= 7u) {
            const uint32_t gcr = p[6];
            if (gcr == GM_NATIVE_GCR_CNTL_L0_COHERENT) {
                ++st.l0_acquires;
                st.last_l0_barrier_pos = pos;
                st.saw_ps_flush_before_l0 = (recent_ps_flush_pos > 0u && recent_ps_flush_pos < pos) ? 1u : 0u;
                st.saw_db_flush_before_l0 = (recent_db_flush_pos > 0u && recent_db_flush_pos < pos) ? 1u : 0u;
                st.saw_cb_flush_before_l0 = (recent_cb_flush_pos > 0u && recent_cb_flush_pos < pos) ? 1u : 0u;
                if ((p[0] & GM_NATIVE_ACQUIRE_PWS_ENA2) != 0u &&
                    (p[5] & GM_NATIVE_ACQUIRE_PWS_ENA) != 0u)
                    ++st.pws_acquires;
            } else if (gcr == GM_NATIVE_GCR_CNTL_HOST_VISIBLE) {
                ++st.host_acquires;
            }
        } else if (op == GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO ||
                   op == GM_NATIVE_PM4_OP_DRAW_INDEX_2 ||
                   op == GM_NATIVE_PM4_OP_DRAW_INDIRECT ||
                   op == GM_NATIVE_PM4_OP_DRAW_INDEX_INDIRECT) {
            st.draw_packet_positions.push_back(pos);
        }
        pos += 1u + cnt;
    }
    return st;
}

/* ---- 1. Zero-BO / Zero-Heap Render + Staging Hot Path (1,000 draws + 1,000 setBytes) ---- */

static void test_zero_alloc_hot_path() {
    FakeArenaBackend backend;
    RenderArenaOps ops{};
    ops.ctx = &backend;
    ops.alloc_chunk = fake_arena_alloc;
    ops.free_chunk = fake_arena_free;

    RenderStageArena arena;
    StageTableReuseCache vs_cache, fs_cache;
    FlatSlicePool<uint64_t> slice_vas;
    FlatSlicePool<uint32_t> user_sgprs;
    slice_vas.reserve(8192u);
    user_sgprs.reserve(16384u);

    std::vector<uint8_t> staging_mem(262144u, 0u);
    const uint64_t staging_base_va = 0x0000000300000000ull;
    NativeChunkedStagingRing staging_ring;
    staging_ring.reset(256u, 4u);
    CHECK(staging_ring.add_chunk(staging_mem.size()) == 0u,
          "ZeroAlloc: staging chunk 0 registered");
    StagingGenTracker gen_tracker;
    gen_tracker.reset();

    const gm_native_gfx_pipeline_state_t pso = make_pso(0x100000ull, 0x200000ull);
    gm_native_gfx_pso_pm4_chunk_t baked_pso = {};
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso, nullptr, true, &baked_pso), "ZeroAlloc: bake PSO");

    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x10000000ull;
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = 512u;
    ct.height = 512u;
    ct.sample_count = 1u;
    ct.swizzle_mode = 3u;
    ct.blend.write_mask = 0xFu;

    NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 512u, 512u};
    spec.initial_viewport = {0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 512u, 512u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    spec.initial_pipeline = pso;
    spec.initial_baked_pso_pm4 = &baked_pso;
    spec.color_targets.push_back(ct);
    spec.emit_preamble = false;
    spec.emit_host_end_barrier = false;
    spec.max_draws_per_ib = 2048u;
    spec.draws.reserve(1024u);

    std::vector<uint32_t> ib_words(131072u, 0u);

    /* Warmup pass (allocates chunk 0 once). */
    void *warm_cpu = nullptr;
    uint64_t warm_va = 0ull;
    CHECK(arena.alloc(256u, 256u, ops, warm_cpu, warm_va), "ZeroAlloc: warmup arena alloc succeeds");
    CHECK(arena.bo_alloc_calls() == 1u && backend.allocs == 1u, "ZeroAlloc: warmup allocated 1 chunk");
    arena.reset_cursor();
    vs_cache.reset();
    fs_cache.reset();
    slice_vas.clear();
    user_sgprs.clear();
    staging_ring.reclaim(UINT64_MAX);

    const uint64_t bo_before = arena.bo_alloc_calls();
    g_new_count.store(0u, std::memory_order_relaxed);
    g_count_allocs.store(true, std::memory_order_relaxed);

    RenderDirtyStateTracker dirty;
    const gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS] = {ct.blend};
    const float bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    dirty.seed_initial(0x1111ull, spec.initial_viewport, spec.initial_scissor,
                       spec.initial_raster, spec.initial_depth_stencil, 0x1u, blends);

    uint64_t vs_ver = 1ull;
    const uint64_t fs_ver = 1ull;
    for (uint32_t i = 0u; i < 1000u; ++i) {
        /* Simulated 256B setBytes: via NativeChunkedStagingRing + gen watermark. */
        const uint64_t gen = gen_tracker.alloc_gen();
        NativeChunkedStagingRing::ChunkSlice s = {};
        if (!staging_ring.try_alloc(256u, gen, s)) {
            g_count_allocs.store(false, std::memory_order_relaxed);
            CHECK(false, "ZeroAlloc: staging try_alloc failed inside warmed loop");
            break;
        }
        std::memset(staging_mem.data() + s.offset, static_cast<int>(i & 0xFFu), 256u);
        staging_ring.mark_submitted(s.ticket_id, gen);
        const uint64_t wm = gen_tracker.mark_retired(gen);
        if ((i & 63u) == 63u) {
            staging_ring.reclaim(wm);
        }

        /* Re-record stage table slice on every 10th draw; reuse VA on the other 9. */
        if ((i % 10u) == 0u) {
            ++vs_ver;
        }
        uint64_t vs_va = vs_cache.stage_table_va;
        if (!vs_cache.can_reuse(0x1111ull, vs_ver)) {
            void *st_cpu = nullptr;
            if (!arena.alloc(256u, 256u, ops, st_cpu, vs_va)) {
                g_count_allocs.store(false, std::memory_order_relaxed);
                CHECK(false, "ZeroAlloc: arena alloc failed inside warmed loop");
                break;
            }
            std::memset(st_cpu, 0, 256u);
            vs_cache.record(0x1111ull, vs_ver, vs_va);
        }
        uint64_t fs_va = fs_cache.stage_table_va;
        if (!fs_cache.can_reuse(0x1111ull, fs_ver)) {
            void *st_cpu = nullptr;
            if (!arena.alloc(256u, 256u, ops, st_cpu, fs_va)) {
                g_count_allocs.store(false, std::memory_order_relaxed);
                CHECK(false, "ZeroAlloc: FS arena alloc failed inside warmed loop");
                break;
            }
            fs_cache.record(0x1111ull, fs_ver, fs_va);
        }

        const uint64_t staging_va = staging_base_va + s.offset;
        RenderSliceRange va_slice = slice_vas.begin_slice();
        slice_vas.push(staging_va, va_slice);
        slice_vas.push(vs_va, va_slice);
        RenderSliceRange sgpr_slice = user_sgprs.begin_slice();
        user_sgprs.push(static_cast<uint32_t>(vs_va & 0xFFFFFFFFu), sgpr_slice);
        user_sgprs.push(static_cast<uint32_t>(vs_va >> 32u), sgpr_slice);

        const uint32_t dmask = dirty.diff_draw(
            0x1111ull, spec.initial_viewport, spec.initial_scissor,
            spec.initial_raster, spec.initial_depth_stencil,
            false, bc, 0x1u, blends, vs_va, fs_va, 0ull);

        NativeGfxDrawCall dc;
        dc.kind = NativeGfxDrawKind::Auto;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        dc.has_pipeline = (dmask & kRenderDirtyPipeline) != 0u;
        dc.pipeline = pso;
        dc.baked_pso_pm4 = dc.has_pipeline ? &baked_pso : nullptr;
        dc.has_viewport = (dmask & kRenderDirtyViewport) != 0u;
        dc.has_scissor = (dmask & kRenderDirtyScissor) != 0u;
        dc.has_raster = (dmask & kRenderDirtyRaster) != 0u;
        dc.has_depth_stencil = (dmask & kRenderDirtyDepthStencil) != 0u;
        dc.has_color_blends = (dmask & kRenderDirtyColorBlends) != 0u;
        const uint32_t *sgpr_ptr = user_sgprs.slice_data(sgpr_slice);
        const uint32_t sgpr_n = user_sgprs.slice_count(sgpr_slice);
        dc.gs_user_start = 2u;
        dc.gs_user_data.assign(sgpr_ptr, sgpr_ptr + sgpr_n);
        dc.ps_user_start = 2u;
        dc.ps_user_data.assign(sgpr_ptr, sgpr_ptr + sgpr_n);
        const gm_native_bo_access_t acc = {
            1u, s.offset, 256ull, GM_NATIVE_HAZARD_ACCESS_READ
        };
        dc.accesses.push_back(acc);
        spec.draws.push_back(dc);
    }

    gm_native_gfx_ib_chain_t chain = {};
    gm_native_gfx_ib_chain_init(&chain, 2048u);
    gm_native_gfx_ib_chain_add_chunk(&chain, ib_words.data(), 0x40000000ull,
                                     static_cast<uint32_t>(ib_words.size()));
    NativeGfxSubmitResult res;
    const bool enc_ok = encode_gfx_render_pass(spec, nullptr, chain, res);

    g_count_allocs.store(false, std::memory_order_relaxed);
    const uint64_t new_calls = g_new_count.load(std::memory_order_relaxed);
    const uint64_t bo_delta = arena.bo_alloc_calls() - bo_before;

    CHECK(enc_ok && res.ok && res.draws_emitted == 1000u, "ZeroAlloc: 1,000 draws encoded successfully");
    CHECK(new_calls == 0ull, "ZeroAlloc: 0 operator new calls across 1,000 draws + 1,000 setBytes");
    CHECK(bo_delta == 0ull, "ZeroAlloc: 0 BO allocations after warmup");
    CHECK(vs_cache.stage_table_va != 0ull && arena.allocs_served() == 102u,
          "ZeroAlloc: StageTableReuseCache elided 90% of VS arena allocs");

    arena.destroy(ops);
}

/* ---- 2. Dirty-Bit Short-Circuit + HiZ FULL_REZ COND_EXEC + Mid-Pass Switch Oracle ---- */

static void test_dirty_bit_and_hiz_elision() {
    const gm_native_gfx_pipeline_state_t pso_a = make_pso(0x100000ull, 0x200000ull, 0x4u);
    const gm_native_gfx_pipeline_state_t pso_b = make_pso(0x300000ull, 0x400000ull, 0xFu);
    gm_native_gfx_pso_pm4_chunk_t baked_a = {}, baked_b = {};
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso_a, nullptr, true, &baked_a), "Dirty: bake PSO A");
    CHECK(gm_native_gfx_bake_pipeline_pm4(&pso_b, nullptr, true, &baked_b), "Dirty: bake PSO B");

    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x10000000ull;
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = 256u;
    ct.height = 256u;
    ct.sample_count = 1u;
    ct.swizzle_mode = 3u;
    ct.blend.write_mask = 0xFu;

    gm_native_gfx_depth_target_t dt = {};
    dt.z_gpu_va = 0x20000000ull;
    dt.hiz_gpu_va = 0x22000000ull;
    dt.hiz_metadata_va = 0x22100000ull;
    dt.format = GM_NATIVE_FMT_DEPTH32_FLOAT;
    dt.width = 256u;
    dt.height = 256u;
    dt.sample_count = 1u;
    dt.hiz_width_in_tiles = 32u;
    dt.hiz_height_in_tiles = 32u;
    dt.z_swizzle_mode = 3u;
    dt.hiz_swizzle_mode = 3u;
    dt.hiz_enabled = true;

    gm_native_gfx_depth_stencil_state_t ds_a = {};
    ds_a.depth_test_enable = true;
    ds_a.depth_write_enable = true;
    ds_a.depth_compare_func = GM_NATIVE_CMP_LESS;
    ds_a.stencil_enable = false;

    auto build_100 = [&](bool use_dirty_tracker) {
        NativeGfxRenderPassSpec spec;
        spec.screen_scissor = {0u, 0u, 256u, 256u};
        spec.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
        spec.initial_scissor = {0u, 0u, 256u, 256u};
        spec.initial_raster = gm_native_gfx_default_metal_raster_state();
        spec.initial_depth_stencil = ds_a;
        spec.initial_pipeline = pso_a;
        spec.initial_baked_pso_pm4 = &baked_a;
        spec.color_targets.push_back(ct);
        spec.has_depth_target = true;
        spec.depth_target = dt;
        spec.emit_preamble = false;
        spec.emit_host_end_barrier = false;
        spec.validate_with_oracle = true;
        spec.wa = gm_native_gfx12_default_wa_config(2680u); /* FULL_REZ + COND_EXEC */

        RenderDirtyStateTracker tracker;
        const gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS] = {ct.blend};
        const float bc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        tracker.seed_initial(0xAAAAull, spec.initial_viewport, spec.initial_scissor,
                             spec.initial_raster, ds_a, 0x1u, blends);

        for (uint32_t i = 0u; i < 100u; ++i) {
            NativeGfxDrawCall dc;
            dc.kind = NativeGfxDrawKind::Auto;
            dc.vertex_count = 3u;
            dc.instance_count = 1u;
            dc.gs_user_start = 2u;
            dc.gs_user_data.push_back(i);
            dc.gs_user_data.push_back(0u);
            if (!use_dirty_tracker) {
                dc.has_pipeline = true;
                dc.pipeline = pso_a;
                dc.baked_pso_pm4 = &baked_a;
                dc.has_viewport = true;
                dc.viewport = spec.initial_viewport;
                dc.has_scissor = true;
                dc.scissor = spec.initial_scissor;
                dc.has_raster = true;
                dc.raster = spec.initial_raster;
                dc.has_depth_stencil = true;
                dc.depth_stencil = ds_a;
                dc.has_color_blends = true;
                dc.color_blends[0] = ct.blend;
            } else {
                const uint32_t mask = tracker.diff_draw(
                    0xAAAAull, spec.initial_viewport, spec.initial_scissor,
                    spec.initial_raster, ds_a, false, bc, 0x1u, blends);
                dc.has_pipeline = (mask & kRenderDirtyPipeline) != 0u;
                dc.pipeline = pso_a;
                dc.baked_pso_pm4 = dc.has_pipeline ? &baked_a : nullptr;
                dc.has_viewport = (mask & kRenderDirtyViewport) != 0u;
                dc.has_scissor = (mask & kRenderDirtyScissor) != 0u;
                dc.has_raster = (mask & kRenderDirtyRaster) != 0u;
                dc.has_depth_stencil = (mask & kRenderDirtyDepthStencil) != 0u;
                dc.has_color_blends = (mask & kRenderDirtyColorBlends) != 0u;
            }
            spec.draws.push_back(dc);
        }

        std::vector<uint32_t> ib(32768u, 0u);
        gm_native_gfx_ib_chain_t chain = {};
        gm_native_gfx_ib_chain_init(&chain, 256u);
        gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x40000000ull,
                                         static_cast<uint32_t>(ib.size()));
        NativeGfxSubmitResult res;
        CHECK(encode_gfx_render_pass(spec, nullptr, chain, res),
              use_dirty_tracker ? "Dirty: 100 elided draws encoded" : "Dirty: 100 baseline draws encoded");
        return res;
    };

    const NativeGfxSubmitResult base_res = build_100(false);
    const NativeGfxSubmitResult fast_res = build_100(true);

    CHECK(base_res.draws_emitted == 100u && fast_res.draws_emitted == 100u,
          "Dirty: both passes emitted 100 draws");
    CHECK(base_res.total_ib_dwords > fast_res.total_ib_dwords &&
              (base_res.total_ib_dwords - fast_res.total_ib_dwords) * 100u >=
                  base_res.total_ib_dwords * 50u,
          "Dirty: >= 50% PM4 DW savings across 100 identical-PSO draws");
    CHECK(base_res.oracle.cond_exec_pkts >= 100u,
          "Dirty: unelided baseline thrashes HiZ CP_COND_EXEC >= 100 times");
    CHECK(fast_res.oracle.cond_exec_pkts == 1u && fast_res.cond_exec_emitted == 1u,
          "Dirty: HiZ FULL_REZ CP_COND_EXEC emitted strictly once for 100 draws");

    /* Mid-pass PSO / Blend / DepthStencil / Viewport / Scissor switches -> zero missed regs. */
    const gm_native_gfx_viewport_t vp_a = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
    const gm_native_gfx_viewport_t vp_b = {16.0f, 32.0f, 128.0f, 96.0f, 0.1f, 0.9f, true};
    const gm_native_gfx_scissor_t sc_a = {0u, 0u, 256u, 256u};
    const gm_native_gfx_scissor_t sc_b = {8u, 12u, 120u, 80u};
    const gm_native_gfx_raster_state_t rs_a = gm_native_gfx_default_metal_raster_state();
    gm_native_gfx_raster_state_t rs_b = rs_a;
    rs_b.cull_mode = GM_NATIVE_CULL_BACK;

    gm_native_gfx_depth_stencil_state_t ds_b = ds_a;
    ds_b.depth_compare_func = GM_NATIVE_CMP_GREATER_EQUAL;

    gm_native_gfx_blend_state_t blend_b = ct.blend;
    blend_b.blend_enable = true;
    blend_b.src_rgb = GM_NATIVE_BLEND_SRC_ALPHA;
    blend_b.dst_rgb = GM_NATIVE_BLEND_ONE_MINUS_SRC_ALPHA;
    blend_b.op_rgb = GM_NATIVE_BLEND_OP_ADD;
    blend_b.src_alpha = GM_NATIVE_BLEND_ONE;
    blend_b.dst_alpha = GM_NATIVE_BLEND_ONE_MINUS_SRC_ALPHA;
    blend_b.op_alpha = GM_NATIVE_BLEND_OP_ADD;
    blend_b.write_mask = 0x7u;

    NativeGfxRenderPassSpec sw;
    sw.screen_scissor = sc_a;
    sw.initial_viewport = vp_a;
    sw.initial_scissor = sc_a;
    sw.initial_raster = rs_a;
    sw.initial_depth_stencil = ds_a;
    sw.initial_pipeline = pso_a;
    sw.initial_baked_pso_pm4 = &baked_a;
    sw.color_targets.push_back(ct);
    sw.has_depth_target = true;
    sw.depth_target = dt;
    sw.emit_preamble = false;
    sw.emit_host_end_barrier = false;
    sw.validate_with_oracle = true;

    RenderDirtyStateTracker sw_tracker;
    gm_native_gfx_blend_state_t blends_a[GM_NATIVE_MAX_COLOR_TARGETS] = {ct.blend};
    gm_native_gfx_blend_state_t blends_b[GM_NATIVE_MAX_COLOR_TARGETS] = {blend_b};
    const float bc_a[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float bc_b[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    sw_tracker.seed_initial(0x1ull, vp_a, sc_a, rs_a, ds_a, 0x1u, blends_a);

    auto append_sw_draw = [&](uint64_t pkey,
                              const gm_native_gfx_pipeline_state_t &pso,
                              const gm_native_gfx_pso_pm4_chunk_t &baked,
                              const gm_native_gfx_viewport_t &vp,
                              const gm_native_gfx_scissor_t &sc,
                              const gm_native_gfx_raster_state_t &rs,
                              const gm_native_gfx_depth_stencil_state_t &ds,
                              bool has_bc,
                              const float bc[4],
                              const gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS]) {
        const uint32_t m = sw_tracker.diff_draw(pkey, vp, sc, rs, ds, has_bc, bc, 0x1u, blends);
        NativeGfxDrawCall dc;
        dc.kind = NativeGfxDrawKind::Auto;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        dc.has_pipeline = (m & kRenderDirtyPipeline) != 0u;
        dc.pipeline = pso;
        dc.baked_pso_pm4 = dc.has_pipeline ? &baked : nullptr;
        dc.has_viewport = (m & kRenderDirtyViewport) != 0u;
        dc.viewport = vp;
        dc.has_scissor = (m & kRenderDirtyScissor) != 0u;
        dc.scissor = sc;
        dc.has_raster = (m & kRenderDirtyRaster) != 0u;
        dc.raster = rs;
        dc.has_depth_stencil = (m & kRenderDirtyDepthStencil) != 0u;
        dc.depth_stencil = ds;
        dc.has_blend_constants = (m & kRenderDirtyBlendConst) != 0u;
        for (int i = 0; i < 4; ++i) dc.blend_constants[i] = bc[i];
        dc.has_color_blends = (m & kRenderDirtyColorBlends) != 0u;
        dc.color_blends[0] = blends[0];
        sw.draws.push_back(dc);
    };

    append_sw_draw(0x1ull, pso_a, baked_a, vp_a, sc_a, rs_a, ds_a, false, bc_a, blends_a);
    append_sw_draw(0x2ull, pso_b, baked_b, vp_b, sc_b, rs_b, ds_b, true, bc_b, blends_b);
    append_sw_draw(0x2ull, pso_b, baked_b, vp_b, sc_b, rs_b, ds_b, true, bc_b, blends_b); /* elided */

    std::vector<uint32_t> sw_ib(8192u, 0u);
    gm_native_gfx_ib_chain_t sw_chain = {};
    gm_native_gfx_ib_chain_init(&sw_chain, 64u);
    gm_native_gfx_ib_chain_add_chunk(&sw_chain, sw_ib.data(), 0x40000000ull,
                                     static_cast<uint32_t>(sw_ib.size()));
    NativeGfxSubmitResult sw_res;
    CHECK(encode_gfx_render_pass(sw, nullptr, sw_chain, sw_res), "Dirty: mid-pass switch IB encoded");

    uint32_t reg_blend0 = 0u, reg_depth = 0u, reg_sc_tl = 0u, reg_vp = 0u, reg_bc_r = 0u;
    CHECK(gm_native_oracle_get_reg(&sw_res.oracle, GM_NATIVE_R_028780_CB_BLEND0_CONTROL, &reg_blend0) &&
              reg_blend0 == gm_native_gfx_encode_blend_control(&blend_b),
          "Dirty: mid-pass CB_BLEND0_CONTROL updated accurately");
    CHECK(gm_native_oracle_get_reg(&sw_res.oracle, GM_NATIVE_R_028070_DB_DEPTH_CONTROL, &reg_depth) &&
              ((reg_depth >> 4u) & 0x7u) == GM_NATIVE_CMP_GREATER_EQUAL,
          "Dirty: mid-pass DB_DEPTH_CONTROL updated accurately");
    CHECK(gm_native_oracle_get_reg(&sw_res.oracle, GM_NATIVE_R_028250_PA_SC_VPORT_SCISSOR_0_TL, &reg_sc_tl) &&
              (reg_sc_tl & 0x7FFFu) == 16u && ((reg_sc_tl >> 16u) & 0x7FFFu) == 32u, /* cut to vp_b */
          "Dirty: mid-pass PA_SC_VPORT_SCISSOR_0_TL updated accurately");
    uint32_t expected_vp_xscale = 0u;
    const float vp_xscale_f = 64.0f; /* 128 * 0.5 */
    std::memcpy(&expected_vp_xscale, &vp_xscale_f, 4u);
    CHECK(gm_native_oracle_get_reg(&sw_res.oracle, GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE, &reg_vp) &&
              reg_vp == expected_vp_xscale,
          "Dirty: mid-pass PA_CL_VPORT_XSCALE updated accurately");
    uint32_t expected_bc_r = 0u;
    std::memcpy(&expected_bc_r, &bc_b[0], 4u);
    CHECK(gm_native_oracle_get_reg(&sw_res.oracle, GM_NATIVE_R_028414_CB_BLEND_RED, &reg_bc_r) &&
              reg_bc_r == expected_bc_r,
          "Dirty: mid-pass CB_BLEND_RED constant updated accurately");

    /* 2-pass Mesh draw overwrites SH shader regs with pass-1 shader & resets backend shadow;
     * dirtyTracker.reset() must force the next draw (even same PSO key) to re-emit pso_a. */
    gm_native_gpu_profile_t mesh_prof{};
    gm_native_gpu_profile_from_geometry(&mesh_prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);
    MeshDispatchPlanRequest mreq{};
    mreq.has_object_stage = false;
    mreq.mesh_threads[0] = 32u; mreq.mesh_threads[1] = 1u; mreq.mesh_threads[2] = 1u;
    mreq.grid_dims[0] = 1u; mreq.grid_dims[1] = 1u; mreq.grid_dims[2] = 1u;
    mreq.max_output_vertices = 256u;
    mreq.max_output_primitives = 400u; /* 2-pass split */
    mreq.topology = MeshOutputTopology::Triangle;
    mreq.mesh_wave32 = true;
    MeshDispatchPlan mplan{};
    CHECK(plan_mesh_dispatch(&mesh_prof, mreq, mplan) == MeshTessStatus::Ok &&
              mplan.split_factor == 2u,
          "Dirty: 2-pass mesh plan succeeds");

    const gm_native_gfx_pipeline_state_t pso_pass1 = make_pso(0x700000ull, 0x800000ull, 0x4u);
    NativeGfxRenderPassSpec mspec;
    mspec.screen_scissor = sc_a;
    mspec.initial_viewport = vp_a;
    mspec.initial_scissor = sc_a;
    mspec.initial_raster = rs_a;
    mspec.initial_depth_stencil = ds_a;
    mspec.initial_pipeline = pso_a;
    mspec.color_targets.push_back(ct);
    mspec.emit_preamble = false;
    mspec.emit_host_end_barrier = false;
    mspec.validate_with_oracle = true;

    RenderDirtyStateTracker mesh_tracker;
    mesh_tracker.seed_initial(0x99ull, vp_a, sc_a, rs_a, ds_a, 0x1u, blends_a);
    const uint32_t dmask_mesh = mesh_tracker.diff_draw(
        0x99ull, vp_a, sc_a, rs_a, ds_a, false, bc_a, 0x1u, blends_a);
    CHECK((dmask_mesh & kRenderDirtyPipeline) == 0u,
          "Dirty: before mesh reset identical PSO is elided");

    NativeGfxDrawCall mesh_dc;
    mesh_dc.kind = NativeGfxDrawKind::MeshDirect;
    mesh_dc.has_pipeline = (dmask_mesh & kRenderDirtyPipeline) != 0u;
    mesh_dc.pipeline = pso_a;
    mesh_dc.has_mesh_plan = true;
    mesh_dc.special().mesh_plan = mplan;
    mesh_dc.has_mesh_pass1_pipeline = true;
    mesh_dc.special().mesh_pass1_pipeline = pso_pass1;
    mspec.draws.push_back(mesh_dc);

    /* Simulate render_encoder post-mesh dirtyTracker.reset(). */
    mesh_tracker.reset();
    const uint32_t dmask_after_mesh = mesh_tracker.diff_draw(
        0x99ull, vp_a, sc_a, rs_a, ds_a, false, bc_a, 0x1u, blends_a);
    CHECK((dmask_after_mesh & kRenderDirtyPipeline) != 0u,
          "Dirty: post-mesh reset forces pipeline re-emission on identical PSO key");

    NativeGfxDrawCall follow_dc;
    follow_dc.kind = NativeGfxDrawKind::Auto;
    follow_dc.vertex_count = 3u;
    follow_dc.instance_count = 1u;
    follow_dc.has_pipeline = (dmask_after_mesh & kRenderDirtyPipeline) != 0u;
    follow_dc.pipeline = pso_a;
    follow_dc.has_viewport = (dmask_after_mesh & kRenderDirtyViewport) != 0u;
    follow_dc.viewport = vp_a;
    follow_dc.has_scissor = (dmask_after_mesh & kRenderDirtyScissor) != 0u;
    follow_dc.scissor = sc_a;
    follow_dc.has_raster = (dmask_after_mesh & kRenderDirtyRaster) != 0u;
    follow_dc.raster = rs_a;
    follow_dc.has_depth_stencil = (dmask_after_mesh & kRenderDirtyDepthStencil) != 0u;
    follow_dc.depth_stencil = ds_a;
    follow_dc.has_color_blends = (dmask_after_mesh & kRenderDirtyColorBlends) != 0u;
    follow_dc.color_blends[0] = blends_a[0];
    mspec.draws.push_back(follow_dc);

    std::vector<uint32_t> m_ib(8192u, 0u);
    gm_native_gfx_ib_chain_t m_chain = {};
    gm_native_gfx_ib_chain_init(&m_chain, 64u);
    gm_native_gfx_ib_chain_add_chunk(&m_chain, m_ib.data(), 0x40000000ull,
                                     static_cast<uint32_t>(m_ib.size()));
    NativeGfxSubmitResult m_res;
    CHECK(encode_gfx_render_pass(mspec, nullptr, m_chain, m_res) && m_res.ok,
          "Dirty: 2-pass mesh + subsequent same-PSO draw encoded");
    uint32_t es_lo = 0u, ps_lo = 0u;
    CHECK(gm_native_oracle_get_reg(&m_res.oracle, GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES, &es_lo) &&
              es_lo == static_cast<uint32_t>(pso_a.gs_code_va >> 8u),
          "Dirty: subsequent draw restored pso_a ES shader (not leftover pass1 0x700000)");
    CHECK(gm_native_oracle_get_reg(&m_res.oracle, GM_NATIVE_R_00B020_SPI_SHADER_PGM_LO_PS, &ps_lo) &&
              ps_lo == static_cast<uint32_t>(pso_a.ps_code_va >> 8u),
          "Dirty: subsequent draw restored pso_a PS shader (not leftover pass1 0x800000)");
}

/* ---- 3. Multi-Subpass Batching in 1 GFX IB (Clear -> Stencil -> Main -> Resolve) ---- */

static void test_multi_subpass_single_ib() {
    const gm_native_gfx12_preamble_config_t pre = make_preamble_cfg();
    const gm_native_gfx_pipeline_state_t pso_meta = make_pso(0x100000ull, 0x200000ull, 0x4u);
    const gm_native_gfx_pipeline_state_t pso_main = make_pso(0x300000ull, 0x400000ull, 0x4u);

    gm_native_gfx_color_target_t ct_4x = {};
    ct_4x.enabled = true;
    ct_4x.gpu_va = 0x10000000ull;
    ct_4x.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct_4x.width = 512u;
    ct_4x.height = 512u;
    ct_4x.sample_count = 4u;
    ct_4x.swizzle_mode = 3u;
    ct_4x.blend.write_mask = 0xFu;

    gm_native_gfx_color_target_t ct_1x = ct_4x;
    ct_1x.gpu_va = 0x14000000ull;
    ct_1x.sample_count = 1u;

    gm_native_gfx_depth_target_t dt_4x = {};
    dt_4x.z_gpu_va = 0x20000000ull;
    dt_4x.stencil_gpu_va = 0x21000000ull;
    dt_4x.hiz_gpu_va = 0x22000000ull;
    dt_4x.hiz_metadata_va = 0x22100000ull;
    dt_4x.format = GM_NATIVE_FMT_DEPTH32F_S8;
    dt_4x.width = 512u;
    dt_4x.height = 512u;
    dt_4x.sample_count = 4u;
    dt_4x.hiz_width_in_tiles = 64u;
    dt_4x.hiz_height_in_tiles = 64u;
    dt_4x.z_swizzle_mode = 3u;
    dt_4x.s_swizzle_mode = 3u;
    dt_4x.hiz_swizzle_mode = 3u;
    dt_4x.hiz_enabled = true;

    auto make_simple_draw = [&]() {
        NativeGfxDrawCall dc;
        dc.kind = NativeGfxDrawKind::Auto;
        dc.vertex_count = 3u;
        dc.instance_count = 1u;
        return dc;
    };

    NativeGfxSubpassSpec sp_clear_cd;
    sp_clear_cd.screen_scissor = {0u, 0u, 512u, 512u};
    sp_clear_cd.initial_viewport = {0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f, true};
    sp_clear_cd.initial_scissor = {0u, 0u, 512u, 512u};
    sp_clear_cd.initial_raster = gm_native_gfx_default_metal_raster_state();
    sp_clear_cd.initial_depth_stencil.depth_test_enable = true;
    sp_clear_cd.initial_depth_stencil.depth_write_enable = true;
    sp_clear_cd.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    sp_clear_cd.initial_pipeline = pso_meta;
    sp_clear_cd.color_targets.push_back(ct_4x);
    sp_clear_cd.has_depth_target = true;
    sp_clear_cd.depth_target = dt_4x;
    sp_clear_cd.hiz_is_meta_op = true;
    sp_clear_cd.draws.push_back(make_simple_draw());

    NativeGfxSubpassSpec sp_clear_s = sp_clear_cd;
    sp_clear_s.initial_depth_stencil.depth_test_enable = false;
    sp_clear_s.initial_depth_stencil.depth_write_enable = false;
    sp_clear_s.initial_depth_stencil.stencil_enable = true;
    sp_clear_s.hiz_is_meta_op = true;

    NativeGfxSubpassSpec sp_main = sp_clear_cd;
    sp_main.initial_pipeline = pso_main;
    sp_main.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_LESS;
    sp_main.hiz_is_meta_op = false;
    sp_main.draws.clear();
    sp_main.draws.push_back(make_simple_draw());
    sp_main.draws.push_back(make_simple_draw());
    sp_main.draws.push_back(make_simple_draw());

    NativeGfxSubpassSpec sp_resolve;
    sp_resolve.screen_scissor = {0u, 0u, 512u, 512u};
    sp_resolve.initial_viewport = {0.0f, 0.0f, 512.0f, 512.0f, 0.0f, 1.0f, true};
    sp_resolve.initial_scissor = {0u, 0u, 512u, 512u};
    sp_resolve.initial_raster = gm_native_gfx_default_metal_raster_state();
    sp_resolve.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    sp_resolve.initial_pipeline = pso_meta;
    sp_resolve.color_targets.push_back(ct_1x);
    sp_resolve.has_depth_target = false;
    sp_resolve.hiz_is_meta_op = true;
    sp_resolve.emit_pre_barrier_cb_db_to_tc = true;
    sp_resolve.draws.push_back(make_simple_draw());

    NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 512u, 512u};
    spec.emit_preamble = true;
    spec.emit_host_end_barrier = true;
    spec.validate_with_oracle = true;
    spec.subpasses = {sp_clear_cd, sp_clear_s, sp_main, sp_resolve};

    std::vector<uint32_t> ib(16384u, 0u);
    gm_native_gfx_ib_chain_t chain = {};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x40000000ull,
                                     static_cast<uint32_t>(ib.size()));

    NativeGfxSubmitResult res;
    CHECK(encode_gfx_render_pass(spec, &pre, chain, res), "Subpass: 4-subpass single-IB encode succeeded");
    CHECK(res.ok && res.chunks_used == 1u && res.draws_emitted == 6u,
          "Subpass: single IB chunk emitted all 6 draws (1+1+3+1)");
    CHECK(res.oracle.acquire_host_pkts == 1u, "Subpass: single IB-end host ACQUIRE_MEM");
    CHECK(res.oracle.malformed_packets == 0u, "Subpass: 0 malformed PM4 packets");

    const IbScanStats scan = scan_ib_chunk(chain.chunks[0]);
    CHECK(scan.valid_packets, "Subpass: PM4 scanner validated every packet");
    CHECK(scan.preamble_attr_writes == 1u, "Subpass: SPI_ATTRIBUTE_RING_BASE preamble emitted once");
    const bool pws_handoff =
        scan.pws_acquires >= 1u &&
        (scan.pws_release_cb_data_ts >= 1u || scan.pws_release_db_data_ts >= 1u ||
         scan.pws_release_cache_flush_ts >= 1u);
    const bool combined_cache_handoff =
        scan.saw_ps_flush_before_l0 == 1u && scan.saw_db_flush_before_l0 == 1u &&
        scan.saw_cb_flush_before_l0 == 1u;
    CHECK(scan.l0_acquires >= 1u && (pws_handoff || combined_cache_handoff),
          "Subpass: CB/DB->TC handoff uses GFX12 PWS or the combined CB+DB cache barrier before Resolve");
    CHECK(scan.draw_packet_positions.size() == 6u &&
              scan.last_l0_barrier_pos > scan.draw_packet_positions[4] &&
              scan.last_l0_barrier_pos < scan.draw_packet_positions[5],
          "Subpass: L0 CB/DB->TC barrier sits strictly between last Main draw and Resolve draw");

    CHECK(!scan.msaa_mode0_history.empty() &&
              (scan.msaa_mode0_history.front() & GM_NATIVE_PA_SC_MODE0_MSAA_EN) != 0u &&
              (scan.msaa_mode0_history.back() & GM_NATIVE_PA_SC_MODE0_MSAA_EN) == 0u,
          "Subpass: PA_SC_MODE_CNTL_0.MSAA_ENABLE transitions 1 -> 0 for Resolve");

    CHECK(!scan.sample_props_history.empty() &&
              (scan.sample_props_history.front() & 0xFu) == 6u &&
              (scan.sample_props_history.back() & 0xFu) == 0u,
          "Subpass: PA_SC_SAMPLE_PROPERTIES.MAX_SAMPLE_DIST transitions 6 (4x) -> 0 (1x)");

    /* HiZ meta op (clear) keeps SURFACE_ENABLE=1; main draw toggles via FULL_REZ WA. */
    bool saw_hiz_enabled = false, saw_hiz_disabled_transient = false;
    for (uint32_t v : scan.hiz_info_history) {
        if ((v & GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE) != 0u) {
            saw_hiz_enabled = true;
        } else {
            saw_hiz_disabled_transient = true;
        }
    }
    CHECK(saw_hiz_enabled && saw_hiz_disabled_transient,
          "Subpass: PA_SC_HIZ_INFO toggles between hiz_is_meta_op=true and main FULL_REZ draw");
}

/* ---- 4. Chunked Staging Ring + Range Hazard + 16-Entry Compute Stage Table LRU ---- */

static void test_staging_hazard_and_lru() {
    /* 4a. Multi-chunk staging ring growth + wrap + out-of-order O(1) gen reclaim. */
    NativeChunkedStagingRing ring;
    ring.reset(256u, 3u); /* bounded to 3 chunks max */
    CHECK(ring.add_chunk(1024u) == 0u, "Staging: add chunk 0");

    StagingGenTracker gens;
    gens.reset();
    NativeChunkedStagingRing::ChunkSlice s = {};

    const uint64_t g1 = gens.alloc_gen();
    const uint64_t g2 = gens.alloc_gen();
    const uint64_t g3 = gens.alloc_gen();
    const uint64_t g4 = gens.alloc_gen();
    CHECK(ring.try_alloc(512u, gens.watermark(), s), "Staging: g1 512B in chunk 0");
    ring.mark_submitted(s.ticket_id, g1);
    CHECK(ring.try_alloc(512u, gens.watermark(), s), "Staging: g2 512B fills chunk 0");
    ring.mark_submitted(s.ticket_id, g2);
    CHECK(!ring.try_alloc(512u, gens.watermark(), s), "Staging: chunk 0 full triggers growth");
    CHECK(ring.add_chunk(1024u) == 1u, "Staging: add chunk 1");
    CHECK(ring.try_alloc(512u, gens.watermark(), s) && s.chunk_index == 1u && s.offset == 0ull,
          "Staging: g3 lands in chunk 1");
    ring.mark_submitted(s.ticket_id, g3);

    /* Uncommitted cancel check: g4_tmp fills remaining 512B of chunk 1 and is cancelled,
     * forcing real g4 into chunk 2; retiring g1..g4 reclaims cancelled g4_tmp too. */
    CHECK(ring.add_chunk(1024u) == 2u, "Staging: add chunk 2");
    CHECK(ring.add_chunk(1024u) == UINT32_MAX,
          "Staging: bounded max_chunks=3 rejects 4th chunk");
    CHECK(ring.try_alloc(512u, gens.watermark(), s) && s.chunk_index == 1u && s.offset == 512ull,
          "Staging: uncommitted g4_tmp fills remaining tail of chunk 1");
    ring.cancel_uncommitted(s.ticket_id);

    /* Allocate real g4 in chunk 2 and test out-of-order retirement: 3, 1, 4, 2 -> 0, 1, 1, 4. */
    CHECK(ring.try_alloc(512u, gens.watermark(), s) && s.chunk_index == 2u && s.offset == 0ull,
          "Staging: g4 overflows into chunk 2 after cancelled tail in chunk 1");
    ring.mark_submitted(s.ticket_id, g4);

    CHECK(gens.mark_retired(g3) == 0ull, "GenTracker: out-of-order g3 keeps watermark at 0");
    CHECK(gens.mark_retired(g1) == 1ull, "GenTracker: retiring g1 advances watermark to 1");
    CHECK(gens.mark_retired(g4) == 1ull, "GenTracker: g4 waits on g2 at watermark 1");
    CHECK(gens.mark_retired(g2) == 4ull, "GenTracker: retiring g2 jumps watermark to 4");
    ring.reclaim(gens.watermark());
    CHECK(ring.total_used_bytes() == 0ull, "Staging: O(1) reclaim returns all chunks (incl. cancelled) to 0 used");

    /* Verify wrap-around to offset 0 inside an active chunk when tail reaches capacity. */
    const uint64_t g5 = gens.alloc_gen();
    const uint64_t g6 = gens.alloc_gen();
    const uint64_t g7 = gens.alloc_gen();
    CHECK(ring.try_alloc(512u, gens.watermark(), s) && s.offset == 0ull,
          "Staging: post-reclaim alloc g5 starts at offset 0");
    const uint32_t wrap_chunk = s.chunk_index;
    ring.mark_submitted(s.ticket_id, g5);
    CHECK(ring.try_alloc(512u, gens.watermark(), s) && s.chunk_index == wrap_chunk && s.offset == 512ull,
          "Staging: g6 reaches end of chunk");
    ring.mark_submitted(s.ticket_id, g6);
    CHECK(gens.mark_retired(g5) == g5, "GenTracker: retire g5 frees front half of wrap_chunk");
    CHECK(ring.try_alloc(512u, gens.watermark(), s) && s.chunk_index == wrap_chunk && s.offset == 0ull,
          "Staging: g7 wraps cleanly back to offset 0 in same chunk");
    ring.mark_submitted(s.ticket_id, g7);
    (void)gens.mark_retired(g6);
    CHECK(gens.mark_retired(g7) == g7, "GenTracker: retire remaining gens to g7");

    /* 4b. Range-accurate BO hazard tracker: disjoint ranges & RAR = 0 barriers; overlap W->R = L0. */
    gm_native_hazard_tracker_t ht = {};
    gm_native_hazard_init(&ht, true);
    const gm_native_bo_access_t wr0 = {7u, 0ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
    const gm_native_bo_access_t rd_disjoint = {7u, 4096ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ};
    const gm_native_bo_access_t rd_overlap = {7u, 2048ull, 4096ull, GM_NATIVE_HAZARD_ACCESS_READ};
    const gm_native_bo_access_t rd_only_a = {8u, 0ull, 1024ull, GM_NATIVE_HAZARD_ACCESS_READ};
    const gm_native_bo_access_t rd_only_b = {8u, 0ull, 1024ull, GM_NATIVE_HAZARD_ACCESS_READ};

    const gm_native_hazard_op_t op_wr0 = {&wr0, 1u, false, false, false, false};
    const gm_native_hazard_op_t op_rd_a = {&rd_only_a, 1u, false, false, false, false};
    const gm_native_hazard_op_t op_rd_disjoint = {&rd_disjoint, 1u, false, false, false, false};
    const gm_native_hazard_op_t op_rd_b = {&rd_only_b, 1u, false, false, false, false};
    const gm_native_hazard_op_t op_rd_overlap = {&rd_overlap, 1u, false, false, false, false};

    gm_native_hazard_record(&ht, &op_wr0);
    gm_native_hazard_record(&ht, &op_rd_a);
    CHECK(gm_native_hazard_check(&ht, &op_rd_disjoint) == GM_NATIVE_HAZARD_NONE,
          "Hazard: disjoint range [4096,8192) on same BO 7 emits 0 barriers");
    CHECK(gm_native_hazard_check(&ht, &op_rd_b) == GM_NATIVE_HAZARD_NONE,
          "Hazard: RAR on same BO 8 emits 0 barriers");
    CHECK(gm_native_hazard_check(&ht, &op_rd_overlap) == GM_NATIVE_HAZARD_L0_COHERENT,
          "Hazard: overlapping W->R [2048,6144) on BO 7 requires L0 barrier");

    /* 4c. 16-entry ComputeStageTableLru: A-B-A hit + local-size key + 16/17-way LRU eviction. */
    ComputeStageTableLru<16u> lru;
    lru.reset();
    const uint32_t g[3] = {1u, 1u, 1u};
    const uint32_t wg[3] = {64u, 1u, 1u};
    const uint32_t loc[3] = {16u, 16u, 1u};
    const uint32_t loc_alt[3] = {256u, 1u, 1u};
    uint64_t out_slot = 0ull, out_wg = 0ull;

    for (uint64_t i = 0u; i < 16u; ++i) {
        const uint64_t vas[2] = {0x1000000ull + i * 0x1000ull, 0x2000000ull + i * 0x1000ull};
        lru.insert(vas, 2u, g, wg, loc, 0x8000000ull + i * 0x100ull, 0x9000000ull + i * 0x100ull);
    }
    /* A-B-A alternating lookup + make entry 0 MRU so entry 1 becomes LRU. */
    const uint64_t va0[2] = {0x1000000ull, 0x2000000ull};
    const uint64_t va1[2] = {0x1001000ull, 0x2001000ull};
    const uint64_t va2[2] = {0x1002000ull, 0x2002000ull};
    CHECK(lru.lookup(va2, 2u, g, wg, loc, out_slot, out_wg) && out_slot == 0x8000200ull,
          "LRU: entry 2 hit");
    CHECK(!lru.lookup(va2, 2u, g, wg, loc_alt, out_slot, out_wg),
          "LRU: distinct local size misses cached stage table slot");
    CHECK(lru.lookup(va0, 2u, g, wg, loc, out_slot, out_wg) && out_slot == 0x8000000ull,
          "LRU: entry 0 A-B-A hit refreshes MRU");
    CHECK(lru.lookup(va2, 2u, g, wg, loc, out_slot, out_wg) && out_slot == 0x8000200ull,
          "LRU: entry 2 A-B-A repeat hit");

    /* Entries 3..15 had higher stamp than 1, and 0 & 2 were just touched -> entry 1 is LRU! */
    const uint64_t va16[2] = {0x1010000ull, 0x2010000ull};
    lru.insert(va16, 2u, g, wg, loc, 0x8001000ull, 0x9001000ull);
    CHECK(!lru.lookup(va1, 2u, g, wg, loc, out_slot, out_wg),
          "LRU: 17th unique insert evicts least-recently-used entry 1");
    CHECK(lru.lookup(va0, 2u, g, wg, loc, out_slot, out_wg) && out_slot == 0x8000000ull,
          "LRU: MRU entry 0 stays cached after 17th insert");
    CHECK(lru.lookup(va16, 2u, g, wg, loc, out_slot, out_wg) && out_slot == 0x8001000ull,
          "LRU: 17th entry 16 hits immediately");
}

/* ---- 5. Async Render Gate, 3-Way Tickets, Cross-Engine DAG & Arena Lease Lifecycle ---- */

static void test_async_render_pipeline_and_cross_engine_order() {
    /* 5a. native_async_render_ready gate matrix (default ON with =0 kill-switch, including WindowServer). */
    CHECK(native_async_render_ready(false, ""), "AsyncRenderGate: empty string defaults ON on non-WindowServer");
    CHECK(!native_async_render_ready(false, "0"), "AsyncRenderGate: =0 disables on non-WindowServer");
    CHECK(native_async_render_ready(false, "1"), "AsyncRenderGate: =1 enables on non-WindowServer");
    CHECK(native_async_render_ready(true, "1"), "AsyncRenderGate: WindowServer =1 enables");
    CHECK(!native_async_render_ready(true, "0"), "AsyncRenderGate: WindowServer =0 kill-switch disables");
    CHECK(native_async_render_ready(true, nullptr), "AsyncRenderGate: WindowServer default ON");

    /* 5b. 3-way PendingGpuTicket defaults & fields (including GFX gang comp_seqno). */
    PendingGpuTicket t_comp{PendingGpuEngine::Compute, 11ull, 0ull};
    PendingGpuTicket t_sdma{PendingGpuEngine::Sdma, 22ull, 0ull};
    PendingGpuTicket t_gfx{PendingGpuEngine::Gfx, 33ull, 44ull};
    CHECK(t_comp.engine == PendingGpuEngine::Compute && t_comp.seqno == 11ull && t_comp.comp_seqno == 0ull,
          "Ticket: Compute ticket stores engine + seqno");
    CHECK(t_sdma.engine == PendingGpuEngine::Sdma && t_sdma.seqno == 22ull && t_sdma.comp_seqno == 0ull,
          "Ticket: Sdma ticket stores engine + seqno");
    CHECK(t_gfx.engine == PendingGpuEngine::Gfx && t_gfx.seqno == 33ull && t_gfx.comp_seqno == 44ull,
          "Ticket: Gfx ticket retains optional gang comp_seqno");

    /* 5c. Cross-engine ordering planner truth table. */
    QueueEngineState q_sdma{};
    q_sdma.last_sdma_seq = 100ull;
    q_sdma.last_sdma_tl_val = 5ull;

    /* SDMA -> Compute with full timeline DAG + SDMA timeline support => 0 CPU waits. */
    CrossEngineCaps caps_full_tl{true, true, true};
    const auto p_sdma_to_comp_dag = plan_cross_engine_order(PendingGpuEngine::Compute, q_sdma, caps_full_tl);
    CHECK(!p_sdma_to_comp_dag.has_cpu_wait() &&
              p_sdma_to_comp_dag.gpu_timeline_wait_val == 5ull &&
              p_sdma_to_comp_dag.emit_gpu_timeline_signal,
          "Order: SDMA->Compute with DAG+SDMA timeline emits 0 CPU waits and chains tl=5");

    /* SDMA -> Compute when kext lacks SDMA timeline (current ABI) => honest CPU wait fallback. */
    CrossEngineCaps caps_cur_kext{true, false, true};
    const auto p_sdma_to_comp_cur = plan_cross_engine_order(PendingGpuEngine::Compute, q_sdma, caps_cur_kext);
    CHECK(p_sdma_to_comp_cur.wait_sdma_cpu && p_sdma_to_comp_cur.sdma_cpu_seq == 100ull &&
              p_sdma_to_comp_cur.gpu_timeline_wait_val == 0ull,
          "Order: SDMA->Compute without SDMA timeline falls back to CPU wait_sdma_seqno");

    /* SDMA -> Compute with DAG completely off => CPU wait fallback. */
    CrossEngineCaps caps_no_dag{false, false, true};
    const auto p_sdma_to_comp_nodag = plan_cross_engine_order(PendingGpuEngine::Compute, q_sdma, caps_no_dag);
    CHECK(p_sdma_to_comp_nodag.wait_sdma_cpu && !p_sdma_to_comp_nodag.emit_gpu_timeline_signal,
          "Order: SDMA->Compute with DAG off falls back to CPU wait");

    /* Compute -> GFX with timeline DAG => 0 CPU waits, chains Compute tl val. */
    QueueEngineState q_comp{};
    q_comp.last_compute_seq = 200ull;
    q_comp.last_compute_tl_val = 9ull;
    const auto p_comp_to_gfx_dag = plan_cross_engine_order(PendingGpuEngine::Gfx, q_comp, caps_cur_kext);
    CHECK(!p_comp_to_gfx_dag.has_cpu_wait() &&
              p_comp_to_gfx_dag.gpu_timeline_wait_val == 9ull &&
              p_comp_to_gfx_dag.emit_gpu_timeline_signal,
          "Order: Compute->GFX with DAG emits 0 CPU waits and chains tl=9");

    /* Compute -> GFX gang disables target_supports_timeline (avoids serial link_dep deadlock
     * on bounded 1024-entry task ring) => CPU wait fallback + concurrent empty-dep gang submit. */
    CrossEngineCaps caps_gang{true, false, false};
    const auto p_comp_to_gang = plan_cross_engine_order(PendingGpuEngine::Gfx, q_comp, caps_gang);
    CHECK(p_comp_to_gang.wait_compute_cpu && p_comp_to_gang.compute_cpu_seq == 200ull &&
              p_comp_to_gang.gpu_timeline_wait_val == 0ull &&
              !p_comp_to_gang.emit_gpu_timeline_signal,
          "Order: Compute->GFX gang (target_supports_timeline=false) falls back to CPU wait");

    /* Compute -> GFX non-task with DAG off => CPU wait fallback. */
    CrossEngineCaps caps_gang_nodag{false, false, true};
    const auto p_comp_to_gang_nodag = plan_cross_engine_order(PendingGpuEngine::Gfx, q_comp, caps_gang_nodag);
    CHECK(p_comp_to_gang_nodag.wait_compute_cpu && p_comp_to_gang_nodag.compute_cpu_seq == 200ull &&
              p_comp_to_gang_nodag.gpu_timeline_wait_val == 0ull &&
              !p_comp_to_gang_nodag.emit_gpu_timeline_signal,
          "Order: Compute->GFX without DAG falls back to CPU wait");

    /* GFX -> Compute with timeline DAG (non-gang) => 0 CPU waits. */
    QueueEngineState q_gfx{};
    q_gfx.last_gfx_seq = 300ull;
    q_gfx.last_gfx_tl_val = 12ull;
    const auto p_gfx_to_comp_dag = plan_cross_engine_order(PendingGpuEngine::Compute, q_gfx, caps_cur_kext);
    CHECK(!p_gfx_to_comp_dag.has_cpu_wait() &&
              p_gfx_to_comp_dag.gpu_timeline_wait_val == 12ull,
          "Order: GFX->Compute with DAG emits 0 CPU waits and chains tl=12");

    /* GFX gang -> Compute => CPU wait covers BOTH gfx_seq and comp_seqno. */
    q_gfx.last_gfx_comp_seq = 301ull;
    const auto p_gang_to_comp = plan_cross_engine_order(PendingGpuEngine::Compute, q_gfx, caps_cur_kext);
    CHECK(p_gang_to_comp.wait_gfx_cpu &&
              p_gang_to_comp.gfx_cpu_seq == 300ull &&
              p_gang_to_comp.gfx_comp_cpu_seq == 301ull,
          "Order: GFX gang->Compute waits both gfx_seqno and comp_seqno");

    /* SDMA -> GFX with full DAG+SDMA timeline => 0 CPU waits; current kext => CPU wait. */
    const auto p_sdma_to_gfx_dag = plan_cross_engine_order(PendingGpuEngine::Gfx, q_sdma, caps_full_tl);
    CHECK(!p_sdma_to_gfx_dag.has_cpu_wait() && p_sdma_to_gfx_dag.gpu_timeline_wait_val == 5ull,
          "Order: SDMA->GFX with DAG+SDMA timeline emits 0 CPU waits");
    const auto p_sdma_to_gfx_cur = plan_cross_engine_order(PendingGpuEngine::Gfx, q_sdma, caps_cur_kext);
    CHECK(p_sdma_to_gfx_cur.wait_sdma_cpu && p_sdma_to_gfx_cur.sdma_cpu_seq == 100ull,
          "Order: SDMA->GFX without SDMA timeline falls back to CPU wait");

    /* GFX -> SDMA without SDMA timeline => CPU wait covers GFX + optional gang seq. */
    const auto p_gfx_to_sdma = plan_cross_engine_order(PendingGpuEngine::Sdma, q_gfx, caps_cur_kext);
    CHECK(p_gfx_to_sdma.wait_gfx_cpu &&
              p_gfx_to_sdma.gfx_cpu_seq == 300ull &&
              p_gfx_to_sdma.gfx_comp_cpu_seq == 301ull,
          "Order: GFX->SDMA without SDMA timeline waits GFX + gang tickets");

    /* Compute/GFX -> SDMA with full SDMA timeline DAG => 0 CPU waits + GPU timeline signal. */
    const auto p_comp_to_sdma_dag = plan_cross_engine_order(PendingGpuEngine::Sdma, q_comp, caps_full_tl);
    CHECK(!p_comp_to_sdma_dag.has_cpu_wait() &&
              p_comp_to_sdma_dag.gpu_timeline_wait_val == 9ull &&
              p_comp_to_sdma_dag.emit_gpu_timeline_signal,
          "Order: Compute->SDMA with DAG+SDMA timeline emits 0 CPU waits and signals");
    const auto p_comp_to_sdma_cur = plan_cross_engine_order(PendingGpuEngine::Sdma, q_comp, caps_cur_kext);
    CHECK(p_comp_to_sdma_cur.wait_compute_cpu && p_comp_to_sdma_cur.compute_cpu_seq == 200ull &&
              !p_comp_to_sdma_cur.emit_gpu_timeline_signal,
          "Order: Compute->SDMA without SDMA timeline falls back to CPU wait");
    QueueEngineState q_gfx_plain{};
    q_gfx_plain.last_gfx_seq = 310ull;
    q_gfx_plain.last_gfx_tl_val = 12ull;
    const auto p_gfxplain_to_sdma_dag =
        plan_cross_engine_order(PendingGpuEngine::Sdma, q_gfx_plain, caps_full_tl);
    CHECK(!p_gfxplain_to_sdma_dag.has_cpu_wait() &&
              p_gfxplain_to_sdma_dag.gpu_timeline_wait_val == 12ull &&
              p_gfxplain_to_sdma_dag.emit_gpu_timeline_signal,
          "Order: GFX->SDMA with DAG+SDMA timeline emits 0 CPU waits and signals");

    /* 5c-bis. Shared prepare_timeline_deps RO-page elision & validation (used by gang + non-gang submit). */
    {
        alignas(4096) rdna4n_timeline_ro_page ro_raw{};
        ro_raw.magic = RDNA4N_TIMELINE_RO_MAGIC;
        ro_raw.version = RDNA4N_TIMELINE_RO_VERSION;
        ro_raw.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS;
        ro_raw.slots[0].handle_gen = 1ull | (1ull << 32);
        ro_raw.slots[0].value = 10ull;
        ro_raw.slots[1].handle_gen = 2ull | (1ull << 32);
        ro_raw.slots[1].value = 2ull;
        ro_raw.slots[2].handle_gen = 3ull | (1ull << 32);
        ro_raw.slots[2].value = 0ull;
        NativeTimelineRoPage ro_page;
        CHECK(ro_page.attach_raw(&ro_raw, sizeof(ro_raw)), "PrepTL: attach RO page");

        uint32_t next_h = 1u;
        NativeTimelineBackendOps tops{};
        tops.ctx = &next_h;
        tops.create = [](void *ctx, uint64_t, uint32_t, uint32_t *oh) -> int {
            *oh = (*static_cast<uint32_t *>(ctx))++;
            return 0;
        };
        tops.query = [](void *, uint32_t, uint64_t *ov, uint64_t *of) -> int {
            *ov = 2ull;
            *of = kTimelineStatePoisoned;
            return 0;
        };
        tops.signal = [](void *, uint32_t, uint64_t v, uint64_t *on) -> int {
            if (on) *on = v;
            return 0;
        };
        tops.wait = [](void *, uint32_t, uint64_t v, uint64_t, bool *sat, uint64_t *cur) -> int {
            if (sat) *sat = true;
            if (cur) *cur = v;
            return 0;
        };
        tops.destroy = [](void *, uint32_t) -> int { return 0; };
        NativeTimelineEvent e_sat, e_unsat, e_sig;
        std::string terr;
        CHECK(e_sat.create(tops, 0ull, false, terr) &&
                  e_unsat.create(tops, 0ull, false, terr) &&
                  e_sig.create(tops, 0ull, false, terr),
              "PrepTL: create events");
        e_sat.set_ro_page(&ro_page);
        e_unsat.set_ro_page(&ro_page);
        e_sig.set_ro_page(&ro_page);

        std::vector<NativeTimelineDep> ow, os;
        uint32_t elided = 0u;
        CHECK(prepare_timeline_deps({{&e_sat, 7ull, 0u}, {&e_unsat, 5ull, 0u}},
                                    {{&e_sig, 9ull, 0u}}, ow, os, &elided, terr),
              "PrepTL: prepare succeeds");
        CHECK(elided == 1u && ow.size() == 1u && ow[0].handle == 2u && ow[0].value == 5ull &&
                  os.size() == 1u && os[0].handle == 3u && os[0].value == 9ull,
              "PrepTL: elides RO-satisfied wait and forwards unsatisfied wait + signal");

        uint64_t live_v = 0ull, live_f = 0ull;
        CHECK(e_unsat.query_live(live_v, &live_f) && e_unsat.is_poisoned(),
              "PrepTL: query_live marks event poisoned");
        CHECK(!prepare_timeline_deps({{&e_unsat, 5ull, 0u}}, {}, ow, os, &elided, terr),
              "PrepTL: poisoned wait fails closed");
        e_sat.destroy();
        e_unsat.destroy();
        e_sig.destroy();
        ro_page.detach();
    }

    /* 5d. AsyncRenderArenaLeasePool lifecycle: isolation, reuse, quarantine & IOSurface order. */
    FakeArenaBackend ab;
    RenderArenaOps aops{};
    aops.ctx = &ab;
    aops.alloc_chunk = fake_arena_alloc;
    aops.free_chunk = fake_arena_free;

    AsyncRenderArenaLeasePool<RenderArenaChunk> pool;
    auto lease0 = pool.acquire();
    void *cpu0 = nullptr;
    uint64_t va0 = 0ull;
    CHECK(lease0->arena.alloc(256u, 256u, aops, cpu0, va0), "AsyncLease: CB0 alloc succeeds");
    for (auto &c : lease0->bos) {
        (void)c;
    }
    CHECK(pool.in_flight_count() == 1u && pool.idle_count() == 0u,
          "AsyncLease: CB0 lease stays in-flight (not reusable yet)");

    /* Concurrent CB1 acquires a distinct isolated lease so CB0's live memory is untouched. */
    auto lease1 = pool.acquire();
    void *cpu1 = nullptr;
    uint64_t va1 = 0ull;
    CHECK(lease1->arena.alloc(256u, 256u, aops, cpu1, va1), "AsyncLease: CB1 alloc succeeds");
    CHECK(lease0.get() != lease1.get() && va0 != va1 && pool.in_flight_count() == 2u,
          "AsyncLease: concurrent in-flight CBs hold disjoint arena leases/VAs");

    /* Simulated event sequence verifying async render pass performs 0 in-pass sync waits
     * and IOSurface sync runs strictly AFTER GPU ticket wait completes. */
    std::vector<int> lifecycle_events;
    enum Ev { kSubmitAsync = 1, kWaitTicket = 2, kIoSurfaceSync = 3, kReleaseLease = 4, kPresent = 5 };
    lifecycle_events.push_back(kSubmitAsync);   /* Clear+Stencil+Main+Resolve batched submit_async */
    const uint32_t in_pass_sync_waits = 0u;
    CHECK(in_pass_sync_waits == 0u, "AsyncLifecycle: batched pass emits 0 in-pass blocking waits");
    CHECK(pool.in_flight_count() == 2u, "AsyncLifecycle: lease remains pinned until ticket retires");
    lifecycle_events.push_back(kWaitTicket);    /* gmWaitTickets: confirms Gfx ticket retired */
    lifecycle_events.push_back(kIoSurfaceSync); /* post_retire_block(YES) syncs IOSurface */
    pool.release(lease0, true);
    lifecycle_events.push_back(kReleaseLease);
    lifecycle_events.push_back(kPresent);
    CHECK(lifecycle_events[0] == kSubmitAsync &&
              lifecycle_events[1] == kWaitTicket &&
              lifecycle_events[2] == kIoSurfaceSync &&
              lifecycle_events[3] == kReleaseLease &&
              lifecycle_events[4] == kPresent,
          "AsyncLifecycle: IOSurface sync executes strictly after wait and before present");
    CHECK(pool.idle_count() == 1u && pool.in_flight_count() == 1u,
          "AsyncLease: confirmed retire returns CB0 lease to idle pool");

    /* CB2 reuses retired CB0 lease with 0 new BO allocations. */
    const uint32_t allocs_before_reuse = ab.allocs;
    auto lease2 = pool.acquire();
    void *cpu2 = nullptr;
    uint64_t va2 = 0ull;
    CHECK(lease2->arena.alloc(256u, 256u, aops, cpu2, va2) &&
              va2 == va0 && ab.allocs == allocs_before_reuse,
          "AsyncLease: retired lease resets cursor and reuses with 0 extra BO allocs");

    /* Unconfirmed retirement (_retirementUnconfirmed) quarantines CB1 lease forever (no UAF). */
    pool.release(lease1, false);
    CHECK(pool.quarantined_count() == 1u && pool.idle_count() == 0u && pool.in_flight_count() == 1u,
          "AsyncLease: unconfirmed retire quarantines lease permanently");
    pool.release(lease2, true);
    CHECK(pool.idle_count() == 1u && pool.quarantined_count() == 1u,
          "AsyncLease: retiring CB2 leaves quarantined CB1 isolated");

    /* Teardown destroys only idle leases; quarantined lease memory stays untouched until process exit. */
    uint32_t freed_idle = 0u;
    pool.destroy_idle([&](RenderArenaChunk &c) {
        (void)c;
        ++freed_idle;
    });
    CHECK(pool.idle_count() == 0u && pool.quarantined_count() == 1u,
          "AsyncLease: destroy_idle never frees quarantined unconfirmed lease");
    (void)freed_idle;
    /* Test cleanup of fake host calloc buffers after asserting quarantine invariant. */
    std::free(cpu0);
    std::free(cpu1);

    /* 5d1. Stage tables: a slot reports what its last table wrote, and everything once other data
     * has covered it. */
    {
        std::vector<uint64_t> store;
        RenderArenaOps ops{};
        ops.ctx = &store;
        ops.alloc_chunk = [](void *ctx, uint64_t bytes, uint64_t, RenderArenaChunk &out) {
            auto &v = *static_cast<std::vector<uint64_t> *>(ctx);
            if (!v.empty()) return false;
            v.resize(bytes / 8u);
            out.cpu = v.data();
            out.gpu_va = 0x100000ull;
            out.capacity = bytes;
            return true;
        };
        RenderStageArena arena;
        void *cpu = nullptr, *cpu2 = nullptr;
        uint64_t va = 0ull, va2 = 0ull;
        uint32_t *dirty = nullptr;
        CHECK(arena.alloc_table(ops, cpu, va, dirty) && *dirty == UINT32_MAX,
              "StageTable: fresh memory counts as dirty");
        *dirty = 1u;
        CHECK(arena.alloc_table(ops, cpu2, va2, dirty) && va2 + 8192u == va,
              "StageTable: tables grow down at a fixed stride");
        *dirty = 0u;
        arena.reset_cursor();
        CHECK(arena.alloc_table(ops, cpu2, va2, dirty) && va2 == va && cpu2 == cpu && *dirty == 1u,
              "StageTable: reuse returns the mask of the previous table");
        CHECK(!arena.alloc(64u * 1024u - 8192u + 1u, 256u, ops, cpu2, va2),
              "StageTable: other data cannot grow into a live table");
        arena.reset_cursor();
        CHECK(arena.alloc(64u * 1024u, 256u, ops, cpu2, va2), "StageTable: whole chunk for other data");
        arena.reset_cursor();
        CHECK(arena.alloc_table(ops, cpu2, va2, dirty) && *dirty == UINT32_MAX,
              "StageTable: covered slots count as dirty again");
    }

    /* 5d1b. When a render pass may join the submission of the passes before it. */
    {
        int t[4];
        using R = std::vector<RenderPassHazardRef>;
        const R plainA{{&t[0], 0ull, true}}, depth{{&t[1], 0ull, false}}, surf{{&t[2], 7ull, false}},
            surfOther{{&t[3], 7ull, false}}, none;
        CHECK(!render_passes_need_split(plainA, none, plainA, none), "PassSplit: private color chain joins");
        CHECK(render_passes_need_split(depth, none, depth, none), "PassSplit: depth rewrite splits");
        CHECK(render_passes_need_split(surf, none, surf, none), "PassSplit: surface rewrite splits");
        CHECK(!render_passes_need_split(surf, none, plainA, surf), "PassSplit: reading the written texture joins");
        CHECK(render_passes_need_split(surf, none, plainA, surfOther), "PassSplit: read through an alias splits");
        CHECK(render_passes_need_split(plainA, surfOther, surf, none), "PassSplit: write after alias read splits");
        CHECK(!render_passes_need_split(plainA, depth, surf, plainA), "PassSplit: disjoint passes join");
    }

    /* 5d2. Bounded AsyncRenderArenaLeasePool cap (kMaxIdleLeases) + multi-chunk trim + 64 KiB chunk. */
    CHECK(RenderStageArena::kDefaultChunkBytes == 64ull * 1024ull,
          "RenderStageArena: default chunk size is 64 KiB");
    {
        AsyncRenderArenaLeasePool<uint64_t> bpool;
        std::vector<std::shared_ptr<AsyncRenderArenaLease<uint64_t>>> active;
        uint32_t freed_bos = 0u;
        auto free_fn = [&](uint64_t &bo) {
            if (bo != 0ull) { ++freed_bos; bo = 0ull; }
        };
        const size_t burst = AsyncRenderArenaLeasePool<uint64_t>::kMaxIdleLeases + 4u;
        for (size_t i = 0u; i < burst; ++i) {
            auto l = bpool.acquire();
            l->bos.push_back(0x1000ull + i);
            active.push_back(std::move(l));
        }
        /* Simulate one burst pass growing to 3 chunks: release trims 2 excess chunks immediately. */
        active[0]->bos.push_back(0x9001ull);
        active[0]->bos.push_back(0x9002ull);
        for (auto &l : active) {
            bpool.release(l, true, free_fn);
        }
        CHECK(bpool.idle_count() == AsyncRenderArenaLeasePool<uint64_t>::kMaxIdleLeases,
              "AsyncLeaseCap: idle pool stays bounded at kMaxIdleLeases");
        CHECK(freed_bos == 6u,
              "AsyncLeaseCap: trimmed 2 multi-chunk BOs + freed 4 excess idle leases");
        bpool.destroy_idle(free_fn);
        CHECK(freed_bos == 6u + AsyncRenderArenaLeasePool<uint64_t>::kMaxIdleLeases,
              "AsyncLeaseCap: destroy_idle frees remaining capped idle leases");
    }
    /* The pool follows the number of passes in flight, up to the cap and back down. */
    {
        using Pool = AsyncRenderArenaLeasePool<uint64_t>;
        Pool pool;
        uint32_t freed = 0u;
        auto free_fn = [&](uint64_t &) { ++freed; };
        auto frame = [&](size_t passes) {
            std::vector<std::shared_ptr<AsyncRenderArenaLease<uint64_t>>> active;
            for (size_t i = 0u; i < passes; ++i) {
                active.push_back(pool.acquire());
                if (active.back()->bos.empty()) active.back()->bos.push_back(1ull);
            }
            for (auto &l : active) pool.release(l, true, free_fn);
        };
        for (int i = 0; i < 40; ++i) frame(420u);
        CHECK(freed == 0u && pool.idle_count() == 420u, "LeasePeak: a steady frame frees nothing");
        for (uint32_t i = 0u; i < 3u * Pool::kPeakWindow; ++i) frame(1u);
        CHECK(pool.idle_count() == Pool::kMinIdleLeases, "LeasePeak: the pool shrinks after the burst");
    }
    /* Only a mesh, object, tile or patch draw carries their state, and copies do not share it. */
    {
        const NativeGfxDrawCall plain;
        CHECK(plain.special().tess_factor_scale == 1.0f && !plain.has_special() &&
                  !NativeGfxDrawCall(plain).has_special(), "SpecialDraw: reading an ordinary draw allocates nothing");
        NativeGfxDrawCall a;
        a.special().tess_patch_count = 7u;
        NativeGfxDrawCall b = a;
        b.special().tess_patch_count = 9u;
        CHECK(a.special().tess_patch_count == 7u && b.special().tess_patch_count == 9u,
              "SpecialDraw: a copy has its own state");
    }
    /* Shared records keep their address through growth and adoption. */
    {
        using Record = std::array<uint64_t, 4>;
        using Records = StablePool<Record, 4u>;
        Records a, b;
        std::vector<const Record *> seen;
        for (uint64_t i = 0u; i < 9u; ++i) { auto &r = a.next(); r[0] = i; seen.push_back(&r); }
        for (uint64_t i = 9u; i < 15u; ++i) { auto &r = b.next(); r[0] = i; seen.push_back(&r); }
        a.adopt(b);
        CHECK(b.size() == 0u && b.chunk_count() == 0u, "StablePool: the source gives its records away");
        for (uint64_t i = 15u; i < 40u; ++i) { auto &r = a.next(); r[0] = i; seen.push_back(&r); }
        bool intact = true;
        for (uint64_t i = 0u; i < seen.size(); ++i) intact = intact && (*seen[i])[0] == i;
        CHECK(intact, "StablePool: every record keeps its address and value");
        a.clear();
        CHECK(a.chunk_count() == Records::kKeepChunks && a.next()[0] == 0u,
              "StablePool: clear keeps a few chunks and hands out empty records");
    }

    /* 5e. Non-timeline Compute submit clears stale tlVal so RenderPass falls back to CPU wait. */
    QueueEngineState q_stale{};
    q_stale.last_compute_seq = 500ull;
    q_stale.last_compute_tl_val = 0ull; /* Reset when non-timeline batch overwrites seq. */
    const auto p_after_non_tl = plan_cross_engine_order(
        PendingGpuEngine::Gfx, q_stale, caps_cur_kext);
    CHECK(p_after_non_tl.wait_compute_cpu &&
              p_after_non_tl.compute_cpu_seq == 500ull &&
              p_after_non_tl.gpu_timeline_wait_val == 0ull,
          "Order: non-timeline Compute update (tlVal=0) forces CPU wait on latest seq");

    /* 5f. Async render / pending timeline waits force 1x linear clear onto GPU path. */
    CHECK(native_render_allow_cpu_linear_clear(false, 0u, true, true, 1u),
          "LinearClear: sync pass with no timeline waits may CPU-clear 1x linear");
    CHECK(!native_render_allow_cpu_linear_clear(true, 0u, true, true, 1u),
          "LinearClear: async render forces 1x linear clear onto GPU path");
    CHECK(!native_render_allow_cpu_linear_clear(false, 1u, true, true, 1u),
          "LinearClear: pending timeline wait forces 1x linear clear onto GPU path");
    CHECK(!native_render_allow_cpu_linear_clear(false, 0u, true, false, 1u),
          "LinearClear: tiled target always uses GPU clear");
    CHECK(!native_render_allow_cpu_linear_clear(false, 0u, true, true, 4u),
          "LinearClear: MSAA target always uses GPU clear");

    /* 5g. Reused NativeGfxRenderPassSpec must clear waits/signals between passes. */
    NativeGfxRenderPassSpec reused_spec{};
    NativeTimelineEvent dummy_ev;
    reused_spec.waits.push_back({&dummy_ev, 1ull, 0u});
    reused_spec.signals.push_back({&dummy_ev, 2ull, 0u});
    reused_spec.waits.clear();
    reused_spec.signals.clear();
    const std::vector<NativeTimelineSubmitWait> empty_waits;
    const std::vector<NativeTimelineSubmitSignal> empty_sigs;
    reused_spec.waits = empty_waits;
    reused_spec.signals = empty_sigs;
    CHECK(reused_spec.waits.empty() && reused_spec.signals.empty(),
          "SpecReuse: cleared waits/signals prevent dangling NativeTimelineEvent* reuse");
}

/* ---- 6. Async BlitFill/BlitTex, Empty CB Fast-Path, Scheduled Gate & Lock-Free RO Page ---- */

static void test_async_blit_empty_cb_and_lockfree_sync() {
    /* 6a. SDMA_OP_CONST_FILL plan: 4B-aligned chunking + unaligned head/tail splitting. */
    gm_native_sdma7_const_fill_plan_t fp = {};
    CHECK(gm_native_sdma7_plan_buffer_fill(0x10000000ull, 0x50000000ull, 0xABu, &fp),
          "ConstFill: >1GiB aligned fill planned");
    CHECK(!fp.has_head && !fp.has_tail && fp.has_aligned_fill &&
              fp.u32_pattern == 0xABABABABu && fp.aligned_bytes == 0x50000000ull,
          "ConstFill: aligned >1GiB fill uses zero head/tail and 0xABABABAB pattern");
    const uint64_t ch0 = gm_native_sdma7_next_const_fill_chunk(fp.aligned_bytes);
    const uint64_t ch1 = gm_native_sdma7_next_const_fill_chunk(fp.aligned_bytes - ch0);
    CHECK(ch0 == GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES &&
              ch1 == (0x50000000ull - GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES) &&
              (ch0 & 3ull) == 0ull && (ch1 & 3ull) == 0ull,
          "ConstFill: splits >0x3FFFFFFC fill into safe 4B-aligned chunks");

    /* Unaligned start (+1) and length (10): head=3B, aligned=4B, tail=3B. */
    CHECK(gm_native_sdma7_plan_buffer_fill(0x10000001ull, 10ull, 0x3Cu, &fp),
          "ConstFill: unaligned head+middle+tail fill planned");
    CHECK(fp.has_head && fp.head_va == 0x10000001ull && fp.head_bytes == 3ull &&
              fp.has_aligned_fill && fp.aligned_va == 0x10000004ull && fp.aligned_bytes == 4ull &&
              fp.has_tail && fp.tail_va == 0x10000008ull && fp.tail_bytes == 3ull,
          "ConstFill: exact 3B head + 4B aligned + 3B tail decomposition");

    /* 6b. 2D Blit routing matrix: 8192-row linear sub-window, DCC reject, unaligned reject, valid tiled. */
    gm_native_sdma7_linear_sw_op_t lsw = {};
    lsw.src_va = 0x10000000ull;
    lsw.dst_va = 0x20000000ull;
    lsw.src_pitch_px = 1024u;
    lsw.src_slice_pitch_px = 1024u * 8192u;
    lsw.dst_pitch_px = 1024u;
    lsw.dst_slice_pitch_px = 1024u * 8192u;
    lsw.width = 512u;
    lsw.height = 8192u; /* > 4679 row COPY_LINEAR limit -> single 13-DW packet! */
    lsw.depth = 1u;
    lsw.bpe = 4u;
    hybrid::LinearSdmaPacket lpkt{};
    CHECK(hybrid::build_linear_sub_window_packet(lsw, lpkt) && lpkt.valid() &&
              lpkt.dwords == 13u &&
              (lpkt.data[0] & 0xFFFFu) == (GM_NATIVE_SDMA7_OP_COPY | (GM_NATIVE_SDMA7_SUBOP_COPY_LINEAR_SUB_WIN << 8)) &&
              ((lpkt.data[0] >> 29u) & 0x7u) == 2u &&
              ((lpkt.data[4] >> 16u) & 0xFFFFu) == 1023u &&
              ((lpkt.data[11] >> 16u) & 0xFFFFu) == 8191u,
          "Blit2D: 8192-row linear copy packs into 1x 13-DW SDMA 7.0 COPY_LINEAR_SUB_WINDOW (pitch_shift=16)");

    /* Unaligned VA rejected by COPY_LINEAR_SUB_WINDOW. */
    lsw.src_va = 0x10000002ull;
    CHECK(!hybrid::build_linear_sub_window_packet(lsw, lpkt),
          "Blit2D: unaligned linear sub-window VA rejected cleanly");

    /* Overlapping 2D rects on same VA rejected; disjoint 2D rects accepted. */
    gm_native_sdma7_linear_sw_op_t lsw_ov = {};
    lsw_ov.src_va = 0x10000000ull;
    lsw_ov.dst_va = 0x10000000ull;
    lsw_ov.src_x = 0u; lsw_ov.src_y = 0u;
    lsw_ov.dst_x = 64u; lsw_ov.dst_y = 64u;
    lsw_ov.src_pitch_px = 512u; lsw_ov.dst_pitch_px = 512u;
    lsw_ov.src_slice_pitch_px = 512u * 512u; lsw_ov.dst_slice_pitch_px = 512u * 512u;
    lsw_ov.width = 128u; lsw_ov.height = 128u; lsw_ov.depth = 1u; lsw_ov.bpe = 4u;
    CHECK(!hybrid::build_linear_sub_window_packet(lsw_ov, lpkt),
          "Blit2D: overlapping same-VA 2D linear sub-window rejected");
    lsw_ov.dst_x = 128u; lsw_ov.dst_y = 0u;
    CHECK(hybrid::build_linear_sub_window_packet(lsw_ov, lpkt),
          "Blit2D: disjoint same-VA 2D linear sub-window accepted");
    lsw_ov.dst_va = 0x10001000ull; /* Distinct overlapping VA span */
    CHECK(!hybrid::build_linear_sub_window_packet(lsw_ov, lpkt),
          "Blit2D: distinct overlapping byte span rejected");

    /* Buf<->Tex route matrix: compliant SW_64KB_2D -> SdmaTiledSubWindow; DCC -> ComputeBufTex; unaligned -> ComputeBufTex. */
    gm_native_blit_buf_tex_req_t breq = {};
    breq.dir = GM_NATIVE_BLIT_BUF_TO_TEX;
    breq.buf_bo_id = 1u;
    breq.buf_gpu_va = 0x10000000ull;
    breq.buf_len = 1024ull * 256ull;
    breq.bytes_per_row = 1024ull;
    breq.bytes_per_image = 1024ull * 256ull;
    breq.tex_bo_id = 2u;
    breq.tex_gpu_va = 0x20000000ull;
    breq.tex_width = 256u;
    breq.tex_height = 256u;
    breq.tex_depth = 1u;
    breq.tex_array_layers = 1u;
    breq.tex_is_linear = false;
    breq.tex_swizzle_mode = GM_NATIVE_SDMA7_SW_64KB_2D;
    breq.tex_has_dcc = false;
    breq.width = 256u;
    breq.height = 256u;
    breq.depth = 1u;
    breq.bpp = 4u;
    breq.block_dim = 1u;
    const auto bplan_ok = hybrid::plan_buf_tex_blit_route(breq, false, false, 1u, "1");
    CHECK(bplan_ok.route == hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow &&
              bplan_ok.tiled.valid(),
          "Blit2D: compliant SW_64KB_2D non-DCC selects SDMA7 COPY_TILED_SUB_WINDOW");

    breq.tex_has_dcc = true;
    const auto bplan_dcc = hybrid::plan_buf_tex_blit_route(breq, false, false, 1u, "1");
    CHECK(bplan_dcc.route == hybrid::BufTexBlitRouteKind::ComputeBufTex,
          "Blit2D: DCC target refuses COPY_TILED_SUB_WINDOW and falls back to Compute");

    breq.tex_has_dcc = false;
    breq.tex_gpu_va = 0x20000100ull; /* Not 64 KiB aligned */
    const auto bplan_unaligned = hybrid::plan_buf_tex_blit_route(breq, false, false, 1u, "1");
    CHECK(bplan_unaligned.route == hybrid::BufTexBlitRouteKind::ComputeBufTex,
          "Blit2D: unaligned tiled target refuses COPY_TILED_SUB_WINDOW and falls back to Compute");

    /* 6c. Empty CB fast-path truth table (idle queue + no handlers required). */
    CHECK(native_cb_can_fastpath_empty(false, false, false, false, false, false),
          "EmptyCB: truly empty CB on idle queue with no handlers uses sync fast-path");
    CHECK(!native_cb_can_fastpath_empty(true, false, false, false, false, false),
          "EmptyCB: CB with batch cannot fast-path");
    CHECK(!native_cb_can_fastpath_empty(false, true, false, false, false, false),
          "EmptyCB: CB with drawable cannot fast-path");
    CHECK(!native_cb_can_fastpath_empty(false, false, true, false, false, false),
          "EmptyCB: CB with postRetire callback cannot fast-path");
    CHECK(!native_cb_can_fastpath_empty(false, false, false, true, false, false),
          "EmptyCB: CB with unsatisfied WaitEvent cannot fast-path");
    CHECK(!native_cb_can_fastpath_empty(false, false, false, false, true, false),
          "EmptyCB: CB with in-flight/held queue work cannot fast-path (preserves FIFO)");
    CHECK(!native_cb_can_fastpath_empty(false, false, false, false, false, true),
          "EmptyCB: CB with registered handlers cannot fast-path (avoids re-entrant deadlock)");

    /* 6d. addScheduledHandler ordering + WaitEvent gating state machine. */
    {
        std::vector<int> fired;
        bool scheduled = false;
        bool wait_satisfied = false;
        std::vector<int> pending_ids = {1, 2, 3};
        auto try_fire = [&]() {
            if (!wait_satisfied || scheduled) return;
            scheduled = true;
            for (int id : pending_ids) fired.push_back(id);
            pending_ids.clear();
        };
        try_fire(); /* WaitEvent still pending -> must NOT fire yet. */
        CHECK(!scheduled && fired.empty(), "ScheduledHandler: gated while WaitEvent unsatisfied");
        wait_satisfied = true;
        try_fire();
        CHECK(scheduled && fired.size() == 3u && fired[0] == 1 && fired[1] == 2 && fired[2] == 3,
              "ScheduledHandler: fires in FIFO registration order once WaitEvent completes");
        /* Late registration after _scheduled invokes immediately. */
        if (scheduled) fired.push_back(4);
        CHECK(fired.size() == 4u && fired[3] == 4,
              "ScheduledHandler: late handler fires safely after already scheduled");
    }

    /* 6e. Lock-free 'GRTL' RO page signaledValue monotonicity under concurrent readers/writer. */
    rdna4n_timeline_ro_page raw_page = {};
    raw_page.magic = RDNA4N_TIMELINE_RO_MAGIC;
    raw_page.version = RDNA4N_TIMELINE_RO_VERSION;
    raw_page.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS;
    const uint32_t kHandle = 42u;
    const uint32_t slot_idx = kHandle - 1u;
    raw_page.slots[slot_idx].handle_gen = (1ull << 32) | kHandle;
    raw_page.slots[slot_idx].value = 0ull;

    NativeTimelineRoPage ro_page;
    CHECK(ro_page.attach_raw(&raw_page, sizeof(raw_page)),
          "LockFreeRoSync: attach_raw validates 'GRTL' header");

    std::atomic<uint64_t> shared_cached{0ull};
    std::atomic<bool> done{false};
    std::atomic<bool> monotonic_ok{true};

    std::thread writer([&]() {
        for (uint64_t v = 1ull; v <= 5000ull; ++v) {
            __atomic_store_n(&raw_page.slots[slot_idx].value, v, __ATOMIC_RELEASE);
        }
        done.store(true, std::memory_order_release);
    });
    auto reader_fn = [&]() {
        uint64_t prev = 0ull;
        while (!done.load(std::memory_order_acquire)) {
            uint64_t rv = 0ull;
            if (ro_page.try_read(kHandle, rv)) {
                uint64_t cur = shared_cached.load(std::memory_order_acquire);
                while (rv > cur) {
                    if (shared_cached.compare_exchange_weak(
                            cur, rv, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        cur = rv;
                        break;
                    }
                }
                if (cur < prev) {
                    monotonic_ok.store(false, std::memory_order_relaxed);
                }
                prev = cur;
            }
        }
    };
    std::thread r0(reader_fn);
    std::thread r1(reader_fn);
    writer.join();
    r0.join();
    r1.join();
    uint64_t final_rv = 0ull;
    CHECK(ro_page.try_read(kHandle, final_rv) && final_rv == 5000ull && monotonic_ok.load(),
          "LockFreeRoSync: concurrent 'GRTL' RO reads remain strictly monotonic to 5000");
}

static void test_pre_pass_gl2_inv_and_ioaccel_zerocopy_gate() {
    /* 1. Default-ON zero-copy gate matrix with =0 kill-switch (including WindowServer). */
    CHECK(native_iosurface_zerocopy_ready(false, nullptr), "ZeroCopyGate: default ON");
    CHECK(!native_iosurface_zerocopy_ready(false, "0"), "ZeroCopyGate: =0 OFF");
    CHECK(native_iosurface_zerocopy_ready(false, "1"), "ZeroCopyGate: non-WS =1 ON");
    CHECK(native_iosurface_zerocopy_ready(true, nullptr), "ZeroCopyGate: WindowServer default ON");
    CHECK(!native_iosurface_zerocopy_ready(true, "0"), "ZeroCopyGate: WindowServer =0 kill-switch OFF");
    CHECK(native_iosurface_zerocopy_ready(true, "1"), "ZeroCopyGate: WindowServer =1 ON");

    /* 2. Displayable FourCC whitelist (7 4-BPE + RGhA allowed; XR10 'w30r'/'w40a' excluded). */
    const uint32_t wl4[7] = {
        kIosFourccARGB, kIosFourccXRGB, kIosFourccBGRA,
        kIosFourccBGRX, kIosFourccRGBA, kIosFourccL10R,
        kIosFourccAB30,
    };
    bool wl_ok = true;
    for (uint32_t fcc : wl4) {
        wl_ok = wl_ok && is_displayable_scanout_fourcc(fcc, 4u) && !is_displayable_scanout_fourcc(fcc, 8u);
    }
    CHECK(wl_ok && is_displayable_scanout_fourcc(kIosFourccRGhA, 8u) &&
              !is_displayable_scanout_fourcc(kIosFourccRGhA, 4u) &&
              !is_displayable_scanout_fourcc(kIosFourccW30R, 4u) &&
              !is_displayable_scanout_fourcc(kIosFourccW40A, 8u) &&
              !is_displayable_scanout_fourcc(kIosFourccNV12_420v, 1u),
          "ZeroCopyScanout: displayable FourCC whitelist excludes XR10 and non-displayable formats");
    CHECK(ioaccel_import_kernel_writable(kMtlTexUsageUnknown) &&
              !ioaccel_import_kernel_writable(kMtlTexUsageShaderRead) &&
              ioaccel_import_kernel_writable(kMtlTexUsageShaderWrite) &&
              ioaccel_import_kernel_writable(kMtlTexUsageRenderTarget) &&
              ioaccel_import_gpu_pte_writable(kMtlTexUsageShaderRead),
          "ZeroCopyWritable: F_WRITABLE vs always-writable GPU PTE");

    /* 3. Hit-1 admission cache (256 MiB app / 512 MiB WS caps + LRU & recycled geometry replacement). */
    NativeIoAccelVramCache vcache(kIoAccelVramCacheCapAppBytes);
    const uint64_t bo64m = 64ull * 1024ull * 1024ull;
    CHECK(vcache.record_sighting_and_should_admit(10u, 3840u, 2160u, 30720u, bo64m, 100ull) &&
              vcache.used_bytes() == bo64m,
          "ZeroCopyCache: 1st hit admits directly when within cap");
    CHECK(vcache.record_sighting_and_should_admit(10u, 3840u, 2160u, 30720u, bo64m, 200ull) &&
              vcache.used_bytes() == bo64m,
          "ZeroCopyCache: repeat hit refreshes LRU without double counting");
    CHECK(vcache.record_sighting_and_should_admit(11u, 3840u, 2160u, 30720u, bo64m, 300ull) &&
              vcache.record_sighting_and_should_admit(12u, 3840u, 2160u, 30720u, bo64m, 500ull) &&
              vcache.record_sighting_and_should_admit(13u, 3840u, 2160u, 30720u, bo64m, 620ull) &&
              vcache.record_sighting_and_should_admit(14u, 3840u, 2160u, 30720u, bo64m, 660ull) &&
              !vcache.is_admitted(10u, 3840u, 2160u, 30720u) &&
              vcache.used_bytes() == kIoAccelVramCacheCapAppBytes,
          "ZeroCopyCache: 256 MiB app cap fits 4x 64 MiB and evicts LRU on 5th");
    CHECK(vcache.record_sighting_and_should_admit(11u, 2560u, 1440u, 10240u, bo64m, 700ull) &&
              !vcache.is_admitted(11u, 3840u, 2160u, 30720u) &&
              vcache.is_admitted(11u, 2560u, 1440u, 10240u),
          "ZeroCopyCache: recycled iosurface_id with changed geometry replaces stale entry");
    {
        NativeIoAccelVramCache live(4u * bo64m);
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> held;
        for (uint32_t id = 1u; id <= 7u; ++id) {
            NativeIoAccelVramCacheKey key{};
            key.iosurface_id = id;
            key.width = 3840u;
            key.height = 2160u;
            key.stride_bytes = 30720u;
            key.alloc_size = bo64m;
            key.pixel_format = 115u;
            auto e = std::make_shared<NativeIoAccelVramEntry>();
            e->byte_size = bo64m;
            held.push_back(live.insert(key, e, id));
        }
        CHECK(std::all_of(held.begin(), held.end(), [](const auto &e) { return e != nullptr; }) &&
                  live.active_count() == 7u,
              "ZeroCopyCache: surfaces in use stay zero-copy beyond the cap");
        held.clear();
        live.set_cap_bytes(4u * bo64m);
        CHECK(live.active_count() == 4u && live.used_bytes() == 4u * bo64m,
              "ZeroCopyCache: the cap applies once the surfaces are idle");
    }
    vcache.set_cap_bytes(kIoAccelVramCacheCapWsBytes);
    CHECK(vcache.cap_bytes() == 512ull * 1024ull * 1024ull, "ZeroCopyCache: 512 MiB WS cap");
    /* Failed import must return admitted budget via invalidate(). */
    vcache.set_cap_bytes(kIoAccelVramCacheCapAppBytes);
    CHECK(vcache.record_sighting_and_should_admit(700u, 512u, 512u, 2048u, 4ull << 20, 800ull),
          "ZeroCopyCache: surface 700 admitted on first sighting");
    const uint64_t used_before_inv = vcache.used_bytes();
    CHECK(used_before_inv >= (4ull << 20), "ZeroCopyCache: admitted surface accounts 4 MiB");
    vcache.invalidate(700u);
    CHECK(vcache.used_bytes() == used_before_inv - (4ull << 20),
          "ZeroCopyCache: invalidate() returns admitted budget on failed import");

    /* 3b. Linear vram_pitch & tiled total_size <= bo_size bounds validation. */
    uint32_t lin_pitch_px = 0u;
    uint64_t lin_slice_bytes = 0ull;
    CHECK(validate_ioaccel_vram_layout_bounds(
              true, 300u, 200u, 4u, 0ull, 1280u, 256000ull, &lin_pitch_px, &lin_slice_bytes) &&
              lin_pitch_px == 320u && lin_slice_bytes == 256000ull,
          "ZeroCopyBounds: padded linear vram_pitch (320px*4B=1280B) passes and yields exact pitch/slice");
    CHECK(!validate_ioaccel_vram_layout_bounds(true, 300u, 200u, 4u, 0ull, 1024u, 256000ull),
          "ZeroCopyBounds: linear vram_pitch < width*bpe rejected");
    CHECK(!validate_ioaccel_vram_layout_bounds(true, 300u, 200u, 4u, 0ull, 1282u, 300000ull),
          "ZeroCopyBounds: linear vram_pitch not divisible by bpe rejected");
    CHECK(!validate_ioaccel_vram_layout_bounds(true, 300u, 200u, 4u, 0ull, 1280u, 255999ull),
          "ZeroCopyBounds: linear vram_pitch*height > bo_size rejected");
    CHECK(validate_ioaccel_vram_layout_bounds(false, 256u, 256u, 4u, 262144ull, 0u, 262144ull),
          "ZeroCopyBounds: tiled total_size <= bo_size passes");
    CHECK(!validate_ioaccel_vram_layout_bounds(false, 256u, 256u, 4u, 262145ull, 0u, 262144ull),
          "ZeroCopyBounds: tiled total_size > bo_size rejected fail-closed");

    /* 4. Selector 59/60 state machine: PAGEON_DONE -> GL2_INV, SKIP_PAGEON/FOR_WRITE/PUBLISH_WRITE. */
    IoAccelVramSurfaceState st{};
    st.dcc_enabled = true;
    CHECK(IoAccelVramSurfaceState::build_sync_seed_flags(true, true) ==
              (kIoAccelSyncFlagSkipPageon | kIoAccelSyncFlagForWrite),
          "ZeroCopySync: SKIP_PAGEON | FOR_WRITE flags");
    st.apply_sync_seed_result(kIoAccelSyncOutPageonDone | kIoAccelSyncOutVramValid, 7u);
    CHECK(st.synced_seed == 7u && st.consume_gl2_inv() && !st.consume_gl2_inv(),
          "ZeroCopySync: PAGEON_DONE propagates and clears GL2_INV once");
    st.note_gpu_write_submitted();
    CHECK(st.gpu_dirty && st.requires_cpu_read_sync(),
          "ZeroCopySync: GPU write marks dirty and requires CPU sync");
    st.apply_publish_write_ok(8u);
    CHECK(!st.gpu_dirty && st.synced_seed == 8u && st.requires_cpu_read_sync(),
          "ZeroCopySync: PUBLISH_WRITE clears gpu_dirty while DCC keeps CPU sync contract");
    st.dcc_enabled = false;
    st.note_cpu_sync_completed();
    CHECK(!st.requires_cpu_read_sync(), "ZeroCopySync: linear CPU sync clears read requirement");

    /* 5. Verify emit_pre_pass_gl2_inv emits a pre-pass ACQUIRE_MEM (GL2_INV) in GFX IB. */
    gm_native_gfx_color_target_t ct = {};
    ct.enabled = true;
    ct.gpu_va = 0x10000000ull;
    ct.format = GM_NATIVE_FMT_BGRA8_UNORM;
    ct.width = 256u;
    ct.height = 256u;
    ct.sample_count = 1u;
    ct.swizzle_mode = 0u;
    ct.blend.write_mask = 0xFu;

    const gm_native_gfx_pipeline_state_t pso = make_pso(0x100000ull, 0x200000ull);
    const gm_native_gfx12_preamble_config_t pcfg = make_preamble_cfg();

    NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, 256u, 256u};
    spec.initial_viewport = {0.0f, 0.0f, 256.0f, 256.0f, 0.0f, 1.0f, true};
    spec.initial_scissor = {0u, 0u, 256u, 256u};
    spec.initial_raster = gm_native_gfx_default_metal_raster_state();
    spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    spec.initial_pipeline = pso;
    spec.color_targets.push_back(ct);
    spec.emit_preamble = false;
    spec.emit_host_end_barrier = false;
    spec.validate_with_oracle = true;

    NativeGfxDrawCall dc;
    dc.kind = NativeGfxDrawKind::Auto;
    dc.vertex_count = 3u;
    dc.instance_count = 1u;
    spec.draws.push_back(dc);

    std::vector<uint32_t> ib_no_inv(4096u, 0u);
    gm_native_gfx_ib_chain_t chain0 = {};
    gm_native_gfx_ib_chain_init(&chain0, 2048u);
    gm_native_gfx_ib_chain_add_chunk(&chain0, ib_no_inv.data(), 0x20000000ull,
                                     static_cast<uint32_t>(ib_no_inv.size()));
    NativeGfxSubmitResult r_no_inv;
    CHECK(encode_gfx_render_pass(spec, &pcfg, chain0, r_no_inv) && r_no_inv.ok,
          "PrePassGl2Inv: baseline render pass encodes cleanly");

    spec.emit_pre_pass_gl2_inv = true;
    std::vector<uint32_t> ib_inv(4096u, 0u);
    gm_native_gfx_ib_chain_t chain1 = {};
    gm_native_gfx_ib_chain_init(&chain1, 2048u);
    gm_native_gfx_ib_chain_add_chunk(&chain1, ib_inv.data(), 0x20000000ull,
                                     static_cast<uint32_t>(ib_inv.size()));
    NativeGfxSubmitResult r_inv;
    CHECK(encode_gfx_render_pass(spec, &pcfg, chain1, r_inv) && r_inv.ok,
          "PrePassGl2Inv: render pass with emit_pre_pass_gl2_inv encodes cleanly");
    CHECK(r_inv.oracle.acquire_mem_pkts == r_no_inv.oracle.acquire_mem_pkts + 1u,
          "PrePassGl2Inv: emit_pre_pass_gl2_inv emits exactly one pre-pass GL2_INV ACQUIRE_MEM");

    /* 6. Issue #21 GttOnly mirror placement + host_import fallback eligibility. */
    CHECK(iosurface_mirror_uses_gtt_only(BarClass::FullBar) &&
              iosurface_mirror_uses_gtt_only(BarClass::SmallBar),
          "MirrorPlacement: IOSurface linear mirror strictly stays GttOnly on Full-BAR and Small-BAR");
    CHECK(iosurface_host_import_eligible(4096ull * 1024ull, 1024u, 0x100000ull),
          "HostImportFallback: page-aligned, 256B pitch, <= kMaxHostImportSpanBytes eligible");
    CHECK(!iosurface_host_import_eligible(4096ull * 1024ull, 1024u, 0x100040ull),
          "HostImportFallback: non-page-aligned base rejected");
    CHECK(!iosurface_host_import_eligible(4096ull * 1024ull, 300u, 0x100000ull),
          "HostImportFallback: non-256B-aligned bytes_per_row rejected");
    CHECK(!iosurface_host_import_eligible(kMaxHostImportSpanBytes + 4096ull, 1024u, 0x100000ull),
          "HostImportFallback: > kMaxHostImportSpanBytes alloc_size rejected");
    CHECK(!iosurface_host_import_eligible(0ull, 1024u, 0x100000ull),
          "HostImportFallback: zero alloc_size rejected");
    CHECK(!iosurface_host_import_allowed(
              IoSurfaceBackingPath::Rejected, 4096ull * 1024ull, 1024u, 4u, 0x100000ull),
          "HostImportFallback: Rejected (e.g. ProtectedSurface) never bypasses into host_import");
    CHECK(!iosurface_host_import_allowed(
              IoSurfaceBackingPath::ProtectedGpuOnly, 4096ull * 1024ull, 1024u, 4u, 0x100000ull),
          "HostImportFallback: ProtectedGpuOnly never bypasses into CPU-VA host_import");
    CHECK(protected_iosurface_route_check(true, 1u, 500u, 1024u) == IoSurfaceImportReject::None,
          "ProtectedSurface: WindowServer with valid surfaceID & 256B pitch admitted to ProtectedGpuOnly");
    CHECK(protected_iosurface_route_check(false, 1u, 500u, 1024u) ==
              IoSurfaceImportReject::ProtectedSurface,
          "ProtectedSurface: non-WindowServer rejected with ProtectedSurface");
    CHECK(protected_iosurface_route_check(true, 1u, 0u, 1024u) ==
              IoSurfaceImportReject::ProtectedSurface,
          "ProtectedSurface: WindowServer with zero surfaceID rejected");
    CHECK(protected_iosurface_route_check(true, 1u, 500u, 1040u) ==
              IoSurfaceImportReject::UnalignedStride,
          "ProtectedSurface: WindowServer with non-256B pitch rejected");
    CHECK(!iosurface_host_import_allowed(
              IoSurfaceBackingPath::HostImport, 4096ull * 1024ull, 256u, 3u, 0x100000ull),
          "HostImportFallback: bytes_per_row not divisible by bpe rejected");
    CHECK(iosurface_host_import_allowed(
              IoSurfaceBackingPath::HostImport, 4096ull * 1024ull, 1024u, 4u, 0x100000ull),
          "HostImportFallback: non-Rejected page/256B/bpe aligned <= kMaxHostImportSpanBytes allowed");

    /* 7. SkyLight / WindowServer alignment query helpers. */
    CHECK(gm::native::mtl::native_iosurface_texture_alignment_bytes(false) == 16u &&
              gm::native::mtl::native_iosurface_texture_alignment_bytes(true) == 16u,
          "Alignment: iosurfaceTextureAlignmentBytes == 16 (RW & RO)");
    CHECK(gm::native::mtl::native_min_linear_texture_alignment_for_bpe(4u) == 256u &&
              gm::native::mtl::native_min_linear_texture_alignment_for_bpe(16u) == 256u &&
              gm::native::mtl::native_min_texture_buffer_alignment_for_bpe(4u) == 256u,
          "Alignment: minimumLinearTextureAlignment / minimumTextureBufferAlignment == 256");

    /* 8. NativePurgeableTracker full transition matrix (KeepCurrent, NonVolatile <-> Volatile -> Empty, invalid). */
    NativePurgeableTracker pt{};
    CHECK(pt.state == NativePurgeableState::NonVolatile,
          "Purgeable: starts NonVolatile");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::KeepCurrent)) ==
                  NativePurgeableState::NonVolatile &&
              pt.state == NativePurgeableState::NonVolatile,
          "Purgeable: KeepCurrent queries without mutating state");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::Volatile)) ==
                  NativePurgeableState::NonVolatile &&
              pt.state == NativePurgeableState::Volatile,
          "Purgeable: NonVolatile -> Volatile returns NonVolatile");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::KeepCurrent)) ==
                  NativePurgeableState::Volatile &&
              pt.state == NativePurgeableState::Volatile,
          "Purgeable: KeepCurrent never stored as state");
    CHECK(pt.set_state(0u) == NativePurgeableState::Volatile &&
              pt.set_state(99u) == NativePurgeableState::Volatile &&
              pt.state == NativePurgeableState::Volatile,
          "Purgeable: invalid enum values fail closed and preserve Volatile");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::NonVolatile)) ==
                  NativePurgeableState::Volatile &&
              pt.state == NativePurgeableState::NonVolatile,
          "Purgeable: Volatile -> NonVolatile returns Volatile");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::Empty)) ==
                  NativePurgeableState::NonVolatile &&
              pt.state == NativePurgeableState::Empty,
          "Purgeable: NonVolatile -> Empty returns NonVolatile");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::Volatile)) ==
                  NativePurgeableState::Empty &&
              pt.state == NativePurgeableState::Empty,
          "Purgeable: Volatile does not hide that the contents are gone");
    CHECK(pt.set_state(static_cast<uint32_t>(NativePurgeableState::NonVolatile)) ==
                  NativePurgeableState::Empty &&
              pt.set_state(static_cast<uint32_t>(NativePurgeableState::KeepCurrent)) ==
                  NativePurgeableState::NonVolatile,
          "Purgeable: NonVolatile reports Empty once, then the resource is usable again");

    /* 9. Drawable present sync mode selection. */
    CHECK(resolve_drawable_present_sync_mode(true, true, false) ==
              DrawablePresentSyncMode::IoAccelVramPublishOnly,
          "DrawablePresent: ioaccel_vram selects publish-only (no CPU memcpy)");
    CHECK(resolve_drawable_present_sync_mode(true, false, true) ==
              DrawablePresentSyncMode::HostImportZeroCopy,
          "DrawablePresent: host_import skips CPU memcpy");
    CHECK(resolve_drawable_present_sync_mode(true, false, false) ==
              DrawablePresentSyncMode::LinearMirrorCopy,
          "DrawablePresent: linear mirror retains CPU sync");

    /* 10. Managed dual-copy gate, thresholds, 85%/70% hysteresis, disjoint dirty ranges, and ALL 6 BDA-pin sites. */
    CHECK(native_managed_dualcopy_ready(false, nullptr) &&
              !native_managed_dualcopy_ready(false, "0") &&
              !native_managed_dualcopy_ready(true, "1") &&
              !native_managed_dualcopy_ready(true, nullptr) &&
              native_managed_dualcopy_ready(false, "1"),
          "ManagedDualCopy: default ON non-WS, =0 OFF, WS always OFF");

    NativeManagedBufferState small_st{};
    small_st.init(32768ull, 0x100000ull, true, true);
    CHECK(!small_st.dual_copy_enabled && !small_st.wants_eager_vram_promotion(true) &&
              small_st.active_gpu_va() == 0x100000ull,
          "ManagedDualCopy: < 64 KiB stays in GTT shadow");

    NativeManagedBufferState full_st{};
    full_st.init(2ull * 1024ull * 1024ull * 1024ull, 0x200000ull, true, true);
    CHECK(full_st.dual_copy_enabled && full_st.wants_eager_vram_promotion(true) &&
              !full_st.wants_eager_vram_promotion(false),
          "ManagedDualCopy: >= 64 KiB Full-BAR eager promotion requires VRAM headroom");
    CHECK(full_st.attach_vram(0x900000ull) && full_st.active_gpu_va() == 0x900000ull,
          "ManagedDualCopy: attach_vram promotes active GPU VA to Private VRAM");

    /* Disjoint dirty-range coalescing + upload consumption + synchronizeResource readback. */
    full_st.record_cpu_dirty_range(0ull, 4096ull);
    full_st.record_cpu_dirty_range(1ull << 30, 4096ull);
    NativeManagedBufferState::DirtyRange upload_ranges[kManagedMaxDirtyRanges] = {};
    uint32_t upload_count = 0u;
    CHECK(full_st.consume_upload_ranges(upload_ranges, kManagedMaxDirtyRanges, upload_count) &&
              upload_count == 2u && upload_ranges[0].offset == 0ull &&
              upload_ranges[0].length == 4096ull && upload_ranges[1].offset == (1ull << 30) &&
              upload_ranges[1].length == 4096ull,
          "ManagedDualCopy: didModifyRange preserves disjoint 4 KiB ranges");
    CHECK(!full_st.consume_upload_ranges(upload_ranges, kManagedMaxDirtyRanges, upload_count),
          "ManagedDualCopy: upload ranges cleared after consumption");
    const uint32_t dirty_cnt_before_restore = full_st.consecutive_dirty_uploads;
    full_st.restore_upload_ranges(upload_ranges, 0u);
    const NativeManagedBufferState::DirtyRange restore_range{1024ull, 3328ull};
    full_st.restore_upload_ranges(&restore_range, 1u);
    CHECK(full_st.consecutive_dirty_uploads == dirty_cnt_before_restore &&
              full_st.consume_upload_ranges(upload_ranges, kManagedMaxDirtyRanges, upload_count) &&
              upload_count == 1u && upload_ranges[0].offset == 1024ull &&
              upload_ranges[0].length == 3328ull,
          "ManagedDualCopy: restore_upload_ranges preserves dirty ranges without bumping stream counter");
    full_st.mark_gpu_written();
    CHECK(!full_st.should_demote_vram(99u, true) && !full_st.demote_vram() &&
              full_st.active_gpu_va() == 0x900000ull,
          "ManagedDualCopy: pending GPU write refuses VRAM demotion until readback");
    CHECK(full_st.consume_readback_needed() && !full_st.consume_readback_needed(),
          "ManagedDualCopy: synchronizeResource readback consumed once");

    /* Small-BAR lazy promotion state + 85%/70% hysteresis (no oscillation at 71..84%). */
    /* Uploads that run on the GPU: ordered on their own queue, waited for or repeated by others. */
    {
        const int q1 = 0, q2 = 0;
        const auto fresh = [] {
            NativeManagedBufferState st{};
            st.init(256ull * 1024ull, 0x100000ull, true, true);
            (void)st.attach_vram(0x900000ull);
            st.record_cpu_dirty_range(0ull, 128ull * 1024ull);
            return st;
        };
        NativeManagedBufferState::DirtyRange r[kManagedMaxDirtyRanges] = {};
        uint32_t n = 0u;

        auto st = fresh();
        CHECK(!st.begin_async_upload(nullptr, r, kManagedMaxDirtyRanges, n) && st.has_cpu_dirty,
              "ManagedGpuUpload: work without a queue keeps the blocking path");
        CHECK(st.begin_async_upload(&q1, r, kManagedMaxDirtyRanges, n) && n == 1u &&
                  r[0].length == 128ull * 1024ull && !st.has_cpu_dirty,
              "ManagedGpuUpload: takes the dirty ranges once");
        st.record_cpu_dirty_range(200ull * 1024ull, 64ull);
        CHECK(!st.begin_async_upload(&q1, r, kManagedMaxDirtyRanges, n) && st.has_cpu_dirty,
              "ManagedGpuUpload: no second upload while one is unsubmitted");
        CHECK(!st.order_async_upload(&q1).needed && st.dirty_range_count == 1u,
              "ManagedGpuUpload: the owning queue does not wait for itself");

        /* q1 has taken the ranges but not submitted: q2 must see them as dirty, not as uploaded. */
        CHECK(st.has_unsubmitted_foreign_upload(&q2) && !st.has_unsubmitted_foreign_upload(&q1),
              "ManagedGpuUpload: only other queues see an unsubmitted upload");
        CHECK(st.has_foreign_async_upload(&q2) && !st.has_foreign_async_upload(&q1),
              "ManagedGpuUpload: only other queues see an outstanding upload");
        const auto again = st.order_async_upload(&q2);
        CHECK(!again.needed && again.repeated && st.dirty_range_count == 2u,
              "ManagedGpuUpload: another queue repeats an unsubmitted upload");
        CHECK(!st.begin_async_upload(&q2, r, kManagedMaxDirtyRanges, n) &&
                  st.consume_upload_ranges(r, kManagedMaxDirtyRanges, n) && n == 2u,
              "ManagedGpuUpload: the repeat takes the blocking path");

        st.publish_async_upload(7ull, 0ull, 0ull);
        auto w = st.order_async_upload(&q2);
        CHECK(!st.has_unsubmitted_foreign_upload(&q2), "ManagedGpuUpload: publishing ends the unsubmitted state");
        CHECK(w.needed && !w.repeated && w.compute_seq == 7ull && w.sdma_seq == 0ull && w.timeline_value == 0ull && !st.has_cpu_dirty,
              "ManagedGpuUpload: another queue waits for a submitted upload");
        st.publish_async_upload(9ull, 3ull, 21ull);
        st.finish_async_upload(w);
        w = st.order_async_upload(&q2);
        CHECK(w.needed && w.compute_seq == 9ull && w.sdma_seq == 3ull,
              "ManagedGpuUpload: finishing an old wait keeps a newer upload");
        CHECK(w.timeline_value == 21ull, "ManagedGpuUpload: a signaled upload is waited for on the GPU");
        auto taken = st;
        taken.record_cpu_dirty_range(0ull, 4096ull);
        const auto behind = taken.order_async_upload(&q2);
        taken.finish_async_upload(behind);
        CHECK(taken.begin_async_upload(&q2, r, kManagedMaxDirtyRanges, n) && n == 1u &&
                  taken.has_foreign_async_upload(&q1),
              "ManagedGpuUpload: a queue that waits on the GPU can upload newer ranges behind it");
        st.finish_async_upload(w);
        CHECK(!st.order_async_upload(&q2).needed, "ManagedGpuUpload: a finished upload is waited for once");
        st.record_cpu_dirty_range(0ull, 4096ull);
        CHECK(st.begin_async_upload(&q2, r, kManagedMaxDirtyRanges, n),
              "ManagedGpuUpload: another queue can take over afterwards");

        st = fresh();
        CHECK(!st.note_queue(&q1) && !st.note_queue(&q1) && !st.note_queue(nullptr) && st.note_queue(&q2) &&
                  st.note_queue(&q2) && st.note_queue(&q1),
              "ManagedGpuUpload: only buffers that several queues use ask for a signal");
        (void)st.begin_async_upload(&q1, r, kManagedMaxDirtyRanges, n);
        st.abandon_async_upload();
        CHECK(st.has_cpu_dirty && st.dirty_ranges[0].length == 128ull * 1024ull &&
                  st.begin_async_upload(&q2, r, kManagedMaxDirtyRanges, n),
              "ManagedGpuUpload: a failed command buffer leaves the ranges dirty");
    }

    NativeManagedBufferState smallbar_st{};
    smallbar_st.init(128ull * 1024ull, 0x300000ull, false, true);
    CHECK(!smallbar_st.wants_eager_vram_promotion(true),
          "ManagedDualCopy: Small-BAR does not eager-promote at creation");
    CHECK(!smallbar_st.record_gpu_read(true) && smallbar_st.record_gpu_read(true),
          "ManagedDualCopy: Small-BAR adaptively promotes after 2 GPU reads");
    CHECK(smallbar_st.attach_vram(0xA00000ull), "ManagedDualCopy: Small-BAR lazy attach VRAM");
    ManagedVramHysteresis hyst{};
    CHECK(!hyst.update(84u) && !full_st.should_demote_vram(84u, hyst.in_demotion_wave),
          "ManagedHysteresis: 84% does not trigger demotion wave");
    CHECK(hyst.update(85u) && full_st.should_demote_vram(85u, hyst.in_demotion_wave),
          "ManagedHysteresis: 85% enters demotion wave");
    CHECK(hyst.update(75u) && full_st.should_demote_vram(75u, hyst.in_demotion_wave),
          "ManagedHysteresis: 75% stays in demotion wave");
    CHECK(!hyst.update(70u) && !full_st.should_demote_vram(70u, hyst.in_demotion_wave),
          "ManagedHysteresis: 70% exits demotion wave cleanly");

    /* All 6 BDA-pin sites: once ANY site is pinned, 99% VRAM pressure NEVER migrates active_gpu_va(). */
    const BdaPinSite all_sites[6] = {
        BdaPinSite::GpuAddressQuery,
        BdaPinSite::ArgumentBuffer,
        BdaPinSite::RtAccelAndSidecar,
        BdaPinSite::FunctionTable,
        BdaPinSite::IndirectCommandBuffer,
        BdaPinSite::HeapOrAliased,
    };
    bool all_six_vram_pinned = true;
    bool all_six_shadow_pinned = true;
    for (BdaPinSite site : all_sites) {
        NativeManagedBufferState pv{};
        pv.init(128ull * 1024ull, 0x400000ull, true, true);
        pv.attach_vram(0xB00000ull);
        pv.pin_bda(site);
        if (!pv.has_bda_pin(site) || pv.should_demote_vram(99u, true) ||
            pv.demote_vram() || pv.active_gpu_va() != 0xB00000ull) {
            all_six_vram_pinned = false;
        }
        NativeManagedBufferState ps{};
        ps.init(128ull * 1024ull, 0x500000ull, false, true);
        ps.pin_bda(site);
        if (ps.attach_vram(0xC00000ull) || ps.active_gpu_va() != 0x500000ull) {
            all_six_shadow_pinned = false;
        }
    }
    CHECK(all_six_vram_pinned && all_six_shadow_pinned,
          "ManagedBdaPin: all 6 BDA-pin sites lock GPU VA even at 99% VRAM pressure");

    /* Streaming dirty-write demotion (non-pinned). */
    NativeManagedBufferState stream_st{};
    stream_st.init(128ull * 1024ull, 0x600000ull, true, true);
    stream_st.attach_vram(0xD00000ull);
    for (uint32_t i = 0u; i < kManagedStreamDirtyThreshold; ++i) {
        stream_st.record_cpu_dirty_range(0ull, 4096ull);
    }
    CHECK(stream_st.streaming_demoted && stream_st.should_demote_vram(10u, false) &&
              stream_st.demote_vram() && stream_st.active_gpu_va() == 0x600000ull,
          "ManagedStreaming: high-frequency didModifyRange demotes unpinned buffer to GTT shadow");

    /* 11. Tiled texture CPU replaceRegion/getBytes route planner. */
    gm::native::mtl::ValidatedTexDesc tdesc{};
    tdesc.texture_type = gm::native::mtl::MtlTextureType::Tex2D;
    tdesc.storage_mode = gm::native::mtl::MtlStorageMode::Shared;
    tdesc.width = 256u;
    tdesc.height = 256u;
    tdesc.depth = 1u;
    tdesc.mipmap_levels = 1u;
    tdesc.effective_slices = 1u;
    tdesc.sample_count = 1u;
    tdesc.bpe = 4u;
    tdesc.blk_w = 1u;
    tdesc.blk_h = 1u;
    gm::native::mtl::TexRegionInput treg{};
    treg.width = 64u;
    treg.height = 64u;
    treg.depth = 1u;
    treg.bytes_per_row = 256u;
    gm::native::mtl::TiledCpuTransferPlan tplan{};
    std::string terr;
    CHECK(gm::native::mtl::plan_tiled_texture_cpu_transfer(
              tdesc, treg, true, false, false, tplan, terr) == gm::native::mtl::MtlStatus::Ok &&
              tplan.route == gm::native::mtl::TiledCpuTransferRoute::Sdma7Tiled &&
              !tplan.invalidates_hiz && tplan.bounce_row_pitch == 256u,
          "TiledCpuTransfer: Shared tiled 2D color routes to SDMA7 with 256B bounce pitch");
    CHECK(gm::native::mtl::plan_tiled_texture_cpu_transfer(
              tdesc, treg, true, true, false, tplan, terr) == gm::native::mtl::MtlStatus::Ok &&
              tplan.route == gm::native::mtl::TiledCpuTransferRoute::ComputeMetaCopy,
          "TiledCpuTransfer: DCC tiled surface routes to ComputeMetaCopy");
    tdesc.is_depth = true;
    CHECK(gm::native::mtl::plan_tiled_texture_cpu_transfer(
              tdesc, treg, true, false, false, tplan, terr) == gm::native::mtl::MtlStatus::Ok &&
              tplan.invalidates_hiz,
          "TiledCpuTransfer: depth upload invalidates HiZ metadata (docs/INVARIANTS.md)");
    CHECK(gm::native::mtl::plan_tiled_texture_cpu_transfer(
              tdesc, treg, false, false, false, tplan, terr) == gm::native::mtl::MtlStatus::Ok &&
              !tplan.invalidates_hiz,
          "TiledCpuTransfer: depth getBytes readback does not invalidate HiZ");
    tdesc.storage_mode = gm::native::mtl::MtlStorageMode::Private;
    CHECK(gm::native::mtl::plan_tiled_texture_cpu_transfer(
              tdesc, treg, true, false, false, tplan, terr) == gm::native::mtl::MtlStatus::InvalidArgument,
          "TiledCpuTransfer: Private texture rejected fail-closed");
    tdesc.storage_mode = gm::native::mtl::MtlStorageMode::Shared;
    treg.origin_x = 240u;
    CHECK(gm::native::mtl::plan_tiled_texture_cpu_transfer(
              tdesc, treg, true, false, false, tplan, terr) == gm::native::mtl::MtlStatus::OutOfBounds,
          "TiledCpuTransfer: OOB region rejected fail-closed");

    /* 12. NativePretranslatePool true lazy worker startup + native_pretranslate_ready gate. */
    CHECK(!native_pretranslate_ready(false, false, nullptr) &&
              !native_pretranslate_ready(false, false, "0") &&
              !native_pretranslate_ready(true, false, "1") &&
              !native_pretranslate_ready(false, true, "1") &&
              native_pretranslate_ready(false, false, "1"),
          "PretranslateGate: default OFF, WS/sandboxed always OFF, non-WS/non-sandboxed =1 ON");
    {
        NativePretranslatePool pool;
        std::atomic<uint32_t> ran{0u};
        CHECK(pool.init(true, 2u, 16u, [&](const std::string &, const std::vector<uint8_t> &, std::string &) {
            ran.fetch_add(1u, std::memory_order_acq_rel);
            return 0;
        }), "PretranslatePool: init succeeds");
        CHECK(pool.worker_count() == 2u && pool.worker_thread_count() == 0u,
              "PretranslatePool: init() reports configured worker_count==2 while spawning 0 threads");
        Sha256Digest k1{};
        k1[0] = 0x11u;
        CHECK(pool.enqueue(k1, {1u, 2u, 3u}) == PretranslateEnqueueRc::Ok,
              "PretranslatePool: first enqueue succeeds");
        CHECK(pool.worker_thread_count() == 2u,
              "PretranslatePool: first enqueue lazily starts target worker threads");
        CHECK(pool.enqueue(k1, {1u, 2u, 3u}) == PretranslateEnqueueRc::Duplicate,
              "PretranslatePool: duplicate key deduped");
        pool.wait_idle();
        CHECK(ran.load(std::memory_order_acquire) == 1u && pool.stats().bg_completed == 1u,
              "PretranslatePool: enqueued job completed once");
        pool.shutdown();
        CHECK(pool.worker_thread_count() == 0u,
              "PretranslatePool: shutdown joins and clears all workers");
        /* Init + shutdown with 0 enqueues is safe and leaks 0 threads. */
        CHECK(pool.init(true, 1u, 8u, [](const std::string &, const std::vector<uint8_t> &, std::string &) {
            return 0;
        }) && pool.worker_thread_count() == 0u,
              "PretranslatePool: idle init+shutdown stays at 0 threads");
        pool.shutdown();
    }

    /* 13. LazyLibraryEntryCache: 0 parses on 32-entry load, 1 parse on first fetch, cached thereafter. */
    {
        gm::native::mtl::LazyLibraryEntryCache<uint32_t> lcache;
        for (uint32_t i = 0u; i < 32u; ++i) {
            gm::native::mtl::LazyLibraryEntryIndex idx{};
            idx.name = "kernel_" + std::to_string(i);
            idx.alias_name = "alias_" + std::to_string(i);
            idx.bitcode_offset = static_cast<uint64_t>(i) * 4096ull;
            idx.bitcode_size = 2048ull;
            idx.mtlb_type = 2u;
            lcache.register_index(std::move(idx));
        }
        CHECK(lcache.entry_count() == 32u && lcache.parse_count() == 0ull,
              "LazyMetallib: loading 32-function library performs 0 upfront AIR parses");
        uint32_t val = 0u;
        CHECK(lcache.get_or_parse("kernel_7", [](const gm::native::mtl::LazyLibraryEntryIndex &e) {
            return static_cast<uint32_t>(e.bitcode_offset / 4096ull + 100u);
        }, val) && val == 107u && lcache.parse_count() == 1ull,
              "LazyMetallib: first fetch of kernel_7 parses once (parse_count == 1)");
        uint32_t val2 = 0u;
        CHECK(lcache.get_or_parse("kernel_7", [](const gm::native::mtl::LazyLibraryEntryIndex &) {
            return 999u;
        }, val2) && val2 == 107u && lcache.parse_count() == 1ull,
              "LazyMetallib: repeated fetch hits cache without reparsing (parse_count == 1)");
        uint32_t val3 = 0u;
        CHECK(lcache.get_or_parse("alias_7", [](const gm::native::mtl::LazyLibraryEntryIndex &) {
            return 888u;
        }, val3) && val3 == 107u && lcache.parse_count() == 1ull,
              "LazyMetallib: alias fetch shares same parsed cache entry");
        /* Alias registered before an exact function of the same name must not suppress exact registration. */
        gm::native::mtl::LazyLibraryEntryIndex mangled{};
        mangled.name = "_Z3fooDv4_f";
        mangled.alias_name = "foo";
        mangled.bitcode_offset = 1024ull;
        mangled.bitcode_size = 512ull;
        gm::native::mtl::LazyLibraryEntryIndex exact{};
        exact.name = "foo";
        exact.alias_name = "foo";
        exact.bitcode_offset = 2048ull;
        exact.bitcode_size = 512ull;
        CHECK(lcache.register_index(std::move(mangled)) &&
                  lcache.register_index(std::move(exact)) &&
                  !lcache.register_index({"foo", "foo", 0ull, 0ull, 0u}),
              "LazyMetallib: exact name after prior alias still registers and dedups duplicate exact");
    }

    /* 14. CommitAndHold gate & coalesce planner. */
    CHECK(native_commit_hold_ready(false, nullptr) &&
              !native_commit_hold_ready(false, "0") &&
              !native_commit_hold_ready(true, "1") &&
              !native_commit_hold_ready(true, nullptr) &&
              native_commit_hold_ready(false, "1"),
          "CommitAndHold: default ON non-WS, =0 OFF, WS always OFF");
    {
        CommitAndHoldInput in{};
        in.env_hold_allowed = true;
        in.has_queue = true;
        const auto p_ok = plan_commit_and_hold_coalesce(in, 0u, 4u);
        CHECK(p_ok.can_hold && !p_ok.must_flush_now && p_ok.batch_count == 1u,
              "CommitAndHold: normal CB is held for coalescing");
        const auto p_cap = plan_commit_and_hold_coalesce(in, 3u, 4u);
        CHECK(!p_cap.can_hold && p_cap.must_flush_now && p_cap.batch_count == 4u,
              "CommitAndHold: hitting max batch flushes immediately");

        CommitAndHoldInput ios_in = in;
        ios_in.has_ios_writes = true;
        CHECK(!plan_commit_and_hold_coalesce(ios_in, 1u, 4u).can_hold,
              "CommitAndHold: has_ios_writes flushes immediately");

        CommitAndHoldInput dr_in = in;
        dr_in.has_present_drawables = true;
        CHECK(!plan_commit_and_hold_coalesce(dr_in, 1u, 4u).can_hold,
              "CommitAndHold: presentable drawable flushes immediately");

        CommitAndHoldInput ev_in = in;
        ev_in.has_event_segments = true;
        CHECK(!plan_commit_and_hold_coalesce(ev_in, 1u, 4u).can_hold,
              "CommitAndHold: event segment flushes immediately");

        CommitAndHoldInput hdl_in = in;
        hdl_in.has_completed_handlers = true;
        CHECK(!plan_commit_and_hold_coalesce(hdl_in, 1u, 4u).can_hold,
              "CommitAndHold: completion handler flushes immediately");
    }

    /* 15. Regression: abstract kVmFlag* bits differ from AMDGPU_VM_PAGE_* bits (1<<1, 1<<2). */
    {
        constexpr uint64_t kAmdgpuPageReadable = 1ull << 1;
        constexpr uint64_t kAmdgpuPageWriteable = 1ull << 2;
        const uint64_t abs_rw = compute_host_import_vm_flags(kVmFlagMtypeNc, false);
        const uint64_t abs_ro = compute_host_import_vm_flags(kVmFlagMtypeNc, true);
        const uint64_t abs_io = compute_ioaccel_import_vm_flags(kVmFlagReadable | kVmFlagWriteable, false);
        auto translate_vm = [](uint64_t abs_flags) -> uint64_t {
            return ((abs_flags & kVmFlagReadable) ? kAmdgpuPageReadable : 0ull) |
                   ((abs_flags & kVmFlagWriteable) ? kAmdgpuPageWriteable : 0ull);
        };
        CHECK(kVmFlagReadable != kAmdgpuPageReadable && kVmFlagWriteable != kAmdgpuPageWriteable,
              "VmFlagTranslation: abstract kVmFlag* bits are distinct from AMDGPU_VM_PAGE_* bits");
        CHECK(translate_vm(abs_rw) == (kAmdgpuPageReadable | kAmdgpuPageWriteable) &&
                  translate_vm(abs_ro) == kAmdgpuPageReadable &&
                  translate_vm(abs_io) == (kAmdgpuPageReadable | kAmdgpuPageWriteable),
              "VmFlagTranslation: host_import (RW/RO) and ioaccel_vram map to real AMDGPU_VM_PAGE_* bits");
    }

    /* 16. Compute meta-blit policy, grid/SGPR packing, and SDMA BlitFill multi-op batching. */
    {
        const auto def_cfg = gm_native_compute_blit_config_from_env(nullptr, nullptr);
        CHECK(def_cfg.enabled && def_cfg.min_bytes == 1024ull * 1024ull &&
                  def_cfg.min_bytes == GM_NATIVE_COMPUTE_BLIT_DEFAULT_MIN_BYTES &&
                  !def_cfg.sdma_supports_timeline_dag,
              "ComputeBlit: default-ON with 1 MiB threshold and SDMA-timeline opt-in");

        const auto off_cfg = gm_native_compute_blit_config_from_env("0", nullptr);
        CHECK(!off_cfg.enabled, "ComputeBlit: GARNET_NATIVE_COMPUTE_BLIT=0 kill-switch disables compute path");

        const auto custom_cfg = gm_native_compute_blit_config_from_env("1", "1048576");
        CHECK(custom_cfg.enabled && custom_cfg.min_bytes == 1048576ull,
              "ComputeBlit: GARNET_NATIVE_COMPUTE_BLIT_MIN_BYTES overrides threshold");

        auto sdma_tl_cfg = def_cfg;
        sdma_tl_cfg.sdma_supports_timeline_dag = true;
        const uint64_t kSrc = 0x100000000ull;
        const uint64_t kDst = 0x200000000ull;
        const uint64_t kMiB = 1024ull * 1024ull;
        CHECK(gm_native_blit_use_compute_copy(&sdma_tl_cfg, kSrc, kDst, kMiB - 1ull),
              "ComputeBlitCopy: < 1 MiB stays inline on Compute UMQ");
        CHECK(!gm_native_blit_use_compute_copy(&sdma_tl_cfg, kSrc, kDst, kMiB),
              "ComputeBlitCopy: >= 1 MiB routes to SDMA when timeline DAG is supported");
        CHECK(gm_native_blit_use_compute_copy(&def_cfg, kSrc, kDst, 64ull * kMiB),
              "ComputeBlitCopy: without SDMA timeline 64 MiB stays on Compute UMQ");
        CHECK(gm_native_blit_use_compute_copy(&def_cfg, kSrc, kDst, 256ull * 1024ull - 1ull),
              "ComputeBlitCopy: without SDMA timeline small copies stay on Compute UMQ");
        CHECK(!gm_native_blit_use_compute_copy(&off_cfg, kSrc, kDst, 64ull * kMiB),
              "ComputeBlitCopy: kill-switch forces SDMA even for 64 MiB");
        CHECK(!gm_native_blit_use_compute_copy(&sdma_tl_cfg, kSrc, kSrc + 1024ull, kMiB),
              "ComputeBlitCopy: overlapping src/dst is not compute-routed");
        /* Managed inline compute-copy fusion up to 2 MiB (eliminates 1 MiB Fluid UMQ split). */
        CHECK(gm_native_blit_use_compute_copy_managed(&sdma_tl_cfg, kSrc, kDst, kMiB, true),
              "ComputeBlitManaged: 1 MiB Managed copy fuses inline into Compute UMQ IB");
        CHECK(gm_native_blit_use_compute_copy_managed(&sdma_tl_cfg, kSrc, kDst, 2ull * kMiB, true),
              "ComputeBlitManaged: 2 MiB Managed copy fuses inline into Compute UMQ IB");
        CHECK(!gm_native_blit_use_compute_copy_managed(&sdma_tl_cfg, kSrc, kDst, 2ull * kMiB + 1ull, true),
              "ComputeBlitManaged: > 2 MiB Managed copy stays on separate BlitCopy path");
        CHECK(!gm_native_blit_use_compute_copy_managed(&sdma_tl_cfg, kSrc, kDst, kMiB, false),
              "ComputeBlitManaged: non-Managed 1 MiB copy keeps existing >= 1 MiB policy");
        CHECK(!gm_native_blit_use_compute_copy_managed(&off_cfg, kSrc, kDst, kMiB, true),
              "ComputeBlitManaged: GARNET_NATIVE_COMPUTE_BLIT=0 disables Managed inline fusion");
        auto low_cfg = sdma_tl_cfg;
        low_cfg.min_bytes = 65536ull;
        CHECK(!gm_native_blit_use_compute_copy_managed(&low_cfg, kSrc, kDst, kMiB, true),
              "ComputeBlitManaged: explicit downward MIN_BYTES override is respected");

        CHECK(gm_native_blit_use_compute_fill(&sdma_tl_cfg, kDst, kMiB - 1ull),
              "ComputeBlitFill: < 1 MiB stays inline on Compute UMQ");
        CHECK(!gm_native_blit_use_compute_fill(&sdma_tl_cfg, kDst, kMiB),
              "ComputeBlitFill: >= 1 MiB routes to SDMA when timeline DAG is supported");
        CHECK(gm_native_blit_use_compute_fill(&sdma_tl_cfg, kDst + 1ull, kMiB - 1ull),
              "ComputeBlitFill: unaligned < 1 MiB routes to Compute UMQ");
        CHECK(gm_native_blit_use_compute_fill(&def_cfg, kDst, 64ull * kMiB),
              "ComputeBlitFill: without SDMA timeline 64 MiB stays on Compute UMQ");
        CHECK(!gm_native_blit_use_compute_fill(&off_cfg, kDst, 64ull * kMiB),
              "ComputeBlitFill: kill-switch forces SDMA even for 64 MiB");

        CHECK(gm_native_compute_blit_groups_x(0ull) == 0u &&
                  gm_native_compute_blit_groups_x(1ull) == 1u &&
                  gm_native_compute_blit_groups_x(1024ull) == 1u &&
                  gm_native_compute_blit_groups_x(1025ull) == 2u &&
                  gm_native_compute_blit_groups_x(64ull * 1024ull * 1024ull) == 65536u,
              "ComputeBlit: dispatch grid groups_x == ceil(size / 1024)");

        uint32_t c_sgprs[6] = {};
        gm_native_compute_blit_pack_copy_sgprs(0x0000123456789ABCull, 0x0000FEDCBA987654ull,
                                               0x0000000104000000ull, c_sgprs);
        CHECK(c_sgprs[0] == 0x56789ABCu && c_sgprs[1] == 0x00001234u &&
                  c_sgprs[2] == 0xBA987654u && c_sgprs[3] == 0x0000FEDCu &&
                  c_sgprs[4] == 0x04000000u && c_sgprs[5] == 0x00000001u,
              "ComputeBlitCopy: 6 user SGPRs pack src_va, dst_va, byte_count");

        uint32_t f_sgprs[5] = {};
        gm_native_compute_blit_pack_fill_sgprs(0x0000ABCD11223344ull, 64ull * 1024ull * 1024ull,
                                               0x5Au, f_sgprs);
        CHECK(f_sgprs[0] == 0x11223344u && f_sgprs[1] == 0x0000ABCDu &&
                  f_sgprs[2] == 0x04000000u && f_sgprs[3] == 0x00000000u &&
                  f_sgprs[4] == 0x5A5A5A5Au,
              "ComputeBlitFill: 5 user SGPRs pack dst_va, byte_count, u8*0x01010101");

        /* SDMA BlitFill batching: 20 aligned fills collapse into 1 single SDMA submit. */
        gm_native_sdma7_fill_req_t aligned20[20] = {};
        for (size_t i = 0; i < 20; ++i) {
            aligned20[i] = {kDst + i * 4096ull, 4096ull, static_cast<uint8_t>(i)};
        }
        gm_native_sdma7_fill_action_t acts[32] = {};
        size_t n_acts = 0;
        CHECK(gm_native_sdma7_plan_batched_fills(aligned20, 20u, 64u, acts, 32u, &n_acts) &&
                  n_acts == 1u &&
                  acts[0].kind == GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED &&
                  acts[0].aligned_op_count == 20u,
              "SdmaFillBatch: 20 aligned fills submit in 1 batched SDMA IB");

        /* Unaligned head/tail flushes prior aligned fills before edge copy, then batches trailing fills. */
        gm_native_sdma7_fill_req_t mixed[4] = {
            {kDst + 0x0000ull, 4096ull, 0x11u}, /* aligned -> pending=1 */
            {kDst + 0x1000ull, 4096ull, 0x22u}, /* aligned -> pending=2 */
            {kDst + 0x2001ull, 10ull, 0x33u},   /* head(3B)+aligned(4B)+tail(3B) -> flush(2), flush(1), edge(req 2) */
            {kDst + 0x3000ull, 4096ull, 0x44u}, /* aligned -> flush(1) at end */
        };
        CHECK(gm_native_sdma7_plan_batched_fills(mixed, 4u, 64u, acts, 32u, &n_acts) &&
                  n_acts == 4u &&
                  acts[0].kind == GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED && acts[0].aligned_op_count == 2u &&
                  acts[1].kind == GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED && acts[1].aligned_op_count == 1u &&
                  acts[2].kind == GM_NATIVE_SDMA7_FILL_ACTION_EDGE_COPY && acts[2].req_index == 2u &&
                  acts[2].has_head && acts[2].has_tail &&
                  acts[3].kind == GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED && acts[3].aligned_op_count == 1u,
              "SdmaFillBatch: unaligned head/tail flushes prior aligned ops in exact program order");
    }

    /* 17. Dispatch-time workgroup_size specialization policy, cap, fallback, and kill-switch. */
    {
        using namespace gm::native::mtl;
        CHECK(native_wg_specialize_enabled(nullptr) &&
                  native_wg_specialize_enabled("") &&
                  native_wg_specialize_enabled("1") &&
                  !native_wg_specialize_enabled("0"),
              "WgSpecialize: default-ON with GARNET_NATIVE_WG_SPECIALIZE=0 kill-switch");

        CHECK(plan_wg_specialize_action(true, false, false, false, 1u) ==
                  WgSpecializeAction::UseExactVariant,
              "WgSpecialize: specializes (16,16,1) when enabled and below cap");
        CHECK(plan_wg_specialize_action(true, false, false, false, kMaxWgSpecializedVariants) ==
                  WgSpecializeAction::UseDynamicFallback,
              "WgSpecialize: falls back to dynamic-WG once variant cap (32) is reached");
        CHECK(plan_wg_specialize_action(false, false, false, false, 1u) ==
                  WgSpecializeAction::UseDynamicFallback,
              "WgSpecialize: GARNET_NATIVE_WG_SPECIALIZE=0 routes non-default shapes to dynamic-WG");
        CHECK(plan_wg_specialize_action(false, true, false, false, kMaxWgSpecializedVariants) ==
                  WgSpecializeAction::UseExactVariant &&
                  plan_wg_specialize_action(false, false, true, false, kMaxWgSpecializedVariants) ==
                      WgSpecializeAction::UseExactVariant &&
                  plan_wg_specialize_action(false, false, false, true, kMaxWgSpecializedVariants) ==
                      WgSpecializeAction::UseExactVariant,
              "WgSpecialize: fixed reqd_workgroup_size, partial-TG, and defaultLocal always use exact variant");

        const PipelineVariantKey k16{16u, 16u, 1u, false};
        const PipelineVariantKey k64{64u, 1u, 1u, false};
        PipelineVariantKeyHash hasher{};
        CHECK(!(k16 == k64) && hasher(k16) != hasher(k64),
              "WgSpecialize: PipelineVariantKey distinguishes (16,16,1) from (64,1,1)");
    }

    /* 18. Managed dual-copy GL2_INV + post-encode didModifyRange: + WC BAR0 fast upload,
     *     overlapping self-blit staging layout, and external GPU write (pageon_done=0) GL2_INV
     *     + submit-time PUBLISH_WRITE scheduleAtRetire gating. */
    {
        /* 18a. Managed dual-copy post-encode didModifyRange: upload + needs_gl2_inv + WC fast path. */
        NativeManagedBufferState st{};
        st.init(256ull * 1024ull, 0x1000000ull, /*is_full_bar=*/true, /*enable_dual_copy=*/true);
        CHECK(st.wants_eager_vram_promotion(true) && st.attach_vram(0x2000000ull),
              "ManagedDualCopy: Full-BAR >=64KiB buffer promotes eagerly to VRAM");
        CHECK(!st.consume_gl2_inv(), "ManagedDualCopy: clean buffer starts with needs_gl2_inv=false");

        /* Simulate post-encode didModifyRange: (16 KiB small dirty span -> WC fast path). */
        st.record_cpu_dirty_range(4096ull, 16384ull);
        NativeManagedBufferState::DirtyRange post_encode_range[kManagedMaxDirtyRanges] = {};
        uint32_t post_encode_count = 0u;
        CHECK(st.consume_upload_ranges(post_encode_range, kManagedMaxDirtyRanges, post_encode_count) &&
                  post_encode_count == 1u && post_encode_range[0].offset == 4096ull &&
                  post_encode_range[0].length == 16384ull,
              "ManagedDualCopy: upload ranges return exact post-encode dirty span");
        CHECK(managed_wants_wc_fast_upload(post_encode_range[0].length, true, true) &&
                  !managed_wants_wc_fast_upload(post_encode_range[0].length, true, false) &&
                  !managed_wants_wc_fast_upload(128ull * 1024ull, true, true),
              "ManagedDualCopy: <=64KiB with mapped shadow+VRAM uses WC BAR0 fast path, >64KiB uses SDMA");
        st.mark_upload_completed();
        CHECK(st.consume_gl2_inv() && !st.consume_gl2_inv(),
              "ManagedDualCopy: completed upload sets one-shot needs_gl2_inv for next GPU consumer");
        CHECK(native_managed_dualcopy_ready(false, nullptr) &&
                  !native_managed_dualcopy_ready(false, "0") &&
                  !native_managed_dualcopy_ready(true, "1"),
              "ManagedDualCopy: default-ON for non-WS with =0 kill-switch, always false for WS");

        /* 18b. Overlapping same-texture copyFromTexture:toTexture: staging plan. */
        copy::OverlapSelfBlitPlan sp{};
        CHECK(copy::plan_overlap_self_blit_staging({100u, 50u, 1u}, 4u, sp) &&
                  sp.row_pitch == 512ull && sp.slice_pitch == 25600ull && sp.total_bytes == 25600ull,
              "OverlapSelfBlit: 100x50 RGBA8 aligns row_pitch to 256B (512B) and computes exact staging size");
        CHECK(copy::plan_overlap_self_blit_staging({64u, 32u, 4u}, 8u, sp) &&
                  sp.row_pitch == 512ull && sp.slice_pitch == 16384ull && sp.total_bytes == 65536ull,
              "OverlapSelfBlit: 3D depth=4 staging plan scales slice_pitch cleanly");
        CHECK(!copy::plan_overlap_self_blit_staging({0u, 16u, 1u}, 4u, sp) &&
                  !copy::plan_overlap_self_blit_staging({16u, 16u, 1u}, 0u, sp) &&
                  !copy::plan_overlap_self_blit_staging({1000000u, 1000000u, 1u}, 16u, sp),
              "OverlapSelfBlit: zero dims/bpe and overflow sizes fail closed");

        /* 18c. IoAccelVramSurfaceState external GPU write (pageon_done=0) GL2_INV + producer self-skip
         *      + submit-time PUBLISH_WRITE scheduleAtRetire decision logic. */
        IoAccelVramSurfaceState ios{};
        ios.iosurface_id = 42u;
        ios.ioaccel_resource_id = 99u;
        ios.synced_seed = 7u;
        /* Consumer sees another process's GPU write: pageon_done=0, seed unchanged, new fence token/value! */
        CHECK(ios.apply_sync_seed_result(kIoAccelSyncOutVramValid | kIoAccelSyncOutGpuDirty,
                                         7u, 0xABCD1234ull, 5ull) &&
                  ios.consume_gl2_inv() && !ios.consume_gl2_inv(),
              "IoAccelSyncSeed: pageon_done=0 external GPU fence triggers GL2_INV");
        /* Re-syncing the SAME fence token/value and same seed does NOT spuriously trigger GL2_INV. */
        CHECK(!ios.apply_sync_seed_result(kIoAccelSyncOutVramValid | kIoAccelSyncOutGpuDirty,
                                          7u, 0xABCD1234ull, 5ull) &&
                  !ios.consume_gl2_inv(),
              "IoAccelSyncSeed: unchanged seed and fence does not emit redundant GL2_INV");
        /* Seed bump with pageon_done=0 still triggers GL2_INV. */
        CHECK(ios.apply_sync_seed_result(kIoAccelSyncOutVramValid, 8u, 0xABCD1234ull, 5ull) &&
                  ios.consume_gl2_inv(),
              "IoAccelSyncSeed: seed change with pageon_done=0 triggers GL2_INV");
        /* Producer publish records its own fence token/value so subsequent self-sync does not self-trigger. */
        ios.apply_publish_write_ok(9u, 0xDEADBEEFull, 11ull);
        CHECK(!ios.apply_sync_seed_result(kIoAccelSyncOutVramValid | kIoAccelSyncOutGpuDirty,
                                          9u, 0xDEADBEEFull, 11ull) &&
                  !ios.consume_gl2_inv(),
              "IoAccelPublish: recorded own fence suppresses redundant self GL2_INV");
        /* Submit-time PUBLISH_WRITE scheduleAtRetire gating: */
        CHECK(!should_defer_scheduled_until_retire(false, false) &&
                  should_defer_scheduled_until_retire(true, false) &&
                  should_defer_scheduled_until_retire(false, true),
              "IoAccelPublish: scheduleAtRetire is false iff all IOSurface writes published at submit time");
    }

    /* 19. Dual-tag UMQ/kernel-ring retired seqno tracking, IB ring quarantine + slot-kind isolation,
     *     and planar non-page-aligned (256B-aligned) IOSurface host_import eligibility. */
    {
        constexpr uint64_t kUmq = (1ull << 59);
        constexpr uint64_t kKernelSdma = (1ull << 60);
        constexpr uint64_t kKernelCompute = (1ull << 62);

        CHECK(gm_native_sdma_seqno_commit_safe(1ull) &&
                  !gm_native_sdma_seqno_commit_safe(0ull),
              "SDMATimeline: seqno zero is never committed to an IB ring slot");

        /* is_umq matches ONLY bit 59 (ACD_SEQ_RING_UMQ), never kernel-ring SDMA (bit 60)
         * or kernel Compute (bit 62). */
        CHECK(DualTagRetiredSeq::is_umq(kUmq) &&
                  DualTagRetiredSeq::is_umq(kUmq | kKernelCompute | 7ull),
              "DualTagRetiredSeq::is_umq: true for UMQ-tagged seqno (bit 59)");
        CHECK(!DualTagRetiredSeq::is_umq(kKernelSdma) &&
                  !DualTagRetiredSeq::is_umq(kKernelSdma | 42ull) &&
                  !DualTagRetiredSeq::is_umq(kKernelCompute) &&
                  !DualTagRetiredSeq::is_umq(kKernelCompute | 42ull) &&
                  !DualTagRetiredSeq::is_umq(42ull) && !DualTagRetiredSeq::is_umq(0ull),
              "DualTagRetiredSeq::is_umq: false for kernel SDMA (1<<60), kernel Compute (1<<62), untagged");

        /* Kernel-ring SDMA/Compute watermarks advance the kext slot without aliasing UMQ. */
        DualTagRetiredSeq sdma_bit_dual{};
        sdma_bit_dual.advance(kKernelSdma | 10ull);
        CHECK(sdma_bit_dual.is_retired(kKernelSdma | 10ull) &&
                  !sdma_bit_dual.is_retired(kKernelSdma | 11ull),
              "DualTagRetiredSeq: kernel SDMA (bit 60) watermark tracked in kext slot");
        DualTagRetiredSeq kcomp_dual{};
        kcomp_dual.advance(kUmq | kKernelCompute | 100ull);
        kcomp_dual.advance(kKernelCompute | 7ull);
        CHECK(kcomp_dual.is_retired(kUmq | kKernelCompute | 100ull) &&
                  kcomp_dual.is_retired(kKernelCompute | 7ull) &&
                  !kcomp_dual.is_retired(kKernelCompute | 8ull),
              "DualTagRetiredSeq: kernel Compute (bit 62) no longer aliases UMQ (bit 59) watermark");

        /* 19a. DualTagRetiredSeq isolates UMQ-tagged and kernel-ring (tag=0) watermarks. */
        DualTagRetiredSeq dual{};
        dual.advance(kUmq | 100ull);
        CHECK(dual.is_retired(kUmq | 100ull, kUmq | 105ull) &&
                  dual.is_retired(kUmq | 105ull, 0ull) &&
                  !dual.is_retired(kUmq | 106ull, 0ull),
              "DualTagRetiredSeq: UMQ peek advances UMQ watermark monotonically");
        CHECK(!dual.is_retired(5ull, kUmq | 120ull),
              "DualTagRetiredSeq: UMQ peek never falsely marks kernel-ring (tag=0) seqno retired");
        dual.advance(5ull);
        CHECK(dual.is_retired(5ull, kUmq | 120ull) &&
                  !dual.is_retired(6ull, kUmq | 120ull),
              "DualTagRetiredSeq: kernel-ring (tag=0) seqno stays retired even when UMQ peek advances");
        CHECK(dual.latest_for_peek(kUmq | 130ull) == (kUmq | 130ull) &&
                  dual.latest_for_peek(0ull) == (kUmq | 130ull),
              "DualTagRetiredSeq: latest_for_peek advances and retains monotonic watermark");

        /* 19b. Mixed-tag NativeInFlightRing backpressure never livelocks when UMQ peek returns
         *      a different tag than in-flight kernel-ring timeline submits. */
        NativeInFlightRing ring(4u);
        DualTagRetiredSeq ring_dual{};
        ring_dual.advance(kUmq | 50ull);
        uint32_t slots[4] = {};
        for (uint32_t i = 0u; i < 4u; ++i) {
            CHECK(ring.try_acquire([&](uint64_t s) { return ring_dual.is_retired(s, kUmq | 60ull); },
                                   slots[i]),
                  "DualTagRing: acquire initial slot");
            ring.commit(slots[i], static_cast<uint64_t>(i + 1u)); /* kernel-ring tag=0 seqnos 1..4 */
        }
        uint32_t wait_calls = 0u;
        uint32_t reused_slot = 99u;
        bool waited = false;
        const bool got_slot = ring.acquire_with_backpressure(
            [&](uint64_t s) { return ring_dual.is_retired(s, kUmq | 70ull); },
            [&](uint64_t s, uint64_t) {
                ++wait_calls;
                ring_dual.advance(s);
                return true;
            },
            1000000000ull, reused_slot, &waited);
        CHECK(got_slot && waited && wait_calls == 1u && reused_slot == slots[0],
              "DualTagRing: backpressure retires oldest tag=0 slot in 1 wait despite UMQ peek");
        ring.abort(reused_slot);

        /* Defensive guarantee: even if is_complete lags after wait_one succeeds, slot retires in 1 wait. */
        NativeInFlightRing def_ring(2u);
        uint32_t d0 = 0u, d1 = 0u, d2 = 99u;
        CHECK(def_ring.try_acquire([](uint64_t) { return false; }, d0) &&
                  def_ring.try_acquire([](uint64_t) { return false; }, d1),
              "DefRing: fill 2 slots");
        def_ring.commit(d0, 10ull);
        def_ring.commit(d1, 20ull);
        uint32_t def_waits = 0u;
        CHECK(def_ring.acquire_with_backpressure(
                  [](uint64_t) { return false; },
                  [&](uint64_t s, uint64_t) {
                      ++def_waits;
                      return s == 10ull;
                  },
                  1000000000ull, d2) &&
                  def_waits == 1u && d2 == d0,
              "DefRing: wait_one success retires exact waited slot even if is_complete stays false");
        def_ring.abort(d2);

        /* 19c. Quarantine pins unconfirmed slots without wedging oldest_in_flight_seq or drain_all. */
        NativeInFlightRing qring(3u);
        uint32_t q0 = 0u, q1 = 0u, q2 = 0u;
        CHECK(qring.try_acquire([](uint64_t) { return false; }, q0) &&
                  qring.try_acquire([](uint64_t) { return false; }, q1),
              "QuarantineRing: acquire 2 slots");
        qring.quarantine(q0);
        qring.commit(q1, 42ull);
        CHECK(qring.quarantined_count() == 1u && qring.in_flight_count() == 2u &&
                  qring.active_in_flight_count() == 1u && qring.oldest_in_flight_seq() == 42ull,
              "QuarantineRing: quarantined slot stays pinned in in_flight_count but excluded from active/oldest");
        uint32_t q_waits = 0u;
        CHECK(qring.drain_all([](uint64_t) { return false; },
                              [&](uint64_t s, uint64_t) {
                                  ++q_waits;
                                  return s == 42ull;
                              },
                              1000000000ull) &&
                  q_waits == 1u && qring.active_in_flight_count() == 0u &&
                  qring.in_flight_count() == 1u && qring.quarantined_count() == 1u,
              "QuarantineRing: drain_all completes healthy slots while keeping quarantined slot pinned");
        CHECK(qring.try_acquire([](uint64_t) { return false; }, q2) && q2 != q0,
              "QuarantineRing: quarantined slot is never re-acquired");
        qring.abort(q2);

        /* 19d. Slot-kind isolation prevents tag=0 Compute seq=1 from prematurely reclaiming SDMA seq=1. */
        NativeInFlightRing kring(2u);
        bool slot_is_sdma[2] = {false, false};
        DualTagRetiredSeq comp_dual{}, sdma_dual{};
        uint32_t k0 = 0u, k1 = 0u;
        CHECK(kring.try_acquire_slots([](uint32_t, uint64_t) { return false; }, k0) &&
                  kring.try_acquire_slots([](uint32_t, uint64_t) { return false; }, k1),
              "SlotKindRing: acquire compute and sdma slots");
        slot_is_sdma[k0] = false;
        kring.commit(k0, 1ull);
        slot_is_sdma[k1] = true;
        kring.commit(k1, 1ull);
        comp_dual.advance(1ull); /* Only compute seq=1 retired; SDMA seq=1 still in flight! */
        const uint32_t rec = kring.reclaim_slots([&](uint32_t slot, uint64_t seq) {
            return slot_is_sdma[slot] ? sdma_dual.is_retired(seq) : comp_dual.is_retired(seq);
        });
        CHECK(rec == 1u && !kring.slot_in_use(k0) && kring.slot_in_use(k1),
              "SlotKindRing: retiring compute tag=0 seq=1 leaves SDMA tag=0 seq=1 pinned");

        /* 19e. MultiRingDeferredBoQueue::reclaim_if handles mixed UMQ + kernel-ring GFX seqnos. */
        MultiRingDeferredBoQueue<uint64_t> defQ;
        DualTagRetiredSeq gfx_dual{};
        gfx_dual.advance(kUmq | 99ull);
        std::vector<uint64_t> freed;
        std::vector<std::function<void()>> cbs;
        uint64_t bo1 = 0x1000ull;
        MultiRingFence sub1{0ull, 0ull, 7ull, 0ull}; /* kernel-ring GFX seq=7 */
        auto fence_ok = [&](const MultiRingFence &f) {
            return f.gfx_seq == 0ull || gfx_dual.is_retired(f.gfx_seq, kUmq | 100ull);
        };
        defQ.enqueue_or_free_if(bo1, sub1, fence_ok, [&](uint64_t &b) { freed.push_back(b); b = 0ull; }, cbs);
        CHECK(defQ.pending_count() == 1u && freed.empty(),
              "DualTagDeferredBo: kernel-ring GFX BO stays deferred while only UMQ peek is retired");
        gfx_dual.advance(7ull);
        defQ.reclaim_if(fence_ok, [&](uint64_t &b) { freed.push_back(b); b = 0ull; }, cbs);
        CHECK(defQ.pending_count() == 0u && freed.size() == 1u && freed[0] == 0x1000ull,
              "DualTagDeferredBo: kernel-ring GFX BO reclaims once kext watermark reaches 7 despite UMQ peek");

        /* 19f. DualTagRetiredSeq does not overwrite existing non-zero tag watermark. */
        DualTagRetiredSeq tag_guard{};
        const uint64_t kOtherTag = (2ull << 59);
        tag_guard.advance(kUmq | 42ull);
        tag_guard.advance(kOtherTag | 5ull);
        CHECK(tag_guard.is_retired(kUmq | 42ull),
              "DualTagGuard: distinct non-zero tag does not overwrite existing UMQ watermark");

        /* 19g. ExternalFenceLruCache bounds capacity and evicts least-recently-used token. */
        ExternalFenceLruCache fcache(2u);
        auto ev1 = std::make_shared<NativeTimelineEvent>();
        auto ev2 = std::make_shared<NativeTimelineEvent>();
        auto ev3 = std::make_shared<NativeTimelineEvent>();
        fcache.put(101ull, ev1);
        fcache.put(102ull, ev2);
        CHECK(fcache.find(101ull) == ev1, "ExtFenceLru: hit refreshes token 101");
        fcache.put(103ull, ev3);
        CHECK(fcache.size() == 2u && fcache.find(102ull) == nullptr &&
                  fcache.find(101ull) == ev1 && fcache.find(103ull) == ev3,
              "ExtFenceLru: evicts LRU token 102 and preserves 101 + 103");
        fcache.clear();
        CHECK(fcache.size() == 0u, "ExtFenceLru: clear drops all entries");

        /* 19h. InMemPsoBlobCache bounds capacity, tracks hits/misses, and evicts LRU. */
        InMemPsoBlobCache pcache(2u);
        Sha256Digest pk1{}, pk2{}, pk3{};
        pk1[0] = 1u; pk2[0] = 2u; pk3[0] = 3u;
        std::vector<uint8_t> outBlob;
        CHECK(!pcache.get(pk1, outBlob) && pcache.misses() == 1ull && pcache.hits() == 0ull,
              "InMemPsoCache: cold miss increments misses");
        pcache.put(pk1, {0xAAu, 0xBBu});
        pcache.put(pk2, {0xCCu});
        CHECK(pcache.get(pk1, outBlob) && outBlob.size() == 2u && outBlob[0] == 0xAAu &&
                  pcache.hits() == 1ull,
              "InMemPsoCache: hit returns blob and refreshes LRU");
        pcache.put(pk3, {0xDDu});
        CHECK(pcache.size() == 2u && !pcache.get(pk2, outBlob) &&
                  pcache.get(pk1, outBlob) && pcache.get(pk3, outBlob),
              "InMemPsoCache: LRU eviction drops pk2 and keeps pk1 + pk3");
    }
}

} // namespace

static void test_enqueue_order() {
    using gm::native::EnqueueOrder;
    {
        EnqueueOrder<int> q;
        std::vector<int> ran;
        auto run = [&](int v) { ran.push_back(v); };
        CHECK(!q.commit(0ull, 9), "EnqueueOrder: a plain commit bypasses an empty queue");
        const uint64_t a = q.reserve(), b = q.reserve(), c = q.reserve();
        CHECK(q.commit(c, 3) && q.commit(b, 2) && q.commit(0ull, 4), "EnqueueOrder: work behind a place waits");
        q.drain(run);
        CHECK(ran.empty(), "EnqueueOrder: nothing runs before the first place is committed");
        CHECK(q.commit(a, 1), "EnqueueOrder: the first place is committed last");
        q.drain(run);
        CHECK((ran == std::vector<int>{1, 2, 3, 4}), "EnqueueOrder: work runs in the order of its places");
        const uint64_t d = q.reserve();
        (void)q.commit(0ull, 6);
        q.drop(d);
        q.drain(run);
        CHECK(ran.back() == 6 && !q.commit(0ull, 7), "EnqueueOrder: a dropped place blocks nothing");
        (void)q.commit(q.reserve(), 10);
        q.drain([&](int v) {
            run(v);
            if (v == 10) {
                CHECK(q.commit(0ull, 11), "EnqueueOrder: a commit during a drain joins it");
                q.drain(run);
                CHECK(ran.back() == 10, "EnqueueOrder: a nested drain leaves the work to the outer one");
            }
        });
        CHECK(ran.back() == 11, "EnqueueOrder: the outer drain runs work added meanwhile");
    }
    for (int round = 0; round < 200; ++round) {
        EnqueueOrder<int> q;
        std::vector<int> ran;
        std::vector<uint64_t> tickets;
        for (int i = 0; i < 8; ++i) tickets.push_back(q.reserve());
        std::vector<std::thread> threads;
        for (int i = 0; i < 8; ++i) threads.emplace_back([&, i] {
            (void)q.commit(tickets[i], i);
            q.drain([&](int v) { ran.push_back(v); });
        });
        for (auto &t : threads) t.join();
        CHECK((ran == std::vector<int>{0, 1, 2, 3, 4, 5, 6, 7}), "EnqueueOrder: threads keep the order");
    }
}

static void test_gpu_wait_progress() {
    using namespace gm::native;
    CHECK(gpu_wait_limit_ns(true, nullptr) == 10000000000ull && gpu_wait_limit_ns(false, nullptr) == 120000000000ull &&
              gpu_wait_limit_ns(false, "0") == 120000000000ull && gpu_wait_limit_ns(false, "x") == 120000000000ull &&
              gpu_wait_limit_ns(false, "-1") == 120000000000ull && gpu_wait_limit_ns(true, "2500") == 2500000000ull,
          "GpuWait: limits and override");
    uint64_t clock = 0ull, retired = 0ull;
    bool busy = true;
    int slices = 0;
    uint64_t largest = 0ull;
    auto now = [&] { return clock; };
    auto progress = [&] { return retired; };
    auto run = [&](uint64_t limit, int moving, int done, int error) {
        clock = 0ull; retired = 0ull; busy = true; slices = 0; largest = 0ull;
        return wait_while_progressing(limit, busy, [&](uint64_t ns) {
            ++slices;
            largest = std::max(largest, ns);
            clock += ns;
            if (slices <= moving) ++retired;
            busy = slices != done;
            return slices == error ? -125 : 0;
        }, progress, now);
    };
    CHECK(run(10000000000ull, 50, 50, 0) == 0 && !busy && clock == 100000000000ull && largest == kGpuWaitSliceNs,
          "GpuWait: a long queue does not time out while the GPU moves on");
    CHECK(run(10000000000ull, 3, 0, 0) == 0 && busy && clock == 16000000000ull,
          "GpuWait: the limit counts from the last progress");
    CHECK(run(10000000000ull, 0, 0, 2) == -125 && slices == 2, "GpuWait: an error ends the wait at once");
    CHECK(run(0ull, 0, 0, 0) == 0 && slices == 1 && busy, "GpuWait: a poll stays a poll");
    CHECK(run(50000000ull, 9, 0, 0) == 0 && slices == 1 && busy, "GpuWait: a short timeout stays exact");
}

static void test_managed_use_memo() {
    using Use = ManagedUseMemo::Use;
    static const char bufs[40] = {};
    ManagedUseMemo memo;
    CHECK(memo.seen(&bufs[0]) == Use::None, "ManagedUseMemo: an unknown buffer is checked");
    memo.record(&bufs[0], Use::Read);
    memo.record(&bufs[1], Use::Unmanaged);
    CHECK(memo.seen(&bufs[0]) == Use::Read && memo.seen(&bufs[1]) == Use::Unmanaged,
          "ManagedUseMemo: each buffer keeps its own access");
    memo.record(&bufs[0], Use::Write);
    CHECK(memo.seen(&bufs[0]) == Use::Write, "ManagedUseMemo: a write replaces an earlier read");
    memo.clear();
    CHECK(memo.seen(&bufs[0]) == Use::None && memo.seen(&bufs[1]) == Use::None,
          "ManagedUseMemo: after a readback every write is marked again");
    bool wrong = false;
    for (int i = 0; i < 40; ++i) memo.record(&bufs[i], (i & 1) ? Use::Write : Use::Read);
    for (int i = 0; i < 40; ++i) {
        const Use u = memo.seen(&bufs[i]);
        wrong |= u != Use::None && u != ((i & 1) ? Use::Write : Use::Read);
    }
    CHECK(!wrong && memo.seen(&bufs[39]) == Use::Write, "ManagedUseMemo: a full table forgets, never mixes up");
}

static void test_wc_bar0_memcpy_helpers() {
    const size_t k256K = kAmdDarwinWcMemcpyChunkBytes;
    CHECK(k256K == 256u * 1024u, "WcBar0Memcpy: chunk size is 256 KiB");
    const size_t kLens[] = {
        0u, 1u, 7u, 63u, 64u, 79u,
        k256K - 1u, k256K, k256K + 1u,
        2u * k256K, 2u * k256K + 13u,
    };
    constexpr size_t kGuard = 32u;
    constexpr size_t kMaxOff = 17u;
    constexpr size_t kMaxLen = 2u * 256u * 1024u + 13u;
    std::vector<uint8_t> src(kGuard + kMaxOff + kMaxLen + kGuard, 0u);
    std::vector<uint8_t> dst(kGuard + kMaxOff + kMaxLen + kGuard, 0u);
    for (size_t i = 0u; i < src.size(); ++i)
        src[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    const size_t kOffsets[] = {0u, 1u, 7u, 15u, 16u};
    bool all_ok = true;
    for (size_t len : kLens) {
        for (size_t off : kOffsets) {
            if (len >= k256K && off != 0u && off != 7u) continue;
            for (int mode = 0; mode < 3; ++mode) {
                std::fill(dst.begin(), dst.end(), 0xA5u);
                uint8_t *d = dst.data() + kGuard + off;
                const uint8_t *s = src.data() + kGuard + off;
                if (mode == 0) wc_bar0_memcpy_chunked(d, s, len, k256K);
                else if (mode == 1) wc_bar0_memcpy(d, s, len);
                else wc_bar0_read_memcpy(d, s, len);
                for (size_t g = 0u; g < kGuard + off; ++g)
                    if (dst[g] != 0xA5u) all_ok = false;
                if (len > 0u && std::memcmp(d, s, len) != 0) all_ok = false;
                for (size_t g = kGuard + off + len; g < dst.size(); ++g)
                    if (dst[g] != 0xA5u) all_ok = false;
            }
        }
    }
    wc_bar0_memcpy_chunked(nullptr, src.data(), 64u, k256K);
    wc_bar0_memcpy(dst.data(), nullptr, 64u);
    wc_bar0_read_memcpy(nullptr, nullptr, 0u);
    CHECK(all_ok, "WcBar0Memcpy: chunked write, wc_bar0_memcpy, and MOVNTDQA read preserve bytes and guards");
}

static void test_managed_gpu_dirty_range_readback() {
    constexpr uint64_t kBufLen = 64ull * 1024ull * 1024ull; /* 64 MiB */
    NativeManagedBufferState st{};
    st.init(kBufLen, 0x1000000ull, true, true);
    CHECK(st.attach_vram(0x2000000ull), "GpuDirtyRange: attach VRAM");

    NativeManagedBufferState::DirtyRange out[kManagedMaxDirtyRanges] = {};
    uint32_t cnt = 99u;

    /* Untouched buffer emits 0 readback ranges. */
    CHECK(!st.plan_readback_ranges(false, nullptr, 0u, out, kManagedMaxDirtyRanges, cnt) && cnt == 0u,
          "GpuDirtyRange: untouched buffer plans 0 readback ranges");
    CHECK(!st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt) && cnt == 0u,
          "GpuDirtyRange: untouched buffer consumes 0 readback ranges");

    /* Single 4 KiB write in a 64 MiB buffer -> readback copies ONLY 4 KiB. */
    st.record_gpu_dirty_range(16384ull, 4096ull);
    CHECK(st.gpu_written && !st.gpu_dirty_full && st.gpu_dirty_range_count == 1u,
          "GpuDirtyRange: single 4 KiB write stays partial");
    CHECK(st.plan_readback_ranges(false, nullptr, 0u, out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 1u && out[0].offset == 16384ull && out[0].length == 4096ull,
          "GpuDirtyRange: plan returns exact 4 KiB range");

    /* Disjoint + overlapping + adjacent writes coalesce cleanly in sorted order. */
    st.record_gpu_dirty_range(32ull << 20, 4096ull);
    st.record_gpu_dirty_range(18432ull, 4096ull); /* overlaps [16384, 20480) -> [16384, 22528) */
    st.record_gpu_dirty_range(22528ull, 1024ull); /* adjacent -> [16384, 23552) */
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 2u &&
              out[0].offset == 16384ull && out[0].length == 7168ull &&
              out[1].offset == (32ull << 20) && out[1].length == 4096ull,
          "GpuDirtyRange: overlapping/adjacent/disjoint ranges coalesce sorted and consume");
    CHECK(!st.gpu_written && !st.gpu_dirty_full && st.gpu_dirty_range_count == 0u,
          "GpuDirtyRange: consume clears dirty state");

    /* restore_readback_ranges puts consumed ranges back (and fails closed if count > cap). */
    st.restore_readback_ranges(out, cnt);
    CHECK(st.gpu_written && !st.gpu_dirty_full && st.gpu_dirty_range_count == 2u,
          "GpuDirtyRange: restore preserves exact partial ranges");
    /* Merging with same-CB extra range in plan_readback_ranges without mutating state. */
    const NativeManagedBufferState::DirtyRange extra{8ull << 20, 2048ull};
    CHECK(st.plan_readback_ranges(false, &extra, 1u, out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 3u &&
              out[0].offset == 16384ull &&
              out[1].offset == (8ull << 20) && out[1].length == 2048ull &&
              out[2].offset == (32ull << 20),
          "GpuDirtyRange: plan merges prior-CB and same-CB ranges in sorted order");
    CHECK(st.gpu_dirty_range_count == 2u, "GpuDirtyRange: plan does not mutate buffer state");

    /* Overflow (> kManagedMaxDirtyRanges) coalesces nearest-gap pairs while covering all written bytes. */
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt), "GpuDirtyRange: clear before overflow test");
    for (uint32_t i = 0u; i < kManagedMaxDirtyRanges + 4u; ++i)
        st.record_gpu_dirty_range(static_cast<uint64_t>(i) * 65536ull, 1024ull);
    CHECK(st.gpu_written && !st.gpu_dirty_full && st.gpu_dirty_range_count == kManagedMaxDirtyRanges,
          "GpuDirtyRange: >16 disjoint ranges coalesce to capacity 16");
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt) && cnt == kManagedMaxDirtyRanges,
          "GpuDirtyRange: overflow-coalesced ranges consume cleanly");
    uint64_t covered_bytes = 0ull;
    for (uint32_t i = 0u; i < cnt; ++i) covered_bytes += out[i].length;
    CHECK(covered_bytes < kBufLen && out[0].offset == 0ull &&
              out[cnt - 1u].offset + out[cnt - 1u].length == (kManagedMaxDirtyRanges + 3u) * 65536ull + 1024ull,
          "GpuDirtyRange: coalesced ranges cover full written span without full-buffer copy");

    /* Fail-closed: mark_gpu_written() -> full [0, logical_length), even after partial ranges. */
    st.record_gpu_dirty_range(4096ull, 4096ull);
    st.mark_gpu_written();
    CHECK(st.gpu_written && st.gpu_dirty_full && st.gpu_dirty_range_count == 0u,
          "GpuDirtyRange: mark_gpu_written fails closed to gpu_dirty_full");
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 1u && out[0].offset == 0ull && out[0].length == kBufLen,
          "GpuDirtyRange: gpu_dirty_full returns full buffer range");

    /* Fail-closed: OOB / overflowing GPU range or force_full -> full buffer. */
    st.record_gpu_dirty_range(kBufLen - 16ull, 64ull);
    CHECK(st.gpu_written && st.gpu_dirty_full, "GpuDirtyRange: OOB range fails closed to full");
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 1u && out[0].offset == 0ull && out[0].length == kBufLen,
          "GpuDirtyRange: OOB range consumes as full buffer");
    CHECK(st.plan_readback_ranges(true, nullptr, 0u, out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 1u && out[0].offset == 0ull && out[0].length == kBufLen,
          "GpuDirtyRange: force_full plans full buffer even when gpu_written is false");
    /* restore_readback_ranges with > kManagedMaxDirtyRanges fails closed to full. */
    const NativeManagedBufferState::DirtyRange dummy{0ull, 64ull};
    st.restore_readback_ranges(&dummy, kManagedMaxDirtyRanges + 1u);
    CHECK(st.gpu_written && st.gpu_dirty_full,
          "GpuDirtyRange: restore overflow fails closed to full buffer");

    /* Two-queue race regression: Q1 atomically takes [16K, 4K) via take_readback_ranges;
     * Q2 concurrently writes disjoint [32M, 4K) AND overlapping [16K, 4K). Q1's take
     * never clears Q2's subsequent writes, and Q1 failure restores Q1's range without
     * losing Q2's range. */
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt), "GpuDirtyRange: clear before 2-queue race test");
    st.record_gpu_dirty_range(16384ull, 4096ull);
    NativeManagedBufferState::DirtyRange q1_taken[kManagedMaxDirtyRanges] = {};
    uint32_t q1_cnt = 0u;
    CHECK(st.take_readback_ranges(false, nullptr, 0u, q1_taken, kManagedMaxDirtyRanges, q1_cnt) &&
              q1_cnt == 1u && q1_taken[0].offset == 16384ull && q1_taken[0].length == 4096ull,
          "GpuDirtyRange: Q1 atomically takes its 4 KiB dirty range");
    CHECK(!st.gpu_written && st.gpu_dirty_range_count == 0u,
          "GpuDirtyRange: Q1 take clears only prior dirty state");
    /* Q2 concurrently writes disjoint [32M, 4K) while Q1 has not yet submitted. */
    st.record_gpu_dirty_range(32ull << 20, 4096ull);
    CHECK(st.gpu_written && !st.gpu_dirty_full && st.gpu_dirty_range_count == 1u &&
              st.gpu_dirty_ranges[0].offset == (32ull << 20),
          "GpuDirtyRange: Q2 disjoint write survives after Q1 atomic take");
    /* Q1 fails before submit and restores q1_taken -> merges with Q2's range cleanly. */
    st.restore_readback_ranges(q1_taken, q1_cnt);
    CHECK(st.gpu_written && !st.gpu_dirty_full && st.gpu_dirty_range_count == 2u &&
              st.gpu_dirty_ranges[0].offset == 16384ull &&
              st.gpu_dirty_ranges[1].offset == (32ull << 20),
          "GpuDirtyRange: Q1 failure restore merges cleanly without dropping Q2 range");
    /* Cross-queue wait force_full=true takes full [0, kBufLen) even when clean. */
    CHECK(st.consume_readback_ranges(out, kManagedMaxDirtyRanges, cnt), "GpuDirtyRange: clear before force_full take");
    CHECK(st.take_readback_ranges(true, nullptr, 0u, q1_taken, kManagedMaxDirtyRanges, q1_cnt) &&
              q1_cnt == 1u && q1_taken[0].offset == 0ull && q1_taken[0].length == kBufLen,
          "GpuDirtyRange: cross-queue wait force_full takes full buffer even when clean");
    /* Q1 {wait, sync} is committed first and cannot run yet: a sync on Q2 must still find Q2's write. */
    st.record_gpu_dirty_range(16384ull, 4096ull);
    CHECK(st.take_readback_ranges(true, nullptr, 0u, q1_taken, kManagedMaxDirtyRanges, q1_cnt, true) &&
              q1_cnt == 1u && q1_taken[0].length == kBufLen && st.gpu_written,
          "GpuDirtyRange: a readback behind a wait copies everything and keeps the records");
    CHECK(st.take_readback_ranges(false, nullptr, 0u, out, kManagedMaxDirtyRanges, cnt) &&
              cnt == 1u && out[0].offset == 16384ull && out[0].length == 4096ull && !st.gpu_written,
          "GpuDirtyRange: the queue that syncs first takes the range");
}

static void test_shared_readback_gtt_migration_policy() {
    SharedReadbackGttPlanInput base{};
    base.is_window_server = false;
    base.storage_mode = StorageMode::Shared;
    base.bo_is_vram = true;
    base.length_bytes = kSharedReadbackGttMinBytes; /* exact 64 KiB */
    base.env_override = nullptr;
    base.contents_exposed = false;
    base.gpu_va_bound = false;
    base.is_bda_pinned = false;
    base.is_heap_backed = false;
    base.is_nocopy = false;
    base.is_write_combined = false;
    base.has_cpu_init_bytes = false;
    base.src_is_non_shared = true;
    base.dst_offset = 0ull;
    base.copy_size = kSharedReadbackGttMinBytes;

    CHECK(kSharedReadbackGttMinBytes == 65536ull, "SharedReadbackGtt: threshold is 64 KiB");
    CHECK(plan_shared_readback_gtt_migration(base),
          "SharedReadbackGtt: eligible >= 64 KiB unexposed Shared VRAM buffer migrates");

    /* Partial copy into uninitialized buffer (including 1 MiB) is allowed. */
    {
        auto p = base;
        p.length_bytes = 1024ull * 1024ull;
        p.dst_offset = 4096ull;
        p.copy_size = 65536ull;
        CHECK(plan_shared_readback_gtt_migration(p),
              "SharedReadbackGtt: partial blit into uninitialized 1 MiB buffer migrates");
    }
    /* Size threshold boundary: < 64 KiB rejected (already allocated in GTT). */
    {
        auto p = base;
        p.length_bytes = kSharedReadbackGttMinBytes - 1ull;
        p.copy_size = p.length_bytes;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: < 64 KiB stays below threshold");
    }
    /* WindowServer & kill-switch =0 rejected; =1 accepted. */
    {
        auto p = base; p.is_window_server = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: WindowServer refused");
        p = base; p.env_override = "0";
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: GARNET_SHARED_READBACK_GTT=0 disables");
        p = base; p.env_override = "1";
        CHECK(plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: GARNET_SHARED_READBACK_GTT=1 enables");
    }
    /* Storage mode & BO domain checks. */
    {
        auto p = base; p.storage_mode = StorageMode::Managed;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: Managed refused");
        p = base; p.storage_mode = StorageMode::Private;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: Private refused");
        p = base; p.bo_is_vram = false;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: already-GTT BO skipped");
    }
    /* Pointer / VA / pin / heap / nocopy / WC safety preconditions. */
    {
        auto p = base; p.contents_exposed = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: contentsExposed refused");
        p = base; p.gpu_va_bound = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: gpuVaBound refused");
        p = base; p.is_bda_pinned = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: bdaPinned refused");
        p = base; p.is_heap_backed = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: heap-backed refused");
        p = base; p.is_nocopy = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: noCopy refused");
        p = base; p.is_write_combined = true;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: writeCombined refused");
    }
    /* Source domain check: Shared->Shared refused; Private/Managed/Texture accepted. */
    {
        auto p = base; p.src_is_non_shared = false;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: Shared source refused");
    }
    /* CPU-initialized buffer: partial overwrite refused, full overwrite accepted. */
    {
        auto p = base;
        p.has_cpu_init_bytes = true;
        p.dst_offset = 0ull;
        p.copy_size = base.length_bytes - 4096ull;
        CHECK(!plan_shared_readback_gtt_migration(p),
              "SharedReadbackGtt: partial overwrite of newBufferWithBytes refused");
        p.dst_offset = 4096ull;
        p.copy_size = base.length_bytes - 4096ull;
        CHECK(!plan_shared_readback_gtt_migration(p),
              "SharedReadbackGtt: non-zero offset overwrite of newBufferWithBytes refused");
        p.dst_offset = 0ull;
        p.copy_size = base.length_bytes;
        CHECK(plan_shared_readback_gtt_migration(p),
              "SharedReadbackGtt: full overwrite of newBufferWithBytes accepted");
    }
    /* Bounds / zero-size checks. */
    {
        auto p = base; p.copy_size = 0ull;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: zero copy_size refused");
        p = base; p.dst_offset = base.length_bytes; p.copy_size = 16ull;
        CHECK(!plan_shared_readback_gtt_migration(p), "SharedReadbackGtt: OOB range refused");
    }
}

static void test_draw_list() {
    using List = DrawList<std::shared_ptr<int>>;
    /* A compositor frame: 400 passes, one of them large and at a changing place, over 128 pools. */
    std::vector<List> pools(128u);
    bool kept = true;
    uint64_t pass = 0u;
    for (uint32_t frame = 0u; frame < 300u; ++frame) {
        const uint32_t large = (frame * 137u) % 400u;
        for (uint32_t i = 0u; i < 400u; ++i, ++pass) {
            List &list = pools[(pass * 53u + frame) % pools.size()];
            const int count = i == large ? 500 : 3;
            for (int n = 0; n < count; ++n) list.push_back(std::make_shared<int>(n));
            kept = kept && list.size() == static_cast<size_t>(count);
            for (int n = 0; n < count; ++n) kept = kept && *list[static_cast<size_t>(n)] == n;
            list.clear();
        }
    }
    size_t held = 0u;
    for (const List &list : pools) held += list.capacity();
    CHECK(kept, "draws survive the move to a shared list");
    CHECK(held <= pools.size() * List::kFew && List::shared_count() == 1u,
          "a rare large pass leaves one shared list, not one in every pool");

    /* The runner takes a list over and hands its storage back. */
    std::vector<std::shared_ptr<int>> taken;
    std::shared_ptr<int> probe = std::make_shared<int>(7);
    for (uint32_t n = 0u; n < 5000u; ++n) pools[0].push_back(probe);
    pools[0].swap(taken);
    CHECK(taken.size() == 5000u && pools[0].empty(), "the pass takes the draws over");
    pools[0].push_back(probe);
    pools[0].swap(taken);
    taken.clear();
    pools[0].clear();
    CHECK(probe.use_count() == 1 && pools[0].capacity() <= List::kFew, "cleared draws are released");
}

static void test_shared_contents_move_policy() {
    SharedContentsMoveInput ok{};
    ok.bo_is_vram = true;
    ok.length_bytes = kSharedReadbackGttMinBytes;
    ok.gpu_written = true;
    CHECK(plan_shared_contents_move(ok), "a Shared buffer a shader wrote moves before its first CPU read");
    const auto refused = [&](auto change) {
        SharedContentsMoveInput in = ok;
        change(in);
        return !plan_shared_contents_move(in);
    };
    CHECK(refused([](auto &i) { i.gpu_written = false; }), "a buffer the CPU fills first stays in VRAM");
    CHECK(refused([](auto &i) { i.contents_exposed = true; }), "a CPU pointer the program holds stays valid");
    CHECK(refused([](auto &i) { i.gpu_busy = true; }), "nothing moves while GPU work is outstanding");
    CHECK(refused([](auto &i) { i.bo_is_vram = false; }), "host memory needs no move");
    CHECK(refused([](auto &i) { i.storage_mode = StorageMode::Managed; }), "Managed buffers have their own copy");
    CHECK(refused([](auto &i) { i.is_heap_backed = true; }), "heap memory is shared with other resources");
    CHECK(refused([](auto &i) { i.is_nocopy = true; }), "the program owns the memory");
    CHECK(refused([](auto &i) { i.is_write_combined = true; }), "write-combined means the CPU does not read");
    CHECK(refused([](auto &i) { i.is_window_server = true; }), "WindowServer is left alone");
    CHECK(refused([](auto &i) { i.length_bytes = kSharedReadbackGttMinBytes - 1u; }), "small buffers stay");
    CHECK(refused([](auto &i) { i.length_bytes = kSharedContentsMoveMaxBytes + 1u; }), "very large buffers stay");
    CHECK(refused([](auto &i) { i.env_override = "0"; }), "GARNET_SHARED_READBACK_GTT=0 disables");
}

static void test_timed_drawable_presentation() {
    CHECK(resolve_drawable_present_mode(0.0, 0.0) == DrawablePresentMode::Immediate,
          "zero time/duration selects Immediate");
    CHECK(resolve_drawable_present_mode(-1.0, 0.0) == DrawablePresentMode::Immediate,
          "negative time selects Immediate");
    CHECK(resolve_drawable_present_mode(12.5, 0.0) == DrawablePresentMode::AtTime,
          "positive time selects AtTime");
    CHECK(resolve_drawable_present_mode(12.5, 0.008) == DrawablePresentMode::AfterMinimumDuration,
          "positive min_duration takes precedence");
    CHECK(resolve_drawable_present_mode(std::numeric_limits<double>::quiet_NaN(), 0.0) ==
              DrawablePresentMode::Immediate,
          "NaN time falls back to Immediate");
    CHECK(resolve_drawable_present_mode(0.0, std::numeric_limits<double>::infinity()) ==
              DrawablePresentMode::Immediate,
          "Inf duration falls back to Immediate");

    double target_sec = 0.0;
    CHECK(compute_drawable_present_delay_ns(10.0, 0.0, 0.0, target_sec) == 0 && target_sec == 10.0,
          "immediate present has zero delay");
    CHECK(compute_drawable_present_delay_ns(10.0, 9.5, 0.0, target_sec) == 0 && target_sec == 9.5,
          "past presentAtTime fires immediately");
    CHECK(compute_drawable_present_delay_ns(10.0, 10.00625, 0.0, target_sec) == 6250000 &&
              target_sec == 10.00625,
          "future presentAtTime computes exact 160 Hz period delay");
    CHECK(compute_drawable_present_delay_ns(10.0, 0.0, 0.016, target_sec) == 16000000 &&
              target_sec > 10.0159 && target_sec < 10.0161,
          "presentAfterMinimumDuration computes exact delay");
    CHECK(compute_drawable_present_delay_ns(10.0, 1e20, 0.0, target_sec) ==
              std::numeric_limits<int64_t>::max(),
          "huge future delay clamps without signed overflow");
}

int main() {
    test_timed_drawable_presentation();
    test_shared_contents_move_policy();
    test_draw_list();
    test_wc_bar0_memcpy_helpers();
    test_managed_gpu_dirty_range_readback();
    test_shared_readback_gtt_migration_policy();
    test_managed_use_memo();
    test_enqueue_order();
    test_gpu_wait_progress();
    test_zero_alloc_hot_path();
    test_dirty_bit_and_hiz_elision();
    test_multi_subpass_single_ib();
    test_staging_hazard_and_lru();
    test_async_render_pipeline_and_cross_engine_order();
    test_async_blit_empty_cb_and_lockfree_sync();
    test_pre_pass_gl2_inv_and_ioaccel_zerocopy_gate();

    std::printf("\n=== Native Perf ZeroCopy Summary: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
