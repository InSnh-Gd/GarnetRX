/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan verification suite for Garnet's pure-native GFX12 memory,
 * surface/descriptor, timeline sync, and GRBA v3 ISA cache subsystems:
 * 1. Seatbelt-free Full-BAR vs Small-BAR classification across all 6 RDNA 4 SKUs,
 *    adaptive Managed/Shared placement, PureVramRecyclePool cross-client zeroing
 *    and separate 128 MiB GTT recycle cap, global zero-page BO, executable VRAM
 *    code heap, and MTLHeap alignment + makeAliasable + placement sub-allocation.
 * 2. Real Mesa ac_compute_surface / libaddrlib (SW_64KB_2D + Inline DCC + mip/
 *    array/cube/3D/BC/depth-stencil) + GFX12 SQ_IMG_RSRC (8 DW) & SQ_IMG_SAMP
 *    (4 DW) via ac_descriptors across all 6 RDNA 4 SKUs + Tier-2 descriptor heap
 *    with mandatory reserved zero-page sentinel at heap_count - 1.
 * 3. 64-bit timeline sync (MTLEvent & MTLSharedEvent) with lock-free monotonic
 *    satisfied-value fast-path (0 redundant TIMELINE_QUERY / TIMELINE_WAIT traps),
 *    cross-process export/import, SUBMIT_TIMELINE satisfied-wait elision, and
 *    device-lost poisoning.
 * 4. GRBA v3 atomic disk ISA cache (full SHA-256 key sensitivity, ELF +
 *    ac_shader_config + reflection round-trip, corrupt-digest rejection,
 *    legacy GRBA v2 graceful miss/invalidation, O_NOFOLLOW symlink refusal,
 *    non-fatal Seatbelt fsync, bundle/codesign partitioning) and gm_pretranslate
 *    worker pool with atomic foreground preemption and GARNET_PRETRANSLATE=0.
 */
#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#include "native/gm_native_cache.h"
#include "native/gm_native_compute_runner.h"
#include "native/gm_native_hazard.h"
#include "native/gm_native_mem.h"
#include "native/gm_native_surface.h"
#include "native/gm_native_sync.h"
#include "rdna4_emu_types.h"

#include "amd/common/ac_binary.h"
#include "amd/common/ac_gpu_info.h"
#include "amd/common/amdgfxregs.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

using namespace gm::native;

static int g_suites_passed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

/* ---- Mock Memory Backend ---- */

struct MockBoBacking {
    std::vector<uint8_t> bytes;
    uint64_t gpu_va = 0;
    MemDomain domain = MemDomain::None;
    uint64_t vm_flags = 0;
    bool cpu_mapped = false;
};

struct MockMemBackend {
    std::mutex mu;
    uint64_t next_va = 0x0000000100000000ull;
    uint32_t next_handle = 1u;
    uint64_t alloc_count = 0;
    uint64_t free_count = 0;
    uint64_t zero_calls = 0;
    bool fail_zero = false;
    bool fail_vram_alloc = false;
    std::unordered_map<uint32_t, MockBoBacking *> live;

    static bool alloc_bo(void *ctx,
                         uint64_t size_bytes,
                         uint64_t alignment,
                         MemDomain domain,
                         uint64_t vm_flags,
                         bool cpu_map,
                         NativeBo *out_bo,
                         std::string *out_error) {
        auto *self = static_cast<MockMemBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        if (self->fail_vram_alloc && domain == MemDomain::Vram) {
            if (out_error)
                *out_error = "mock VRAM OOM";
            return false;
        }
        const uint64_t eff_align = std::max(alignment, kPageBytes);
        const uint64_t va = align_up_u64(self->next_va, eff_align);
        self->next_va = va + size_bytes + kPageBytes;

        auto *backing = new MockBoBacking();
        backing->bytes.assign(static_cast<size_t>(size_bytes), 0xCCu);
        backing->gpu_va = va;
        backing->domain = domain;
        backing->vm_flags = vm_flags;
        backing->cpu_mapped = cpu_map;

        const uint32_t handle = self->next_handle++;
        self->live[handle] = backing;
        self->alloc_count++;

        *out_bo = {};
        out_bo->gpu_va = va;
        out_bo->size = size_bytes;
        out_bo->cpu = cpu_map ? backing->bytes.data() : nullptr;
        out_bo->kms_handle = handle;
        out_bo->bo_opaque = backing;
        out_bo->domain = domain;
        out_bo->vm_flags = vm_flags;
        out_bo->cpu_mapped = cpu_map;
        out_bo->zeroed = false;
        return true;
    }

    static void free_bo(void *ctx, NativeBo *bo) {
        auto *self = static_cast<MockMemBackend *>(ctx);
        if (!bo || bo->kms_handle == 0u)
            return;
        std::lock_guard<std::mutex> lock(self->mu);
        auto it = self->live.find(bo->kms_handle);
        if (it != self->live.end()) {
            delete it->second;
            self->live.erase(it);
            self->free_count++;
        }
        *bo = {};
    }

    static bool zero_bo(void *ctx, NativeBo *bo) {
        auto *self = static_cast<MockMemBackend *>(ctx);
        if (!bo || !bo->bo_opaque)
            return false;
        std::lock_guard<std::mutex> lock(self->mu);
        self->zero_calls++;
        if (self->fail_zero)
            return false;
        auto *backing = static_cast<MockBoBacking *>(bo->bo_opaque);
        std::memset(backing->bytes.data(), 0, backing->bytes.size());
        bo->zeroed = true;
        return true;
    }

    NativeMemBackendOps ops() {
        NativeMemBackendOps o;
        o.alloc_bo = alloc_bo;
        o.free_bo = free_bo;
        o.zero_bo = zero_bo;
        o.ctx = this;
        return o;
    }
};

/* ---- Suite 1: BAR Classification, PureVramRecyclePool, Zero-Page, Code Heap & MTLHeap ---- */

static int test_memory_bar_recycle_and_heap() {
    CHECK(RDNA4_SKU_COUNT == 6);

    /* 1a. Seatbelt-free BAR classification across all 6 virtual RDNA 4 SKUs. */
    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(i));
        CHECK(sku != nullptr);

        struct radeon_info ri = {};
        ri.vram_size_kb = static_cast<uint32_t>(sku->vram_total_bytes / 1024ull);
        ri.vram_vis_size_kb = sku->bar0_visible_bytes / 1024ull;

        const BarClassification bc = classify_bar_from_radeon_info(&ri);
        if (sku->small_bar) {
            CHECK(bc.bar_class == BarClass::SmallBar);
            CHECK(bc.visible_pct < 90u);
        } else {
            CHECK(bc.bar_class == BarClass::FullBar);
            CHECK(bc.visible_pct >= 90u);
        }

        /* Small-BAR adaptive Managed/Shared policy vs Full-BAR VRAM residency. */
        const PlacementDecision p_shared =
            choose_memory_placement(bc.bar_class, StorageMode::Shared, CpuCacheMode::DefaultCache);
        const PlacementDecision p_managed =
            choose_memory_placement(bc.bar_class, StorageMode::Managed, CpuCacheMode::DefaultCache);
        const PlacementDecision p_private =
            choose_memory_placement(bc.bar_class, StorageMode::Private, CpuCacheMode::DefaultCache);
        const PlacementDecision p_memless =
            choose_memory_placement(bc.bar_class, StorageMode::Memoryless, CpuCacheMode::DefaultCache);

        CHECK(p_shared.valid && p_managed.valid && p_private.valid);
        CHECK(!p_memless.valid);
        CHECK(p_private.domain == MemDomain::Vram && !p_private.cpu_mapped);
        if (sku->small_bar) {
            CHECK(p_shared.domain == MemDomain::Gtt && p_shared.cpu_mapped);
            CHECK(p_managed.domain == MemDomain::Gtt && p_managed.cpu_mapped);
        } else {
            CHECK(p_shared.domain == MemDomain::Gtt && p_shared.cpu_mapped); /* the CPU may read it */
            CHECK(p_managed.domain == MemDomain::Vram && p_managed.cpu_mapped);
        }
    }

    /* Boundary checks: 89% => Small-BAR, 90% => Full-BAR, 0 => Unknown. */
    CHECK(classify_bar_from_kb(1000ull, 899ull).bar_class == BarClass::SmallBar);
    CHECK(classify_bar_from_kb(1000ull, 900ull).bar_class == BarClass::FullBar);
    CHECK(classify_bar_from_kb(0ull, 262144ull).bar_class == BarClass::Unknown);

    /* 1b. PureVramRecyclePool: cross-client mandatory zeroing & separate 128 MiB GTT cap. */
    MockMemBackend mock;
    {
        NativeMemoryManager mgr;
        std::string err;
        const BarClassification full_bar = classify_bar_from_kb(16ull * 1024ull * 1024ull,
                                                                16ull * 1024ull * 1024ull);
        CHECK(mgr.init(mock.ops(), full_bar, 64ull * 1024ull,
                       kDefaultVramRecycleCap, kDefaultGttRecycleCap, err));

        /* Global zero-page BO must have canonical non-zero VA and all-zero contents. */
        CHECK(mgr.zero_page_va() != 0ull);
        CHECK(is_canonical_gpu_va(mgr.zero_page_va()));
        CHECK(mgr.zero_page_bo().cpu != nullptr);
        const auto *zbytes = static_cast<const uint8_t *>(mgr.zero_page_bo().cpu);
        for (size_t i = 0; i < kPageBytes; ++i)
            CHECK(zbytes[i] == 0u);

        /* Executable VRAM code heap: AMDGPU_VM_PAGE_EXECUTABLE + 256B align + s_code_end guard. */
        CHECK(mgr.code_heap().domain() == MemDomain::Vram);
        CHECK((mgr.code_heap().vm_flags() & kVmFlagExecutable) != 0ull);
        const uint32_t isa_words[4] = {0xBF810000u, 0xBF800000u, 0xBF800000u, 0xBF810000u};
        const uint32_t other_words[4] = {0xBF800000u, 0xBF800000u, 0xBF800000u, 0xBF810000u};
        uint64_t code_va0 = 0, code_va1 = 0;
        CHECK(mgr.code_heap().upload_isa(isa_words, 4u, code_va0, err));
        CHECK(mgr.code_heap().upload_isa(other_words, 4u, code_va1, err));
        CHECK((code_va0 & (kCodeAlignBytes - 1ull)) == 0ull);
        CHECK((code_va1 & (kCodeAlignBytes - 1ull)) == 0ull);
        CHECK(code_va1 >= code_va0 + sizeof(isa_words) + kCodeGuardBytes);
        {
            /* Code is never freed, so the same code again must not take new memory. A prefix is other code. */
            uint64_t again = 0, prefix = 0, next = 0;
            CHECK(mgr.code_heap().upload_isa(isa_words, 4u, again, err) && again == code_va0);
            CHECK(mgr.code_heap().upload_isa(isa_words, 3u, prefix, err) && prefix > code_va1);
            CHECK(mgr.code_heap().upload_isa(other_words, 4u, again, err) && again == code_va1);
            CHECK(mgr.code_heap().upload_isa(other_words, 2u, next, err) && next == prefix + (code_va1 - code_va0));
            code_va1 = next;
        }
        {
            /* The heap grows, also for a kernel larger than a chunk, and fills gaps in older chunks. */
            NativeCodeHeap &heap = mgr.code_heap();
            const size_t chunks = heap.chunk_count();
            const uint64_t before = heap.capacity_bytes();
            /* With its guard this fills whole pages. */
            std::vector<uint32_t> large(static_cast<size_t>((kMaxCodeChunkBytes - kCodeGuardBytes) / 4u), 0xBF810000u);
            uint64_t large_va = 0, small_va = 0;
            CHECK(heap.upload_isa(large.data(), large.size(), large_va, err));
            CHECK(heap.chunk_count() == chunks + 1u);
            CHECK(heap.capacity_bytes() - before >= kMaxCodeChunkBytes + kCodeChunkTailBytes);
            const uint32_t *end = reinterpret_cast<const uint32_t *>(heap.last_chunk_end());
            CHECK(end[-1] == kGfx12IsaCodeEnd && end[-static_cast<ptrdiff_t>(kCodeChunkTailBytes / 4u)] == kGfx12IsaCodeEnd);
            CHECK(heap.upload_isa(isa_words, 1u, small_va, err));
            CHECK(heap.chunk_count() == chunks + 1u);
            CHECK(small_va == code_va1 + kCodeAlignBytes);
        }

        /* Cross-client VRAM reuse MUST zero dirty bytes before handing to client 2. */
        NativeBo b1 = {};
        bool reused = false;
        CHECK(mgr.alloc_resource(48u * 1024u, kPageBytes, StorageMode::Shared,
                                 CpuCacheMode::WriteCombined, 101u, false, b1, &reused, err));
        CHECK(!reused);
        CHECK(b1.domain == MemDomain::Vram);
        CHECK(b1.size == 64u * 1024u); /* Rounded up to 64 KiB bucket */
        std::memset(b1.cpu, 0xA5, static_cast<size_t>(b1.size));
        const uint64_t orig_va = b1.gpu_va;
        mgr.free_resource(b1);

        {
            uint8_t mem[64];
            std::memset(mem, 0xAB, sizeof(mem));
            NativeBuffer stale{};
            stale.cpu = mem;
            stale.is_stale = true;
            clear_stale_buffer(stale, 48u, 8u, 16u);
            bool ok = !stale.is_stale;
            for (unsigned i = 0u; i < 64u; ++i)
                ok = ok && mem[i] == ((i >= 8u && i < 24u) || i >= 48u ? 0xABu : 0u);
            CHECK(ok);
        }
        /* Same-owner reuse skips re-zeroing when require_zeroed=false. */
        NativeBo b_same = {};
        const uint64_t z_before_same = mock.zero_calls;
        CHECK(mgr.alloc_resource(48u * 1024u, kPageBytes, StorageMode::Shared,
                                 CpuCacheMode::WriteCombined, 101u, false, b_same, &reused, err));
        CHECK(reused);
        CHECK(b_same.gpu_va == orig_va);
        CHECK(mock.zero_calls == z_before_same);
        std::memset(b_same.cpu, 0x5A, static_cast<size_t>(b_same.size));
        mgr.free_resource(b_same);

        /* Cross-client reuse (owner 202 != 101) MUST zero all bytes! */
        NativeBo b_other = {};
        const uint64_t z_before_cross = mock.zero_calls;
        CHECK(mgr.alloc_resource(48u * 1024u, kPageBytes, StorageMode::Shared,
                                 CpuCacheMode::WriteCombined, 202u, false, b_other, &reused, err));
        CHECK(reused);
        CHECK(b_other.gpu_va == orig_va);
        CHECK(b_other.zeroed);
        CHECK(mock.zero_calls == z_before_cross + 1u);
        const auto *ob = static_cast<const uint8_t *>(b_other.cpu);
        for (size_t i = 0; i < b_other.size; ++i)
            CHECK(ob[i] == 0u);

        /* Fail-closed cross-client zeroing failure: evicts dirty BO and allocates fresh BO. */
        std::memset(b_other.cpu, 0xEE, static_cast<size_t>(b_other.size));
        mgr.free_resource(b_other);
        mock.fail_zero = true;
        NativeBo b_fresh = {};
        CHECK(mgr.alloc_resource(48u * 1024u, kPageBytes, StorageMode::Shared,
                                 CpuCacheMode::WriteCombined, 303u, false, b_fresh, &reused, err));
        CHECK(!reused);
        CHECK(b_fresh.gpu_va != orig_va);
        mock.fail_zero = false;
        mgr.free_resource(b_fresh);

        /* Separate 128 MiB per-process GTT recycle cap independent of 256 MiB VRAM cap. */
        PureVramRecyclePool *pool = mgr.recycle_pool();
        CHECK(pool != nullptr);
        const uint64_t vram_vm = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
        /* Cache 192 MiB in VRAM (3 x 64 MiB): fits under 256 MiB VRAM cap. */
        for (int k = 0; k < 3; ++k) {
            NativeBo vb = {};
            CHECK(pool->acquire(64ull << 20, kPageBytes, MemDomain::Vram, vram_vm, false, 1u, false,
                                vb, &reused, err));
            pool->recycle(vb);
        }
        /* Wait: recycling 1 then acquiring reuses it; allocate all 3 simultaneously first! */
        pool->flush_all();
        std::vector<NativeBo> vram_bos(3);
        for (int k = 0; k < 3; ++k) {
            CHECK(pool->acquire(64ull << 20, kPageBytes, MemDomain::Vram, vram_vm, false, 1u, false,
                                vram_bos[static_cast<size_t>(k)], &reused, err));
        }
        for (auto &vb : vram_bos)
            pool->recycle(vb);
        CHECK(pool->stats().vram_cached_bytes == (192ull << 20));

        /* Allocate 3 x 64 MiB = 192 MiB in GTT and recycle all 3: GTT cap MUST hold <= 128 MiB! */
        std::vector<NativeBo> gtt_bos(3);
        for (int k = 0; k < 3; ++k) {
            CHECK(pool->acquire(64ull << 20, kPageBytes, MemDomain::Gtt, vram_vm, true, 1u, false,
                                gtt_bos[static_cast<size_t>(k)], &reused, err));
        }
        for (auto &gb : gtt_bos)
            pool->recycle(gb);
        const RecyclePoolStats st = pool->stats();
        CHECK(st.vram_cached_bytes == (192ull << 20));
        CHECK(st.gtt_cached_bytes == (128ull << 20));
        CHECK(st.cap_evictions >= 1u);

        /* Idle recycle entries survive >2 s under the default 15 s reap threshold
         * and reap once past the configured threshold; free_bo always runs with mu_ unlocked. */
        static_assert(kRecycleIdleReapNs == 15ull * 1000ull * 1000ull * 1000ull,
                      "default idle reap threshold must be 15 s");
        PureVramRecyclePool idle_pool(mock.ops(), 1ull << 20, 1ull << 20);
        /* Compressed textures: reused only when enabled and for an exact match. */
        {
            PureVramRecyclePool dcc_pool(mock.ops(), 8ull << 20, 1ull << 20);
            NativeBo d{}, got{};
            std::string derr;
            const uint64_t size = 3ull * 262144ull, align = 262144ull, flags = 3ull;
            auto make = [&]() -> int {
                CHECK(dcc_pool.acquire(1ull << 20, 4096ull, MemDomain::Vram, flags, false, 9ull, false, d, nullptr, derr));
                d.has_gfx12_dcc = true; d.size = size; d.phys_align = align; d.vm_flags = flags;
                return 0;
            };
            CHECK(make() == 0);
            dcc_pool.recycle(d);
            CHECK(!dcc_pool.reuse_dcc(size, align, flags, 9ull, got) && dcc_pool.stats().vram_cached_bytes == 0ull);
            dcc_pool.set_recycle_dcc(true);
            CHECK(make() == 0);
            const uint64_t va = d.gpu_va;
            dcc_pool.recycle(d);
            CHECK(dcc_pool.stats().vram_cached_bytes == size);
            CHECK(!dcc_pool.reuse_dcc(size, align, flags, 8ull, got)); /* another owner */
            CHECK(!dcc_pool.reuse_dcc(size, 65536ull, flags, 9ull, got));
            CHECK(!dcc_pool.reuse_dcc(size + 262144ull, align, flags, 9ull, got));
            CHECK(PureVramRecyclePool::dcc_class_size(size) == size);
            CHECK(PureVramRecyclePool::dcc_class_size((33ull << 20) + 1ull) == 36ull << 20);
            CHECK(PureVramRecyclePool::dcc_class_size((256ull << 20) + 4096ull) == (256ull << 20) + 4096ull);
            /* An ordinary allocation never gets compressed memory. */
            CHECK(dcc_pool.acquire(1ull << 20, 4096ull, MemDomain::Vram, flags, false, 9ull, false, d, nullptr, derr));
            CHECK(!d.has_gfx12_dcc && d.gpu_va != va);
            dcc_pool.recycle(d);
            CHECK(dcc_pool.reuse_dcc(size, align, flags, 9ull, got) && got.gpu_va == va && got.has_gfx12_dcc);
            dcc_pool.recycle(got);
            /* A smaller request takes the cached BO only while little of it is wasted. */
            CHECK(!dcc_pool.reuse_dcc(size / 2ull, align, flags, 9ull, got));
            const uint64_t cached = dcc_pool.stats().vram_cached_bytes;
            CHECK(dcc_pool.reuse_dcc(size - size / 8ull, align, flags, 9ull, got) && got.gpu_va == va &&
                  got.size == size && dcc_pool.stats().vram_cached_bytes == cached - size);
            dcc_pool.recycle(got);
        }
        /* Dirty memory is cleared in the background: an allocation never waits for it, never gets
         * memory whose clear has not finished, and a BO is freed only after its clear. */
        {
            struct AsyncCtx {
                MockMemBackend *inner;
                PureVramRecyclePool *pool;
                NativeBo reentrant;
                std::vector<NativeBo> clearing;
                uint64_t seq, done;
                uint32_t waits;
                bool fail;
            } actx{&mock, nullptr, {}, {}, 0ull, 0ull, 0u, false};
            NativeMemBackendOps aops{};
            aops.ctx = &actx;
            aops.alloc_bo = [](void *c, uint64_t sz, uint64_t al, MemDomain dom, uint64_t vm, bool map,
                               NativeBo *out, std::string *e) {
                auto *a = static_cast<AsyncCtx *>(c);
                if (!a->inner->ops().alloc_bo(a->inner, sz, al, dom, vm, map, out, e)) return false;
                out->zeroed = true;
                return true;
            };
            aops.free_bo = [](void *c, NativeBo *bo) {
                auto *a = static_cast<AsyncCtx *>(c);
                a->inner->ops().free_bo(a->inner, bo);
            };
            aops.zero_bos_async = [](void *c, const std::vector<NativeBo> &bos, uint64_t *seq) {
                auto *a = static_cast<AsyncCtx *>(c);
                if (a->reentrant.gpu_va) a->pool->recycle(a->reentrant); /* a submit frees retired buffers */
                if (a->fail) return false;
                a->clearing.insert(a->clearing.end(), bos.begin(), bos.end());
                *seq = ++a->seq;
                return true;
            };
            aops.zero_done = [](void *c, uint64_t seq, bool wait) {
                auto *a = static_cast<AsyncCtx *>(c);
                if (seq > a->done && wait) { a->waits++; a->done = seq; }
                return seq <= a->done;
            };
            const uint64_t kb64 = 64ull * 1024ull;
            PureVramRecyclePool pool(aops, 2ull * kb64, kb64);
            actx.pool = &pool;
            NativeBo a{}, b{}, c{};
            std::string aerr;
            auto get = [&](NativeBo &bo) -> int {
                bool hit = false;
                CHECK(pool.acquire(kb64, kPageBytes, MemDomain::Vram, vram_vm, false, 1u, true, bo, &hit, aerr));
                CHECK(bo.zeroed && bo.zero_seq == 0ull);
                return hit;
            };
            CHECK(!get(a) && !get(b));
            const uint64_t va = a.gpu_va;
            pool.recycle(a);
            CHECK(!get(c) && actx.seq == 1ull && actx.clearing.size() == 1u && actx.clearing[0].gpu_va == va);
            CHECK(!get(a) && actx.seq == 1ull && actx.waits == 0u); /* still being cleared */
            actx.done = 1ull;
            NativeBo hit{};
            CHECK(get(hit) && hit.gpu_va == va && actx.waits == 0u && pool.stats().async_zeroes == 1u);

            actx.fail = true; /* no clear was started: the BO stays dirty and is not handed out */
            pool.recycle(hit);
            CHECK(!get(hit) && hit.gpu_va != va && pool.stats().async_zeroes == 1u);
            actx.fail = false;
            actx.reentrant = b;
            NativeBo d{};
            CHECK(!get(d) && actx.seq == 2ull && pool.stats().vram_cached_bytes == 2ull * kb64);
            pool.recycle(c); /* over the cap: evicts the oldest BO, which the GPU still clears */
            CHECK(actx.waits == 1u && pool.stats().cap_evictions == 1u);
            for (NativeBo *bo : {&a, &hit, &d}) aops.free_bo(&actx, bo);
        }
        NativeBo idle_bo = {};
        CHECK(idle_pool.acquire(64ull * 1024ull, kPageBytes, MemDomain::Vram, vram_vm,
                                false, 1u, false, idle_bo, &reused, err));
        const uint64_t idle_va = idle_bo.gpu_va;
        idle_pool.recycle(idle_bo);
        std::this_thread::sleep_for(std::chrono::milliseconds(2100));
        NativeBo after_pause = {};
        CHECK(idle_pool.acquire(64ull * 1024ull, kPageBytes, MemDomain::Vram, vram_vm,
                                false, 1u, false, after_pause, &reused, err));
        CHECK(reused && after_pause.gpu_va == idle_va && idle_pool.stats().idle_evictions == 0u);
        idle_pool.recycle(after_pause);

        struct ReentrantFreeCtx {
            MockMemBackend *inner = nullptr;
            PureVramRecyclePool *pool = nullptr;
            uint32_t free_calls = 0u;
            uint32_t reentrant_acquires = 0u;
            bool in_reentrant = false;
            bool ok = true;
        };
        ReentrantFreeCtx rctx{&mock, nullptr, 0u, 0u, false, true};
        NativeMemBackendOps reentrant_ops{};
        reentrant_ops.ctx = &rctx;
        reentrant_ops.alloc_bo = [](void *c, uint64_t sz, uint64_t al, MemDomain dom,
                                    uint64_t vm, bool map, NativeBo *out, std::string *e) {
            auto *rc = static_cast<ReentrantFreeCtx *>(c);
            return rc->inner->ops().alloc_bo(rc->inner, sz, al, dom, vm, map, out, e);
        };
        reentrant_ops.zero_bo = [](void *c, NativeBo *bo) {
            auto *rc = static_cast<ReentrantFreeCtx *>(c);
            return rc->inner->ops().zero_bo(rc->inner, bo);
        };
        reentrant_ops.free_bo = [](void *c, NativeBo *bo) {
            auto *rc = static_cast<ReentrantFreeCtx *>(c);
            ++rc->free_calls;
            if (rc->pool && !rc->in_reentrant) {
                rc->in_reentrant = true;
                const RecyclePoolStats snap = rc->pool->stats();
                (void)snap;
                NativeBo probe = {};
                bool probe_reused = false;
                std::string perr;
                if (rc->pool->acquire(4096ull, kPageBytes, MemDomain::Vram,
                                      kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc,
                                      false, 7u, false, probe, &probe_reused, perr)) {
                    ++rc->reentrant_acquires;
                    rc->inner->ops().free_bo(rc->inner, &probe);
                } else {
                    rc->ok = false;
                }
                rc->in_reentrant = false;
            }
            rc->inner->ops().free_bo(rc->inner, bo);
        };

        PureVramRecyclePool unlocked_pool(reentrant_ops, 64ull * 1024ull, 64ull * 1024ull,
                                          50ull * 1000ull * 1000ull);
        rctx.pool = &unlocked_pool;

        /* Cap eviction via recycle() must destroy victims with mu_ unlocked. */
        NativeBo cap_a = {}, cap_b = {};
        CHECK(unlocked_pool.acquire(64ull * 1024ull, kPageBytes, MemDomain::Vram, vram_vm,
                                    false, 1u, false, cap_a, &reused, err));
        CHECK(unlocked_pool.acquire(64ull * 1024ull, kPageBytes, MemDomain::Vram, vram_vm,
                                    false, 1u, false, cap_b, &reused, err));
        unlocked_pool.recycle(cap_a);
        unlocked_pool.recycle(cap_b);
        CHECK(unlocked_pool.stats().cap_evictions == 1u && rctx.free_calls >= 1u &&
              rctx.reentrant_acquires >= 1u && rctx.ok);

        /* Idle reap past threshold must destroy victims with mu_ unlocked. */
        std::this_thread::sleep_for(std::chrono::milliseconds(70));
        NativeBo after_reap = {};
        CHECK(unlocked_pool.acquire(64ull * 1024ull, kPageBytes, MemDomain::Vram, vram_vm,
                                    false, 1u, false, after_reap, &reused, err));
        CHECK(!reused && unlocked_pool.stats().idle_evictions >= 1u && rctx.ok);
        unlocked_pool.recycle(after_reap);

        /* flush_all() / flush_domain() must also destroy victims with mu_ unlocked. */
        const uint32_t frees_before_flush = rctx.free_calls;
        unlocked_pool.flush_all();
        CHECK(rctx.free_calls > frees_before_flush && rctx.ok);
        rctx.pool = nullptr;

        /* 1c. NativeHeap (MTLHeap): 256B linear, 64 KiB SW_64KB_2D tiled, makeAliasable & useHeap gate. */
        NativeBo heap_bo = {};
        CHECK(pool->acquire(256ull * 1024ull, kTiled64KAlignBytes, MemDomain::Vram,
                            vram_vm, true, 1u, false, heap_bo, &reused, err));
        NativeHeap heap;
        CHECK(heap.init(heap_bo, HeapType::Automatic, StorageMode::Shared));
        CHECK(heap.max_available_size(kTiled64KAlignBytes) == 256ull * 1024ull);

        HeapSuballoc lin0 = {};
        CHECK(heap.suballocate_linear(100u, lin0));
        CHECK(lin0.offset == 0ull);
        CHECK(lin0.size == kLinearAlignBytes);
        CHECK((lin0.gpu_va & (kLinearAlignBytes - 1ull)) == 0ull);

        HeapSuballoc tiled0 = {};
        CHECK(heap.suballocate_tiled_64k(65536u, tiled0));
        CHECK(tiled0.offset == kTiled64KAlignBytes);
        CHECK((tiled0.gpu_va & (kTiled64KAlignBytes - 1ull)) == 0ull);
        CHECK(tiled0.size == kTiled64KAlignBytes);

        /* Explicit resource aliasing (makeAliasable): tiled1 reuses tiled0's exact 64 KiB slot! */
        CHECK(!heap.is_aliasable(tiled0.alloc_id));
        CHECK(heap.make_aliasable(tiled0.alloc_id));
        CHECK(heap.is_aliasable(tiled0.alloc_id));
        CHECK(heap.make_aliasable(tiled0.alloc_id)); /* Idempotent */

        HeapSuballoc tiled1 = {};
        CHECK(heap.suballocate_tiled_64k(65536u, tiled1));
        CHECK(tiled1.offset == tiled0.offset);
        CHECK(tiled1.reused);

        /* Freeing already-aliasable tiled0 MUST NOT free or corrupt live tiled1's span! */
        CHECK(heap.free_suballoc(tiled0.alloc_id));
        CHECK(heap.current_allocated_size() == lin0.size + tiled1.size);

        /* In-flight useHeap gate defers aliasable interval release until end_use_heap(). */
        heap.begin_use_heap();
        CHECK(heap.make_aliasable(tiled1.alloc_id));
        CHECK(heap.current_allocated_size() == lin0.size + tiled1.size);
        heap.end_use_heap();
        CHECK(heap.current_allocated_size() == lin0.size);

        CHECK(heap.free_suballoc(tiled1.alloc_id));
        CHECK(heap.free_suballoc(lin0.alloc_id));
        CHECK(heap.current_allocated_size() == 0ull);
        CHECK(heap.max_available_size(kTiled64KAlignBytes) == 256ull * 1024ull);

        /* Placement heap overlap guard. */
        NativeHeap pheap;
        CHECK(pheap.init(heap_bo, HeapType::Placement, StorageMode::Shared));
        HeapSuballoc pa = {}, pb = {};
        CHECK(pheap.suballocate_at(65536ull, 65536ull, kTiled64KAlignBytes, pa));
        CHECK(!pheap.suballocate_at(65536ull, 4096ull, kLinearAlignBytes, pb)); /* Overlap rejected */
        CHECK(pheap.suballocate_at(0ull, 4096ull, kLinearAlignBytes, pb));
        CHECK(pheap.free_suballoc(pa.alloc_id));
        CHECK(pheap.free_suballoc(pb.alloc_id));

        pool->recycle(heap_bo);
        mgr.shutdown();
    }
    /* Every mock BO allocated must be cleanly freed (zero leaks). */
    CHECK(mock.live.empty());
    CHECK(mock.alloc_count == mock.free_count);
    ++g_suites_passed;
    return 0;
}

/* ---- Suite 2: Real Mesa ac_compute_surface + ac_descriptors + Tier-2 Sentinel Heap ---- */

static int test_surface_descriptors_and_tier2_heap() {
    std::string err;

    /* 2a. Verify real Mesa ac_addrlib + ac_compute_surface across all 6 RDNA 4 SKUs. */
    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(i));
        CHECK(sku != nullptr);

        NativeSurfaceContext ctx;
        CHECK(ctx.init_for_gfx12_sku(sku->is_navi48, sku->num_se, sku->num_cu_total,
                                     sku->vram_total_bytes, sku->bar0_visible_bytes, err));
        CHECK(ctx.is_initialized());
        CHECK(ctx.max_alignment() >= kLinearAlignBytes);

        /* Tiled 2D SW_64KB_2D + GFX12 Inline DCC + mipmaps. */
        NativeTextureDesc td2d;
        td2d.texture_type = TextureType::Tex2D;
        td2d.pixel_format = PixelFormat::RGBA8Unorm;
        td2d.width = 512u;
        td2d.height = 512u;
        td2d.mipmap_levels = 10u;
        td2d.force_sw_64kb_2d = true;
        td2d.allow_dcc = true;

        NativeTextureDesc mipArray = td2d;
        mipArray.array_length = 4u;
        CHECK(!native_texture_dcc_allowed(mipArray));
        NativeSurfaceLayout mipArrayLayout;
        CHECK(ctx.compute_layout(mipArray, mipArrayLayout, err));
        CHECK(!mipArrayLayout.gfx12_dcc_enabled);

        /* An IOSurface is shared with the kernel and other processes, which address it without a
         * tile rotation, so no format may get one. The rotation is a counter: ask several times. */
        for (PixelFormat fmt : {PixelFormat::R32Uint, PixelFormat::RG11B10Float, PixelFormat::BGRA8Unorm,
                                PixelFormat::RGBA16Float, PixelFormat::BGR10_XR}) {
            for (uint32_t i = 0u; i < 4u; ++i) {
                NativeTextureDesc shared = td2d;
                shared.pixel_format = fmt;
                shared.mipmap_levels = 1u;
                shared.scanout = true;
                NativeSurfaceLayout sharedLayout;
                CHECK(ctx.compute_layout(shared, sharedLayout, err));
                CHECK(sharedLayout.swizzle_mode == kAddr3_64KB_2D);
                CHECK(sharedLayout.tile_swizzle == 0u);
            }
        }

        NativeSurfaceLayout lay2d;
        CHECK(ctx.compute_layout(td2d, lay2d, err));
        CHECK(lay2d.valid);
        CHECK(!lay2d.is_linear);
        CHECK(lay2d.swizzle_mode == kAddr3_64KB_2D);
        CHECK(lay2d.gfx12_dcc_enabled);
        CHECK(lay2d.alignment >= kTiled64KAlignBytes);
        CHECK(lay2d.total_size >= 512ull * 512ull * 4ull);

        /* Materialize exact GFX12 8-DW SQ_IMG_RSRC descriptor. */
        const uint64_t tex_va = 0x0000000101000000ull; /* 16 MiB aligned */
        NativeTextureViewDesc vd2d;
        vd2d.view_type = TextureType::Tex2D;
        vd2d.allow_dcc = true;
        vd2d.write_compress_enable = true;

        uint32_t rsrc[8] = {};
        CHECK(ctx.build_image_descriptor(lay2d, tex_va, vd2d, rsrc, err));
        /* Verify hardware GFX12 fields: base VA >> 8, TYPE=2D, SW_MODE=ADDR3_64KB_2D, COMPRESSION_EN=1. */
        CHECK((rsrc[0] & 0xFFFFFF00u) == (static_cast<uint32_t>(tex_va >> 8) & 0xFFFFFF00u));
        CHECK(G_00A004_FORMAT_GFX12(rsrc[1]) != 0u);
        CHECK(G_00A004_MAX_MIP_GFX12(rsrc[1]) == 9u);
        CHECK(G_00A00C_TYPE(rsrc[3]) == V_008F1C_SQ_RSRC_IMG_2D);
        CHECK(G_00A00C_SW_MODE(rsrc[3]) == kAddr3_64KB_2D);
        CHECK(G_00A018_COMPRESSION_EN(rsrc[6]) == 1u);
        CHECK(G_00A018_WRITE_COMPRESS_ENABLE(rsrc[6]) == 1u);

        /* Misaligned VA must fail closed. */
        CHECK(!ctx.build_image_descriptor(lay2d, tex_va + 256ull, vd2d, rsrc, err));
        /* Zero VA must fail closed. */
        CHECK(!ctx.build_image_descriptor(lay2d, 0ull, vd2d, rsrc, err));
    }

    /* 2b. Verify 2D array, cubemap, cube array, 3D, BC1-BC7, and depth/stencil layouts + descriptors. */
    NativeSurfaceContext ctx;
    CHECK(ctx.init_for_gfx12_sku(false, 2u, 32u, 16ull << 30, 16ull << 30, err));

    const uint64_t aligned_va = 0x0000000200000000ull;

    /* 2D Array */
    {
        NativeTextureDesc td;
        td.texture_type = TextureType::Tex2DArray;
        td.pixel_format = PixelFormat::RGBA16Float;
        td.width = 256u;
        td.height = 128u;
        td.mipmap_levels = 4u;
        td.array_length = 8u;
        td.force_sw_64kb_2d = true;
        NativeSurfaceLayout lay;
        CHECK(ctx.compute_layout(td, lay, err));
        CHECK(lay.swizzle_mode == kAddr3_64KB_2D);
        CHECK(lay.total_size >= 256ull * 128ull * 8ull * 8ull);

        NativeTextureViewDesc vd;
        vd.view_type = TextureType::Tex2DArray;
        vd.first_layer = 2u;
        vd.layer_count = 4u;
        uint32_t d[8] = {};
        CHECK(ctx.build_image_descriptor(lay, aligned_va, vd, d, err));
        CHECK(G_00A00C_TYPE(d[3]) == V_008F1C_SQ_RSRC_IMG_2D_ARRAY);
        CHECK(G_00A010_BASE_ARRAY(d[4]) == 2u);
        CHECK(G_00A010_DEPTH_GFX12(d[4]) == 5u); /* last accessible layer = 2 + 4 - 1 */
    }

    /* 3D Volume texture */
    {
        NativeTextureDesc td;
        td.texture_type = TextureType::Tex3D;
        td.pixel_format = PixelFormat::RGBA8Unorm;
        td.width = 64u;
        td.height = 64u;
        td.depth = 32u;
        td.mipmap_levels = 5u;
        NativeSurfaceLayout lay;
        CHECK(ctx.compute_layout(td, lay, err));
        CHECK(!lay.is_linear);
        CHECK(lay.total_size >= 64ull * 64ull * 32ull * 4ull);

        NativeTextureViewDesc vd;
        vd.view_type = TextureType::Tex3D;
        uint32_t d[8] = {};
        CHECK(ctx.build_image_descriptor(lay, aligned_va, vd, d, err));
        CHECK(G_00A00C_TYPE(d[3]) == V_008F1C_SQ_RSRC_IMG_3D);
        CHECK(G_00A010_DEPTH_GFX12(d[4]) == 31u);
    }

    /* Cubemap & Cubemap Array */
    {
        NativeTextureDesc td;
        td.texture_type = TextureType::TexCubeArray;
        td.pixel_format = PixelFormat::RGBA16Float;
        td.width = 128u;
        td.height = 128u;
        td.mipmap_levels = 3u;
        td.array_length = 2u; /* 12 faces */
        NativeSurfaceLayout lay;
        CHECK(ctx.compute_layout(td, lay, err));
        CHECK(lay.total_size >= 128ull * 128ull * 8ull * 12ull);
        NativeTextureViewDesc vd;
        vd.view_type = TextureType::TexCubeArray;
        uint32_t d[8] = {};
        CHECK(ctx.build_image_descriptor(lay, aligned_va, vd, d, err));
        CHECK(G_00A00C_TYPE(d[3]) == V_008F1C_SQ_RSRC_IMG_CUBE);
        CHECK(G_00A010_DEPTH_GFX12(d[4]) == 11u);
    }

    /* Depth32Float_Stencil8: separate depth and stencil plane views! */
    {
        NativeTextureDesc td;
        td.texture_type = TextureType::Tex2D;
        td.pixel_format = PixelFormat::Depth32Float_Stencil8;
        td.width = 256u;
        td.height = 256u;
        td.mipmap_levels = 1u;
        NativeSurfaceLayout lay;
        CHECK(ctx.compute_layout(td, lay, err));
        CHECK(lay.has_stencil);
        CHECK(lay.stencil_offset > 0ull);
        CHECK(lay.stencil_size > 0ull);

        NativeTextureViewDesc vd_z;
        vd_z.view_type = TextureType::Tex2D;
        vd_z.is_stencil = false;
        uint32_t dz[8] = {};
        CHECK(ctx.build_image_descriptor(lay, aligned_va, vd_z, dz, err));
        CHECK(G_00A004_FORMAT_GFX12(dz[1]) != 0u);

        NativeTextureViewDesc vd_s;
        vd_s.view_type = TextureType::Tex2D;
        vd_s.view_format = PixelFormat::X32_Stencil8;
        vd_s.is_stencil = true;
        uint32_t ds[8] = {};
        CHECK(ctx.build_image_descriptor(lay, aligned_va, vd_s, ds, err));
        CHECK(G_00A004_FORMAT_GFX12(ds[1]) != 0u);
        /* Stencil base VA must incorporate surf.u.gfx9.zs.stencil_offset. */
        CHECK(ds[0] != dz[0]);
    }

    /* 2c. Exhaustively validate EVERY Metal pixel format in the table through real Mesa. */
    size_t fmt_count = 0;
    const PixelFormatInfo *table = pixel_format_table(&fmt_count);
    CHECK(table != nullptr && fmt_count >= 55u);
    for (size_t i = 0; i < fmt_count; ++i) {
        const PixelFormatInfo &fi = table[i];
        if (fi.mtl_format == PixelFormat::X32_Stencil8)
            continue; /* View-only format tested above */

        NativeTextureDesc td;
        td.texture_type = TextureType::Tex2D;
        td.pixel_format = fi.mtl_format;
        td.width = 64u;
        td.height = 64u;
        td.mipmap_levels = 1u;
        td.allow_dcc = !fi.is_compressed;

        NativeSurfaceLayout lay;
        CHECK(ctx.compute_layout(td, lay, err));
        CHECK(lay.total_size > 0ull);

        NativeTextureViewDesc vd;
        vd.view_type = TextureType::Tex2D;
        vd.is_stencil = (fi.mtl_format == PixelFormat::Stencil8);
        uint32_t d[8] = {};
        CHECK(ctx.build_image_descriptor(lay, aligned_va, vd, d, err));
        CHECK(G_00A004_FORMAT_GFX12(d[1]) != 0u);

        /* Verify BGRA8 swaps R/B channels (Z,Y,X,W) in SQ_IMG_RSRC DST_SEL and sets BC_SWIZZLE_ZYXW. */
        if (fi.mtl_format == PixelFormat::BGRA8Unorm ||
            fi.mtl_format == PixelFormat::BGRA8Unorm_sRGB) {
            CHECK(G_00A00C_DST_SEL_X_GFX10(d[3]) == V_008F0C_SQ_SEL_Z);
            CHECK(G_00A00C_DST_SEL_Y_GFX10(d[3]) == V_008F0C_SQ_SEL_Y);
            CHECK(G_00A00C_DST_SEL_Z_GFX10(d[3]) == V_008F0C_SQ_SEL_X);
            CHECK(G_00A00C_DST_SEL_W_GFX10(d[3]) == V_008F0C_SQ_SEL_W);
            CHECK(G_00A00C_BC_SWIZZLE(d[3]) == kGfx12BcSwizzleZyxw);
        }
        if (fi.mtl_format == PixelFormat::A8Unorm) {
            CHECK(G_00A00C_BC_SWIZZLE(d[3]) == kGfx12BcSwizzleWxyz);
        }
    }

    /* 2d. GFX12 4-DW SQ_IMG_SAMP descriptor via real Mesa ac_build_sampler_descriptor. */
    NativeSamplerDesc sd;
    sd.s_address_mode = SamplerAddressMode::Repeat;
    sd.t_address_mode = SamplerAddressMode::MirrorRepeat;
    sd.r_address_mode = SamplerAddressMode::ClampToEdge;
    sd.min_filter = SamplerMinMagFilter::Linear;
    sd.mag_filter = SamplerMinMagFilter::Linear;
    sd.mip_filter = SamplerMipFilter::Linear;
    sd.max_anisotropy = 8u;
    sd.lod_min_clamp = 1.0f;
    sd.lod_max_clamp = 12.0f;
    sd.compare_enable = true;
    sd.compare_function = CompareFunction::LessEqual;
    sd.border_color = SamplerBorderColor::OpaqueWhite;

    uint32_t samp[4] = {};
    CHECK(ctx.build_sampler_descriptor(sd, samp, err));
    CHECK(G_008F30_CLAMP_X(samp[0]) == V_008F30_SQ_TEX_WRAP);
    CHECK(G_008F30_CLAMP_Y(samp[0]) == V_008F30_SQ_TEX_MIRROR);
    CHECK(G_008F30_CLAMP_Z(samp[0]) == V_008F30_SQ_TEX_CLAMP_LAST_TEXEL);
    CHECK(G_008F30_MAX_ANISO_RATIO(samp[0]) == 3u); /* 8x */
    CHECK(G_008F30_DEPTH_COMPARE_FUNC(samp[0]) == V_008F30_SQ_TEX_DEPTH_COMPARE_LESSEQUAL);
    CHECK(G_008F38_XY_MAG_FILTER(samp[2]) == V_008F38_SQ_TEX_XY_FILTER_ANISO_BILINEAR);
    CHECK(G_008F38_XY_MIN_FILTER(samp[2]) == V_008F38_SQ_TEX_XY_FILTER_ANISO_BILINEAR);
    CHECK(G_008F38_MIP_FILTER(samp[2]) == V_008F38_SQ_TEX_MIP_FILTER_LINEAR);
    CHECK(G_008F3C_BORDER_COLOR_TYPE(samp[3]) == V_008F3C_SQ_TEX_BORDER_COLOR_OPAQUE_WHITE);
    CHECK(!G_008F30_DISABLE_CUBE_WRAP(samp[0]));
    sd.border_color = SamplerBorderColor::Custom;
    sd.border_color_index = 4095u;
    sd.cube_seams = true;
    CHECK(ctx.build_sampler_descriptor(sd, samp, err));
    CHECK(G_008F3C_BORDER_COLOR_TYPE(samp[3]) == V_008F3C_SQ_TEX_BORDER_COLOR_REGISTER);
    CHECK(G_008F3C_BORDER_COLOR_PTR_GFX11(samp[3]) == 4095u);
    CHECK(G_008F30_DISABLE_CUBE_WRAP(samp[0]));
    sd.border_color_index = 4096u;
    CHECK(!ctx.build_sampler_descriptor(sd, samp, err));

    /* Extreme/NaN LOD clamps (-128 / FLT_MAX / NaN) must sanitize cleanly without corrupting SQ_IMG_SAMP. */
    sd.border_color = SamplerBorderColor::OpaqueBlack;
    sd.border_color_index = 0u;
    sd.lod_min_clamp = kMetalZeroDerivUnclampedLod;
    sd.lod_max_clamp = std::numeric_limits<float>::quiet_NaN();
    sd.lod_bias = std::numeric_limits<float>::quiet_NaN();
    CHECK(ctx.build_sampler_descriptor(sd, samp, err));
    CHECK(G_008F34_MIN_LOD_GFX12(samp[1]) == 0u);
    CHECK(G_008F34_MAX_LOD_GFX12(samp[1]) == (17u << 8));
    CHECK(G_008F38_LOD_BIAS(samp[2]) == 0u);

    /* 2e. Tier-2 Global Descriptor Heap with mandatory valid zero-page sentinel at heap_count - 1. */
    const uint64_t zero_page_va = 0x0000000100004000ull;
    uint32_t sentinel[8] = {};
    CHECK(ctx.build_zero_page_image_sentinel(zero_page_va, sentinel, err));
    CHECK((sentinel[0] & 0xFFFFFF00u) == (static_cast<uint32_t>(zero_page_va >> 8) & 0xFFFFFF00u));
    CHECK(G_00A004_FORMAT_GFX12(sentinel[1]) != 0u);
    CHECK(G_00A00C_TYPE(sentinel[3]) == V_008F1C_SQ_RSRC_IMG_2D);

    constexpr uint32_t kHeapCount = 16u;
    std::vector<uint32_t> heap_mem(kHeapCount * NativeDescriptorHeap::kImageDescDwords, 0xDEADBEEFu);
    NativeDescriptorHeap desc_heap;
    /* Reject heap_count < 2 or all-zero sentinel. */
    uint32_t bad_sentinel[8] = {};
    CHECK(!desc_heap.init(heap_mem.data(), aligned_va, 1u, 8u, sentinel, err));
    CHECK(!desc_heap.init(heap_mem.data(), aligned_va, kHeapCount, 8u, bad_sentinel, err));

    CHECK(desc_heap.init(heap_mem.data(), aligned_va, kHeapCount,
                         NativeDescriptorHeap::kImageDescDwords, sentinel, err));
    CHECK(desc_heap.sentinel_index() == kHeapCount - 1u);
    CHECK(desc_heap.usable_capacity() == kHeapCount - 1u);

    /* Verify OOB gpuResourceID clamping maps to heap_count - 1 and holds the valid zero-page sentinel. */
    CHECK(desc_heap.clamp_resource_id(0u) == 0u);
    CHECK(desc_heap.clamp_resource_id(kHeapCount - 1u) == kHeapCount - 1u);
    CHECK(desc_heap.clamp_resource_id(999999u) == kHeapCount - 1u);

    uint32_t readback[8] = {};
    CHECK(desc_heap.read_descriptor(desc_heap.sentinel_index(), readback));
    CHECK(std::memcmp(readback, sentinel, sizeof(sentinel)) == 0);

    /* Allocate all usable slots (0..heap_count-2); sentinel slot MUST NEVER be allocated. */
    std::vector<uint32_t> ids;
    for (uint32_t i = 0u; i < kHeapCount - 1u; ++i) {
        uint32_t id = 0u;
        CHECK(desc_heap.alloc_slot(id));
        CHECK(id < desc_heap.sentinel_index());
        ids.push_back(id);
    }
    uint32_t overflow_id = 0u;
    CHECK(!desc_heap.alloc_slot(overflow_id));
    CHECK(overflow_id == desc_heap.sentinel_index());

    /* Writing directly to sentinel slot MUST fail closed. */
    uint32_t custom_desc[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    CHECK(!desc_heap.write_descriptor(desc_heap.sentinel_index(), custom_desc));
    CHECK(!desc_heap.free_slot(desc_heap.sentinel_index()));

    /* Write a real slot, verify readback, free it, and verify it reverts to the valid sentinel. */
    CHECK(desc_heap.write_descriptor(ids[0], custom_desc));
    CHECK(desc_heap.read_descriptor(ids[0], readback));
    CHECK(std::memcmp(readback, custom_desc, sizeof(custom_desc)) == 0);

    CHECK(desc_heap.free_slot(ids[0]));
    CHECK(desc_heap.read_descriptor(ids[0], readback));
    CHECK(std::memcmp(readback, sentinel, sizeof(sentinel)) == 0);

    /* Growing keeps live descriptors and turns the old sentinel slot into an ordinary one. */
    CHECK(desc_heap.write_descriptor(ids[1], custom_desc));
    std::vector<uint32_t> grown_mem(2u * kHeapCount * NativeDescriptorHeap::kImageDescDwords, 0xDEADBEEFu);
    CHECK(!desc_heap.grow(grown_mem.data(), aligned_va, kHeapCount));
    CHECK(desc_heap.grow(grown_mem.data(), aligned_va, 2u * kHeapCount));
    CHECK(desc_heap.sentinel_index() == 2u * kHeapCount - 1u);
    CHECK(desc_heap.read_descriptor(ids[1], readback));
    CHECK(std::memcmp(readback, custom_desc, sizeof(custom_desc)) == 0);
    std::vector<uint8_t> seen(2u * kHeapCount, 0u);
    for (uint32_t i = 0u; i < kHeapCount + 1u; ++i) {
        uint32_t id = 0u;
        CHECK(desc_heap.alloc_slot(id));
        CHECK(id < desc_heap.sentinel_index() && !seen[id] && id != ids[1]);
        seen[id] = 1u;
        CHECK(desc_heap.read_descriptor(id, readback));
        CHECK(std::memcmp(readback, sentinel, sizeof(sentinel)) == 0);
    }
    CHECK(!desc_heap.alloc_slot(overflow_id));

    /* Ranges are consecutive, skip occupied slots and leave the sentinel alone. */
    uint32_t first = 0u;
    CHECK(!desc_heap.alloc_range(1u, first));
    for (uint32_t i = 3u; i < 9u; ++i)
        CHECK(desc_heap.free_slot(i));
    CHECK(desc_heap.free_slot(11u));
    CHECK(!desc_heap.alloc_range(0u, first));
    CHECK(!desc_heap.alloc_range(7u, first));
    CHECK(desc_heap.alloc_range(4u, first) && first == 3u);
    CHECK(desc_heap.alloc_slot(overflow_id) && (overflow_id == 11u || overflow_id == 7u || overflow_id == 8u));
    CHECK(desc_heap.allocated_count() == 2u * kHeapCount - 1u - 2u);
    for (uint32_t i = 3u; i < 7u; ++i)
        CHECK(desc_heap.write_descriptor(i, custom_desc) && desc_heap.free_slot(i));

    ++g_suites_passed;
    return 0;
}

/* ---- Suite 3: 64-bit Timeline Sync & Monotonic Satisfied-Value Fast-Path ---- */

struct MockTimelineState {
    uint64_t value = 0;
    uint64_t flags = 0;
    bool shared = false;
    uint64_t export_token = 0;
    uint32_t refcount = 1;
};

struct MockTimelineBackend {
    std::mutex mu;
    uint32_t next_handle = 1u;
    uint64_t next_token = 0x544C000000000001ull;
    uint64_t next_seqno = 100ull;
    uint64_t total_query_calls = 0;
    uint64_t total_wait_calls = 0;
    uint64_t total_submit_calls = 0;
    uint32_t last_submit_wait_count = 0;
    uint32_t last_submit_signal_count = 0;
    bool force_device_lost = false;
    bool simulate_regressive_query = false;
    std::unordered_map<uint32_t, MockTimelineState *> handles;
    std::unordered_map<uint64_t, MockTimelineState *> tokens;

    ~MockTimelineBackend() {
        for (auto &kv : handles) {
            if (--kv.second->refcount == 0u)
                delete kv.second;
        }
    }

    static int create(void *ctx, uint64_t initial_value, uint32_t flags, uint32_t *out_handle) {
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        auto *st = new MockTimelineState();
        st->value = initial_value;
        st->shared = (flags & kTimelineCreateSharedFlag) != 0u;
        st->flags = st->shared ? kTimelineStateShared : 0u;
        const uint32_t h = self->next_handle++;
        self->handles[h] = st;
        *out_handle = h;
        return 0;
    }

    static int destroy(void *ctx, uint32_t handle) {
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        auto it = self->handles.find(handle);
        if (it == self->handles.end())
            return -ENOENT;
        MockTimelineState *st = it->second;
        self->handles.erase(it);
        if (--st->refcount == 0u) {
            if (st->export_token != 0ull)
                self->tokens.erase(st->export_token);
            delete st;
        }
        return 0;
    }

    static int query(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) {
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        self->total_query_calls++;
        if (self->force_device_lost)
            return -ECANCELED;
        auto it = self->handles.find(handle);
        if (it == self->handles.end())
            return -ENOENT;
        *out_value = self->simulate_regressive_query ? 0ull : it->second->value;
        if (out_flags)
            *out_flags = it->second->flags;
        return 0;
    }

    static int signal(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new_value) {
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        if (self->force_device_lost)
            return -ECANCELED;
        auto it = self->handles.find(handle);
        if (it == self->handles.end())
            return -ENOENT;
        if (value > it->second->value)
            it->second->value = value;
        if (out_new_value)
            *out_new_value = it->second->value;
        return 0;
    }

    static int wait(void *ctx,
                    uint32_t handle,
                    uint64_t target_value,
                    uint64_t rel_timeout_ns,
                    bool *out_satisfied,
                    uint64_t *out_current_value) {
        (void)rel_timeout_ns;
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        self->total_wait_calls++;
        if (self->force_device_lost)
            return -ETIME;
        auto it = self->handles.find(handle);
        if (it == self->handles.end())
            return -ENOENT;
        *out_current_value = it->second->value;
        *out_satisfied = (it->second->value >= target_value);
        return 0;
    }

    static int export_token(void *ctx, uint32_t handle, uint64_t *out_token) {
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        auto it = self->handles.find(handle);
        if (it == self->handles.end() || !it->second->shared)
            return -EINVAL;
        if (it->second->export_token == 0ull) {
            it->second->export_token = self->next_token++;
            self->tokens[it->second->export_token] = it->second;
        }
        *out_token = it->second->export_token;
        return 0;
    }

    static int import_token(void *ctx, uint64_t token, uint32_t *out_handle, uint64_t *out_value) {
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        auto it = self->tokens.find(token);
        if (it == self->tokens.end())
            return -ENOENT;
        MockTimelineState *st = it->second;
        st->refcount++;
        const uint32_t h = self->next_handle++;
        self->handles[h] = st;
        *out_handle = h;
        *out_value = st->value;
        return 0;
    }

    static int submit_timeline(void *ctx,
                               uint32_t ctx_id,
                               const NativeSubmitIb *ibs,
                               uint32_t num_ibs,
                               const NativeTimelineDep *waits,
                               uint32_t num_waits,
                               const NativeTimelineDep *signals,
                               uint32_t num_signals,
                               uint64_t timeout_ns,
                               NativeTimelineSubmitOut *out) {
        (void)ctx_id; (void)ibs; (void)num_ibs; (void)waits; (void)timeout_ns;
        auto *self = static_cast<MockTimelineBackend *>(ctx);
        std::lock_guard<std::mutex> lock(self->mu);
        if (self->force_device_lost)
            return -ECANCELED;
        self->total_submit_calls++;
        self->last_submit_wait_count = num_waits;
        self->last_submit_signal_count = num_signals;
        /* Simulate GPU retiring signal deps on completion. */
        for (uint32_t i = 0u; i < num_signals; ++i) {
            auto it = self->handles.find(signals[i].handle);
            if (it != self->handles.end() && signals[i].value > it->second->value)
                it->second->value = signals[i].value;
        }
        out->seqno = self->next_seqno++;
        out->flags = (num_waits ? 2u : 0u) | (num_signals ? 4u : 0u);
        return 0;
    }

    NativeTimelineBackendOps ops() {
        NativeTimelineBackendOps o;
        o.create = create;
        o.destroy = destroy;
        o.query = query;
        o.signal = signal;
        o.wait = wait;
        o.export_token = export_token;
        o.import_token = import_token;
        o.submit_timeline = submit_timeline;
        o.ctx = this;
        return o;
    }
};

static int test_hazards_and_staging_retirement() {
    for (bool tracked : {true, false}) {
        gm_native_hazard_tracker_t tracker{};
        gm_native_hazard_init(&tracker, tracked);
        auto access = [&](uint64_t offset, uint32_t flags) {
            const gm_native_bo_access_t range{42, offset, 256, flags};
            const gm_native_hazard_op_t op{&range, 1, false, false, false, false};
            return gm_native_hazard_evaluate_and_record(&tracker, &op);
        };
        CHECK(access(0, GM_NATIVE_HAZARD_ACCESS_WRITE) == GM_NATIVE_HAZARD_NONE);
        CHECK(access(256, GM_NATIVE_HAZARD_ACCESS_WRITE) ==
              (tracked ? GM_NATIVE_HAZARD_NONE : GM_NATIVE_HAZARD_L0_COHERENT));
        CHECK(access(384, GM_NATIVE_HAZARD_ACCESS_WRITE) == GM_NATIVE_HAZARD_L0_COHERENT);
        CHECK(access(512, GM_NATIVE_HAZARD_ACCESS_READ) == GM_NATIVE_HAZARD_L0_COHERENT);
        const gm_native_hazard_op_t handoff{nullptr, 0, false, false, false, true};
        CHECK(gm_native_hazard_evaluate_and_record(&tracker, &handoff) == GM_NATIVE_HAZARD_DEVICE);
    }

    MockTimelineBackend mock;
    NativeTimelineEvent event;
    std::string err;
    CHECK(event.create(mock.ops(), 0, false, err));
    NativeStagingRing ring(512, 256);
    NativeStagingRing::Slice first, second, next;
    CHECK(ring.try_alloc(128, 0, first));
    CHECK(ring.try_alloc(128, 0, second));
    ring.mark_submitted(first.ticket_id, 2);
    ring.mark_submitted(second.ticket_id, 1);
    ring.cancel_uncommitted(first.ticket_id);
    CHECK(event.signal_cpu(1, err));
    uint64_t observed = 0;
    CHECK(event.wait(2, 0, &observed) == TimelineWaitStatus::Timeout);
    CHECK(observed == 1 && !ring.try_alloc(128, observed, next));
    CHECK(ring.live_slices() == 2 && ring.used_bytes() == ring.capacity());
    /* A deferred submit has only its signals to tell that its IB slot is free again. */
    CHECK(!timeline_signals_reached({}, 0) && !timeline_signals_reached({{nullptr, 1, 0}}, 0));
    CHECK(timeline_signals_reached({{&event, 1, 0}}, 0) &&
          !timeline_signals_reached({{&event, 1, 0}, {&event, 2, 0}}, 0));
    CHECK(event.signal_cpu(2, err));
    CHECK(event.wait(2, 0, &observed) == TimelineWaitStatus::Satisfied);
    CHECK(ring.try_alloc(128, observed, next));
    CHECK(next.offset == first.offset && next.ticket_id != first.ticket_id);
    ring.cancel_uncommitted(first.ticket_id);
    CHECK(ring.reclaim(observed) == 0);
    ring.cancel_uncommitted(next.ticket_id);
    CHECK(ring.reclaim(observed) == 1 && ring.used_bytes() == 0);
    ++g_suites_passed;
    return 0;
}

static int test_timeline_sync_monotonic_fastpath() {
    MockTimelineBackend mock;
    std::string err;

    /* 3a. Local MTLEvent (non-shared) + monotonic cached fast-path. */
    NativeTimelineEvent ev;
    CHECK(ev.create(mock.ops(), 10ull, false, err));
    CHECK(ev.is_valid() && !ev.is_shared());
    CHECK(ev.cached_value() == 10ull);

    /* Non-shared event cannot be exported. */
    uint64_t bad_tok = 0;
    CHECK(!ev.export_shared_token(bad_tok, err));

    /* Satisfied queries & waits <= 10 MUST invoke ZERO userclient traps! */
    CHECK(ev.is_satisfied(0ull));
    CHECK(ev.is_satisfied(5ull));
    CHECK(ev.is_satisfied(10ull));
    uint64_t obs = 0ull;
    CHECK(ev.wait(10ull, 0ull, &obs) == TimelineWaitStatus::Satisfied);
    CHECK(obs == 10ull);
    CHECK(mock.total_query_calls == 0u);
    CHECK(mock.total_wait_calls == 0u);
    CHECK(ev.stats().fast_path_hits == 4u);

    /* Querying target 15 (unsatisfied) traps once, returns false. */
    CHECK(!ev.is_satisfied(15ull));
    CHECK(mock.total_query_calls == 1u);

    /* Simulate GPU advancing timeline to 20 behind the scenes. */
    mock.handles[ev.kernel_handle()]->value = 20ull;
    CHECK(ev.is_satisfied(15ull));
    CHECK(mock.total_query_calls == 2u);
    CHECK(ev.cached_value() == 20ull);

    /* Now queries and waits for 15..20 hit monotonic fast-path with ZERO traps! */
    CHECK(ev.is_satisfied(15ull));
    CHECK(ev.is_satisfied(20ull));
    CHECK(ev.wait(18ull, 1000ull, &obs) == TimelineWaitStatus::Satisfied);
    CHECK(obs == 20ull);
    CHECK(mock.total_query_calls == 2u);
    CHECK(mock.total_wait_calls == 0u);

    /* Regressive backend value must NEVER move cached_value() backwards. */
    mock.simulate_regressive_query = true;
    uint64_t live = 0ull;
    CHECK(ev.query_live(live));
    CHECK(live == 20ull);
    CHECK(ev.cached_value() == 20ull);
    mock.simulate_regressive_query = false;

    /* Non-monotonic CPU signal (< observed) must fail closed. */
    CHECK(!ev.signal_cpu(19ull, err));
    CHECK(ev.signal_cpu(25ull, err));
    CHECK(ev.cached_value() == 25ull);

    /* 3b. Cross-process MTLSharedEvent export/import + SUBMIT_TIMELINE wait elision. */
    NativeTimelineEvent shared_a, shared_b;
    CHECK(shared_a.create(mock.ops(), 1ull, true, err));
    uint64_t token = 0ull;
    CHECK(shared_a.export_shared_token(token, err));
    CHECK(token != 0ull);

    CHECK(shared_b.import_shared(mock.ops(), token, err));
    CHECK(shared_b.is_shared());
    CHECK(shared_b.cached_value() == 1ull);

    NativeSubmitIb ib = {0x0000000100100000ull, 256u, 1u, 0u};
    NativeTimelineSubmitOut sub_out = {};
    uint32_t elided = 0u;
    /* Wait on ev<=25 (already satisfied -> elided) + shared_a<=5 (unsatisfied -> forwarded), signal shared_a=5. */
    CHECK(submit_with_timelines(mock.ops(), 1u, &ib, 1u,
                                {{&ev, 25ull, 0u}, {&shared_a, 5ull, 0u}},
                                {{&shared_a, 5ull, 0u}},
                                kTimelineTimeoutInfinite, sub_out, &elided, err));
    CHECK(elided == 1u);
    CHECK(mock.last_submit_wait_count == 1u);
    CHECK(mock.last_submit_signal_count == 1u);
    CHECK(sub_out.seqno >= 100ull);

    /* Imported handle shared_b observes GPU-signaled value 5 via wait() once, then caches 5. */
    CHECK(shared_b.wait(5ull, 1000000ull, &obs) == TimelineWaitStatus::Satisfied);
    CHECK(obs == 5ull);
    CHECK(shared_b.cached_value() == 5ull);
    const uint64_t wt_before = mock.total_wait_calls;
    CHECK(shared_b.wait(5ull, 1000000ull, &obs) == TimelineWaitStatus::Satisfied);
    CHECK(mock.total_wait_calls == wt_before);

    /* Exceeding kTimelineMaxDeps must fail closed. */
    std::vector<NativeTimelineSubmitSignal> too_many(kTimelineMaxDeps + 1u, {&shared_a, 6ull, 0u});
    CHECK(!submit_with_timelines(mock.ops(), 1u, &ib, 1u, {}, too_many,
                                 kTimelineTimeoutInfinite, sub_out, &elided, err));

    /* Device-lost poisoning. */
    mock.force_device_lost = true;
    CHECK(ev.wait(99ull, 1000ull, &obs) == TimelineWaitStatus::DeviceLost);
    CHECK(ev.is_poisoned());
    CHECK(!ev.signal_cpu(100ull, err));

    shared_b.destroy();
    shared_a.destroy();
    ev.destroy();
    CHECK(mock.handles.empty());
    ++g_suites_passed;
    return 0;
}

/* ---- Suite 4: "GRBA" v3 Atomic Disk ISA Cache & gm_pretranslate Preemption ---- */

static int fake_seatbelt_fsync_eperm(int fd) {
    (void)fd;
    errno = EPERM;
    return -1;
}

static std::vector<uint8_t> make_fake_gfx12_elf(uint32_t mach) {
    std::vector<uint8_t> elf(128u, 0u);
    elf[0] = 0x7Fu; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
    elf[4] = 2u; /* ELFCLASS64 */
    elf[5] = 1u; /* ELFDATA2LSB */
    elf[6] = 1u;
    /* e_flags at offset 48 (little-endian) */
    elf[48] = static_cast<uint8_t>(mach & 0xFFu);
    elf[49] = static_cast<uint8_t>((mach >> 8u) & 0xFFu);
    /* Put deterministic shader body bytes after header */
    for (size_t i = 64u; i < elf.size(); ++i)
        elf[i] = static_cast<uint8_t>(i ^ 0x5Au);
    return elf;
}

static void remove_tree_best_effort(const std::string &path) {
    struct stat st = {};
    if (::lstat(path.c_str(), &st) != 0)
        return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = ::opendir(path.c_str());
        if (d) {
            while (struct dirent *de = ::readdir(d)) {
                if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
                    continue;
                remove_tree_best_effort(path + "/" + de->d_name);
            }
            ::closedir(d);
        }
        ::rmdir(path.c_str());
    } else {
        ::unlink(path.c_str());
    }
}

static int test_grba_v3_cache_and_pretranslate() {
    /* 4a. Key sensitivity across EVERY input dimension. */
    struct ac_compiler_info ci = {};
    ci.gfx_level = GFX12;
    ci.max_waves_per_simd = 16u;
    ci.num_physical_sgprs_per_simd = 128u;
    ci.num_physical_wave64_vgprs_per_simd = 1536u;
    ci.local_invocation_ids_packed = 1u;

    const std::vector<uint8_t> air_bc = {'B', 'C', 0xC0u, 0xDEu, 1u, 2u, 3u, 4u};
    IsaCacheKeyInput base;
    base.air_bitcode = air_bc.data();
    base.air_bitcode_size = air_bc.size();
    base.function_name = "vec_add_kernel";
    base.function_constants = {
        {2u, 1u, {0x01u, 0x00u, 0x00u, 0x00u}},
        {0u, 1u, {0x40u, 0x00u, 0x00u, 0x00u}},
    };
    base.gfx_level = static_cast<uint32_t>(GFX12);
    base.compiler_info_digest = compute_compiler_info_digest(&ci);
    base.mesa_commit = "6f710eefeb64";
    base.garnet_abi_version = 3u;

    const Sha256Digest k_base = compute_isa_cache_key(base);

    /* Reordering function constants MUST produce the exact same key. */
    IsaCacheKeyInput reordered = base;
    std::swap(reordered.function_constants[0], reordered.function_constants[1]);
    CHECK(compute_isa_cache_key(reordered) == k_base);

    /* Mutating any single key input MUST produce a distinct SHA-256 key. */
    {
        auto air2 = air_bc; air2.back() ^= 1u;
        IsaCacheKeyInput m = base; m.air_bitcode = air2.data();
        CHECK(compute_isa_cache_key(m) != k_base);
    }
    {
        IsaCacheKeyInput m = base; m.function_name = "other_kernel";
        CHECK(compute_isa_cache_key(m) != k_base);
    }
    {
        IsaCacheKeyInput m = base; m.function_constants[0].data[0] ^= 1u;
        CHECK(compute_isa_cache_key(m) != k_base);
    }
    {
        IsaCacheKeyInput m = base; m.gfx_level = static_cast<uint32_t>(GFX11);
        CHECK(compute_isa_cache_key(m) != k_base);
    }
    {
        struct ac_compiler_info ci2 = ci;
        ci2.has_sram_ecc_enabled = 1u;
        IsaCacheKeyInput m = base;
        m.compiler_info_digest = compute_compiler_info_digest(&ci2);
        CHECK(compute_isa_cache_key(m) != k_base);
    }
    {
        /* Multi-SKU cache isolation: family and chip_rev must differentiate digests. */
        const auto d_n44 = compute_compiler_info_digest(&ci, 1u, 1u);
        const auto d_n48 = compute_compiler_info_digest(&ci, 2u, 1u);
        const auto d_rev = compute_compiler_info_digest(&ci, 2u, 2u);
        CHECK(d_n44 != d_n48 && d_n48 != d_rev);
    }
    {
        IsaCacheKeyInput m = base; m.mesa_commit = "deadbeef0000";
        CHECK(compute_isa_cache_key(m) != k_base);
    }
    {
        IsaCacheKeyInput m = base; m.garnet_abi_version = 4u;
        CHECK(compute_isa_cache_key(m) != k_base);
    }

    /* 4b. Atomic disk write/read, non-fatal Seatbelt fsync, corruption, legacy v2 miss, O_NOFOLLOW. */
    const char *tmp_env = std::getenv("TMPDIR");
    std::string tmp_root = (tmp_env && tmp_env[0] != '\0') ? std::string(tmp_env) : std::string("/tmp");
    char dir_tmpl[512];
    std::snprintf(dir_tmpl, sizeof(dir_tmpl), "%s/garnet-grba-v3-test-XXXXXX", tmp_root.c_str());
    char *created = ::mkdtemp(dir_tmpl);
    CHECK(created != nullptr);
    const std::string root_dir(created);

    NativeIsaDiskCache cache_a, cache_b;
    std::string err;
    /* Even adversarial bundle_id containing ".." is safely isolated via SHA-256 partition subdir. */
    CHECK(cache_a.init(root_dir, "../com.example.app", "TEAMID1234", err));
    CHECK(cache_b.init(root_dir, "com.example.other", "TEAMID1234", err));
    CHECK(cache_a.partition_dir() != cache_b.partition_dir());
    CHECK(cache_a.partition_dir().find("..") == std::string::npos);

    /* Non-fatal fsync(EPERM) under macOS Seatbelt must still commit atomically! */
    cache_a.set_fsync_hook(fake_seatbelt_fsync_eperm);

    struct ac_shader_config ac_cfg = {};
    ac_cfg.num_sgprs = 32u;
    ac_cfg.num_vgprs = 24u;
    ac_cfg.lds_size = 4096u;
    ac_cfg.float_mode = 0xC0u;
    ac_cfg.scratch_bytes_per_wave = 1280u;
    ac_cfg.wgp_mode = true;
    ac_cfg.mem_ordered = true;
    ac_cfg.rsrc1 = 0x200C0005u;
    ac_cfg.rsrc2 = 0x00001B89u;
    ac_cfg.rsrc3 = 0x00000050u;

    IsaCacheEntry put_entry;
    put_entry.key = k_base;
    put_entry.gfx_level = static_cast<uint32_t>(GFX12);
    put_entry.garnet_abi_version = 3u;
    put_entry.shader_config = NativeShaderConfig::from_ac_shader_config(&ac_cfg, 64u, 256u);
    put_entry.elf_bytes = make_fake_gfx12_elf(0x4Eu); /* GFX1201 */
    put_entry.reflection_bytes = {'R', 'E', 'F', 'L', 0x01u, 0x02u, 0x03u, 0x04u};

    CHECK(cache_a.put(put_entry, &err) == CacheStatus::Ok);

    /* Cache B (different bundle partition) must miss cleanly. */
    IsaCacheEntry got_b;
    CHECK(cache_b.get(k_base, got_b) == CacheStatus::Miss);

    /* Cache A round-trips ELF + ac_shader_config + reflection bit-for-bit. */
    IsaCacheEntry got_a;
    CHECK(cache_a.get(k_base, got_a) == CacheStatus::Ok);
    CHECK(got_a.key == k_base);
    CHECK(got_a.elf_bytes == put_entry.elf_bytes);
    CHECK(got_a.reflection_bytes == put_entry.reflection_bytes);
    struct ac_shader_config roundtrip_ac = {};
    got_a.shader_config.to_ac_shader_config(&roundtrip_ac);
    CHECK(roundtrip_ac.num_vgprs == 24u);
    CHECK(roundtrip_ac.lds_size == 4096u);
    CHECK(roundtrip_ac.scratch_bytes_per_wave == 1280u);
    CHECK(roundtrip_ac.wgp_mode && roundtrip_ac.mem_ordered);
    CHECK(roundtrip_ac.rsrc1 == 0x200C0005u && roundtrip_ac.rsrc2 == 0x00001B89u);

    /* Verify zero leftover .tmp files in partition directory. */
    {
        DIR *d = ::opendir(cache_a.partition_dir().c_str());
        CHECK(d != nullptr);
        while (struct dirent *de = ::readdir(d)) {
            CHECK(std::strstr(de->d_name, ".tmp.") == nullptr);
        }
        ::closedir(d);
    }

    /* Single-bit corruption in header, shader_config, ELF, or reflection MUST fail with CorruptDigest. */
    {
        std::vector<uint8_t> raw;
        CHECK(serialize_grba_v3(put_entry, raw) == CacheStatus::Ok);
        const size_t offsets[4] = {
            16u,                                                    /* header gfx_level */
            kGrbaV3HeaderBytes + 4u,                                /* shader_config num_vgprs */
            kGrbaV3HeaderBytes + kGrbaV3ShaderCfgBytes + 70u,       /* ELF payload */
            raw.size() - 1u,                                        /* reflection payload */
        };
        for (size_t off : offsets) {
            auto bad = raw;
            bad[off] ^= 0x01u;
            IsaCacheEntry bad_out;
            CHECK(deserialize_grba_v3(bad.data(), bad.size(), &k_base, bad_out) ==
                  CacheStatus::CorruptDigest);
        }
    }

    /* Legacy "GRBA" v2 archive MUST gracefully miss and invalidate without error/crash. */
    {
        const Sha256Digest k_v2 = Sha256::hash_bytes("legacy-v2-key", 13u);
        const std::string v2_path = cache_a.entry_path(k_v2);
        std::vector<uint8_t> v2_blob(128u, 0u);
        v2_blob[0] = 'G'; v2_blob[1] = 'R'; v2_blob[2] = 'B'; v2_blob[3] = 'A';
        v2_blob[4] = 2u; /* GRBA format_version = 2 */
        v2_blob[8] = 128u;
        const int fd = ::open(v2_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        CHECK(fd >= 0);
        CHECK(::write(fd, v2_blob.data(), v2_blob.size()) == static_cast<ssize_t>(v2_blob.size()));
        ::close(fd);

        IsaCacheEntry v2_out;
        CHECK(cache_a.get(k_v2, v2_out, true) == CacheStatus::LegacyVersionMiss);
        /* Legacy v2 file was cleanly unlinked on invalidation -> subsequent get returns Miss. */
        CHECK(cache_a.get(k_v2, v2_out, true) == CacheStatus::Miss);
    }

    /* O_NOFOLLOW symlink refusal test: symlink placed at cache path MUST be refused! */
    {
        const Sha256Digest k_sym = Sha256::hash_bytes("symlink-attack-key", 18u);
        const std::string sym_path = cache_a.entry_path(k_sym);
        const std::string valid_path = cache_a.entry_path(k_base);
        CHECK(::symlink(valid_path.c_str(), sym_path.c_str()) == 0);
        IsaCacheEntry sym_out;
        CHECK(cache_a.get(k_sym, sym_out) == CacheStatus::SymlinkRefused);
        ::unlink(sym_path.c_str());
    }

    remove_tree_best_effort(root_dir);

    /* 4c. Background gm_pretranslate worker pool: GARNET_PRETRANSLATE=0, single-flight & atomic fg preemption. */
    CHECK(pretranslate_should_enable(false, false, "") == true);
    CHECK(pretranslate_should_enable(false, false, "1") == true);
    CHECK(pretranslate_should_enable(false, false, "0") == false);
    CHECK(pretranslate_should_enable(true, false, "1") == false);  /* WindowServer auto-OFF */
    CHECK(pretranslate_should_enable(false, true, "1") == false);  /* Sandboxed daemon auto-OFF */

    /* Disabled pool spawns 0 workers and returns Disabled on enqueue. */
    {
        NativePretranslatePool disabled_pool;
        CHECK(disabled_pool.init(false, 2u, 16u,
                                 [](const std::string &, const std::vector<uint8_t> &, std::string &) {
                                     return 0;
                                 }));
        CHECK(disabled_pool.worker_count() == 0u);
        CHECK(disabled_pool.enqueue(k_base, {1u}) == PretranslateEnqueueRc::Disabled);
        disabled_pool.shutdown();
    }

    /* Atomic foreground preemption + single-flight dedup (QUEUED steal + DONE hit). */
    {
        std::atomic<uint32_t> executed{0};
        NativePretranslatePool pool;
        CHECK(pool.init(true, 1u, 16u,
                        [&](const std::string &, const std::vector<uint8_t> &, std::string &) {
                            executed.fetch_add(1u, std::memory_order_relaxed);
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            return 0;
                        }));
        CHECK(pool.worker_count() == 1u);

        const Sha256Digest k1 = Sha256::hash_bytes("job1", 4u);
        const Sha256Digest k2 = Sha256::hash_bytes("job2", 4u);
        const Sha256Digest k3 = Sha256::hash_bytes("job3", 4u);

        /* Hold foreground preemption guard: background worker MUST NOT start queued jobs! */
        {
            NativePretranslatePool::ScopedForegroundPreempt fg(&pool);
            CHECK(pool.foreground_active_count() == 1u);
            CHECK(pool.enqueue(k1, {1u, 2u}) == PretranslateEnqueueRc::Ok);
            CHECK(pool.enqueue(k1, {1u, 2u}) == PretranslateEnqueueRc::Duplicate);
            CHECK(pool.enqueue(k2, {3u, 4u}) == PretranslateEnqueueRc::Ok);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            /* Worker paused while fg_active_ > 0: 0 background jobs started. */
            CHECK(executed.load(std::memory_order_acquire) == 0u);

            /* Foreground steals k1 directly with zero wait. */
            int rc = -1;
            std::string fg_err;
            CHECK(pool.acquire_foreground(k1, {}, rc, fg_err) == PretranslateFgRc::Stolen);
            CHECK(rc == 0);
            /* Repeated foreground acquire on k1 is instant DONE Hit (no recompile). */
            CHECK(pool.acquire_foreground(k1, {}, rc, fg_err) == PretranslateFgRc::Hit);
            CHECK(executed.load(std::memory_order_acquire) == 1u);
        }

        /* Foreground ended: background worker wakes up and completes k2! */
        CHECK(pool.foreground_active_count() == 0u);
        pool.wait_idle();
        CHECK(executed.load(std::memory_order_acquire) == 2u);

        /* Foreground compile of unqueued k3 runs directly via Translated path. */
        int rc = -1;
        std::string fg_err;
        CHECK(pool.acquire_foreground(k3, {5u}, rc, fg_err) == PretranslateFgRc::Translated);
        CHECK(rc == 0);
        CHECK(executed.load(std::memory_order_acquire) == 3u);

        const PretranslateStats pst = pool.stats();
        CHECK(pst.dedup_hits == 1u);
        CHECK(pst.fg_steals == 1u);
        CHECK(pst.fg_hits == 1u);
        CHECK(pst.fg_translated == 1u);
        CHECK(pst.bg_completed == 1u);
        CHECK(pst.fg_preempt_pauses >= 1u);
        pool.shutdown();
    }

    /* Foreground steals must reclaim FIFO capacity so later enqueues are not rejected as Full. */
    {
        std::atomic<uint32_t> executed{0};
        NativePretranslatePool cap_pool;
        CHECK(cap_pool.init(true, 1u, 2u,
                            [&](const std::string &, const std::vector<uint8_t> &, std::string &) {
                                executed.fetch_add(1u, std::memory_order_relaxed);
                                return 0;
                            }));
        const Sha256Digest k1 = Sha256::hash_bytes("cap-job1", 8u);
        const Sha256Digest k2 = Sha256::hash_bytes("cap-job2", 8u);
        const Sha256Digest k3 = Sha256::hash_bytes("cap-job3", 8u);
        const Sha256Digest k4 = Sha256::hash_bytes("cap-job4", 8u);
        const Sha256Digest k5 = Sha256::hash_bytes("cap-job5", 8u);

        {
            NativePretranslatePool::ScopedForegroundPreempt fg(&cap_pool);
            CHECK(cap_pool.enqueue(k1, {1u}) == PretranslateEnqueueRc::Ok);
            CHECK(cap_pool.enqueue(k2, {2u}) == PretranslateEnqueueRc::Ok);
            CHECK(cap_pool.enqueue(k3, {3u}) == PretranslateEnqueueRc::Full);

            int rc = -1;
            std::string fg_err;
            CHECK(cap_pool.acquire_foreground(k1, {}, rc, fg_err) == PretranslateFgRc::Stolen);
            CHECK(cap_pool.acquire_foreground(k2, {}, rc, fg_err) == PretranslateFgRc::Stolen);

            /* Both stolen FIFO slots must be reclaimed while the worker remains paused. */
            CHECK(cap_pool.enqueue(k3, {3u}) == PretranslateEnqueueRc::Ok);
            CHECK(cap_pool.enqueue(k4, {4u}) == PretranslateEnqueueRc::Ok);
            CHECK(cap_pool.enqueue(k5, {5u}) == PretranslateEnqueueRc::Full);
        }

        cap_pool.wait_idle();
        const PretranslateStats cap_stats = cap_pool.stats();
        CHECK(executed.load(std::memory_order_acquire) == 4u);
        CHECK(cap_stats.fg_steals == 2u);
        CHECK(cap_stats.bg_completed == 2u);
        CHECK(cap_stats.backpressure_drops == 2u);
        cap_pool.shutdown();
    }

    /* Single-flight RUNNING condvar join: foreground joins active background job with 0 duplicate compile. */
    {
        std::atomic<bool> started{false};
        std::atomic<bool> release{false};
        std::atomic<uint32_t> runs{0};
        NativePretranslatePool join_pool;
        CHECK(join_pool.init(true, 1u, 8u,
                             [&](const std::string &, const std::vector<uint8_t> &, std::string &) {
                                 runs.fetch_add(1u, std::memory_order_relaxed);
                                 started.store(true, std::memory_order_release);
                                 while (!release.load(std::memory_order_acquire))
                                     std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                 return 0;
                             }));
        const Sha256Digest kj = Sha256::hash_bytes("join-job", 8u);
        CHECK(join_pool.enqueue(kj, {9u}) == PretranslateEnqueueRc::Ok);
        while (!started.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            release.store(true, std::memory_order_release);
        });
        int rc = -1;
        std::string jerr;
        CHECK(join_pool.acquire_foreground(kj, {9u}, rc, jerr) == PretranslateFgRc::Joined);
        releaser.join();
        CHECK(rc == 0);
        CHECK(runs.load(std::memory_order_acquire) == 1u);
        CHECK(join_pool.stats().fg_joins == 1u);
        join_pool.shutdown();
    }

    ++g_suites_passed;
    return 0;
}

static int test_ro_nocopy_vram_promotion_plan() {
    RoNoCopyVramPlanInput base{};
    base.is_window_server = false;
    base.is_read_only = true;
    base.external_pager = true;
    base.is_full_bar = true;
    base.length_bytes = 4ull << 20;          /* 4 MiB */
    base.free_vram_bytes = 8ull << 30;       /* 8 GiB */
    base.env_override = nullptr;

    /* Default-ON: large file-backed read-only mmap on Full-BAR with ample VRAM headroom promotes. */
    CHECK(plan_ro_nocopy_vram_promotion(base));
    {
        auto p = base;
        p.env_override = "1";
        CHECK(plan_ro_nocopy_vram_promotion(p));
    }
    /* Kill-switch GARNET_NATIVE_RO_MMAP_VRAM=0 disables promotion. */
    {
        auto p = base;
        p.env_override = "0";
        CHECK(!plan_ro_nocopy_vram_promotion(p));
    }
    /* WindowServer never promotes NoCopy buffers to VRAM. */
    {
        auto p = base;
        p.is_window_server = true;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
    }
    /* Writable NoCopy buffers stay zero-copy GTT (CPU writes must stay coherent). */
    {
        auto p = base;
        p.is_read_only = false;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
    }
    /* Cross-process shm / anonymous RO mappings (external_pager == false) must NOT promote. */
    {
        auto p = base;
        p.external_pager = false;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
    }
    /* Small-BAR stays zero-copy GTT. */
    {
        auto p = base;
        p.is_full_bar = false;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
    }
    /* Small (< 1 MiB) buffers stay zero-copy GTT. */
    {
        auto p = base;
        p.length_bytes = kRoNoCopyVramDefaultMinBytes - 1ull;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
        p.length_bytes = kRoNoCopyVramDefaultMinBytes;
        CHECK(plan_ro_nocopy_vram_promotion(p));
    }
    /* Safe VRAM headroom watermark (free_vram >= length + 512 MiB), including 4 GiB weights. */
    {
        auto p = base;
        p.length_bytes = 4ull << 30;
        p.free_vram_bytes = p.headroom_bytes + p.length_bytes - 1ull;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
        p.free_vram_bytes = p.headroom_bytes + p.length_bytes;
        CHECK(plan_ro_nocopy_vram_promotion(p));
        p.free_vram_bytes = p.headroom_bytes;
        CHECK(!plan_ro_nocopy_vram_promotion(p));
    }

    /* Kernel rdna4n_info.vram_free_bytes parsing at offset 200 (v2 224-byte layout). */
    {
        uint8_t info_buf[kRdna4nInfoV2Bytes]{};
        const uint64_t expected_free = 12ull << 30;
        std::memcpy(info_buf + kRdna4nInfoVramFreeOffset, &expected_free, sizeof(expected_free));
        uint64_t parsed = 0ull;
        CHECK(parse_rdna4n_info_vram_free_bytes(info_buf, sizeof(info_buf), parsed) &&
              parsed == expected_free);
        CHECK(!parse_rdna4n_info_vram_free_bytes(info_buf, kRdna4nInfoVramFreeOffset + 4u, parsed) &&
              parsed == 0ull);
        CHECK(!parse_rdna4n_info_vram_free_bytes(nullptr, sizeof(info_buf), parsed));
    }

    /* Buffer-backed 2D texture GFX12 256-byte GPU VA + offset & row alignment gate. */
    CHECK(!buffer_texture_needs_shadow_repitch(false, 0x100000ull, 0ull, 256ull));
    CHECK(!buffer_texture_needs_shadow_repitch(false, 0x100000ull, 512ull, 1024ull));
    CHECK(!buffer_texture_needs_shadow_repitch(false, 0x100040ull, 192ull, 256ull));
    CHECK(buffer_texture_needs_shadow_repitch(false, 0x100040ull, 0ull, 256ull));
    CHECK(buffer_texture_needs_shadow_repitch(false, 0x100000ull, 64ull, 256ull));
    CHECK(!buffer_texture_needs_shadow_repitch(false, 0x100000ull, 0ull, 128ull));
    CHECK(!buffer_texture_needs_shadow_repitch(false, 0x100000ull, 0ull, 640ull));
    CHECK(buffer_texture_needs_shadow_repitch(false, 0x100000ull, 0ull, 64ull));
    CHECK(buffer_texture_needs_shadow_repitch(false, 0x100000ull, 0ull, 320ull));
    CHECK(buffer_texture_needs_shadow_repitch(false, UINT64_MAX - 16ull, 32ull, 256ull));
    CHECK(!buffer_texture_needs_shadow_repitch(true, 0x100040ull, 4ull, 128ull));

    /* Keep WindowServer and app GTT recycle pool caps at 128 MiB so 5K frames do not thrash BO alloc/free. */
    CHECK(default_gtt_recycle_cap(true) == kDefaultGttRecycleCap);
    CHECK(default_gtt_recycle_cap(false) == kDefaultGttRecycleCap);

    ++g_suites_passed;
    return 0;
}

} // namespace

int main() {
    if (test_memory_bar_recycle_and_heap() != 0)
        return 1;
    if (test_surface_descriptors_and_tier2_heap() != 0)
        return 1;
    if (test_hazards_and_staging_retirement() != 0)
        return 1;
    if (test_timeline_sync_monotonic_fastpath() != 0)
        return 1;
    if (test_grba_v3_cache_and_pretranslate() != 0)
        return 1;
    if (test_ro_nocopy_vram_promotion_plan() != 0)
        return 1;
    std::printf("test_native_m1_memsync: %d/6 suites PASS (all 6 RDNA 4 SKUs, real Mesa ac_surface/ac_descriptors, hazards, staging retirement, timeline fast-path, GRBA v3 cache & pretranslate, RO NoCopy VRAM plan verified)\n",
                g_suites_passed);
    return 0;
}
