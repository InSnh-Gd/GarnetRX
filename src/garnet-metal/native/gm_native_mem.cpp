/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mem.cpp - Pure-native GFX12 memory manager, BAR classification,
 * PureVramRecyclePool, executable VRAM code heap, and MTLHeap sub-allocator.
 */
#include "gm_native_mem.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#include "amd/common/ac_gpu_info.h"
#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/ac_linux_drm.h"
#include "amd/common/darwin/ac_darwin_drm.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace gm::native {

namespace {

inline void cpu_store_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_sfence();
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

inline uint64_t monotonic_now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace

BarClassification classify_bar_from_kb(uint64_t vram_size_kb, uint64_t vram_vis_size_kb) {
    BarClassification out;
    out.vram_size_kb = vram_size_kb;
    out.vram_vis_size_kb = vram_vis_size_kb;
    if (vram_size_kb == 0ull) {
        out.bar_class = BarClass::Unknown;
        out.visible_pct = 0u;
        return out;
    }

    const uint64_t clamped_vis = std::min(vram_vis_size_kb, vram_size_kb);
    /* Use 128-bit multiply so large VRAM sizes never overflow * 100. */
    const unsigned __int128 vis100 = static_cast<unsigned __int128>(clamped_vis) * 100u;
    const unsigned __int128 thresh = static_cast<unsigned __int128>(vram_size_kb) * kFullBarThresholdPercent;
    out.visible_pct = static_cast<uint32_t>(vis100 / vram_size_kb);
    out.bar_class = (vis100 >= thresh) ? BarClass::FullBar : BarClass::SmallBar;
    return out;
}

BarClassification classify_bar_from_radeon_info(const struct radeon_info *info) {
    if (!info)
        return {};
    return classify_bar_from_kb(static_cast<uint64_t>(info->vram_size_kb), info->vram_vis_size_kb);
}

PlacementDecision choose_memory_placement(BarClass bar_class,
                                          StorageMode storage_mode,
                                          CpuCacheMode cpu_cache_mode,
                                          bool executable) {
    PlacementDecision d;
    if (storage_mode == StorageMode::Memoryless) {
        return d; /* Memoryless resources never allocate backing BOs. */
    }

    if (executable) {
        d.valid = true;
        d.domain = MemDomain::Vram;
        d.cpu_mapped = true;
        d.executable = true;
        d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagExecutable | kVmFlagMtypeUc;
        return d;
    }

    const uint64_t mtype = (cpu_cache_mode == CpuCacheMode::WriteCombined)
                               ? kVmFlagMtypeUc
                               : kVmFlagMtypeNc;

    switch (storage_mode) {
    case StorageMode::Private:
        d.valid = true;
        d.domain = MemDomain::Vram;
        d.cpu_mapped = false;
        d.executable = false;
        d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
        return d;

    case StorageMode::Shared:
        d.valid = true;
        /* Issue #21: Shared + DefaultCache always lands in HOST_CACHED GTT on both
         * Full-BAR and Small-BAR to eliminate WC BAR0 CPU readback cliffs; only
         * explicit Shared + WriteCombined uses Full-BAR WC VRAM. */
        d.domain = (cpu_cache_mode == CpuCacheMode::WriteCombined &&
                    bar_class == BarClass::FullBar)
                       ? MemDomain::Vram
                       : MemDomain::Gtt;
        d.cpu_mapped = true;
        d.executable = false;
        d.vm_flags = kVmFlagReadable | kVmFlagWriteable | mtype;
        return d;

    case StorageMode::Managed:
        d.valid = true;
        /* Full-BAR places Managed in WC BAR0 VRAM (paired with didModifyRange sfence);
         * Small-BAR routes Managed to GTT. */
        d.domain = (bar_class == BarClass::FullBar) ? MemDomain::Vram : MemDomain::Gtt;
        d.cpu_mapped = true;
        d.executable = false;
        d.vm_flags = kVmFlagReadable | kVmFlagWriteable | mtype;
        return d;

    case StorageMode::Memoryless:
        return d;
    }
    return d;
}

#ifdef HAVE_AMDGPU_DARWIN
uint64_t to_amdgpu_vm_flags(uint64_t vm_flags) {
    uint64_t out = 0ull;
    if (vm_flags & kVmFlagReadable)
        out |= AMDGPU_VM_PAGE_READABLE;
    if (vm_flags & kVmFlagWriteable)
        out |= AMDGPU_VM_PAGE_WRITEABLE;
    if (vm_flags & kVmFlagExecutable)
        out |= AMDGPU_VM_PAGE_EXECUTABLE;
    if (vm_flags & kVmFlagMtypeUc)
        out |= AMDGPU_VM_MTYPE_UC;
    else
        out |= AMDGPU_VM_MTYPE_NC;
    return out;
}

namespace {

bool darwin_alloc_bo(void *ctx,
                     uint64_t size_bytes,
                     uint64_t alignment,
                     MemDomain domain,
                     uint64_t vm_flags,
                     bool cpu_map,
                     NativeBo *out_bo,
                     std::string *out_error) {
    auto *dev = static_cast<ac_drm_device *>(ctx);
    if (!dev || !out_bo || size_bytes == 0ull) {
        if (out_error)
            *out_error = "invalid ac_darwin alloc_bo argument";
        return false;
    }
    *out_bo = {};

    const uint64_t align = std::max(alignment, kPageBytes);
    const uint64_t aligned_size = align_up_u64(std::max(size_bytes, kPageBytes), kPageBytes);
    if (aligned_size == 0ull || !is_power_of_two(align)) {
        if (out_error)
            *out_error = "invalid BO size or alignment";
        return false;
    }

    struct amdgpu_bo_alloc_request req = {};
    req.alloc_size = aligned_size;
    req.phys_alignment = align;
    req.preferred_heap = (domain == MemDomain::Vram) ? AMDGPU_GEM_DOMAIN_VRAM : AMDGPU_GEM_DOMAIN_GTT;
    const bool use_dcc = !cpu_map && domain == MemDomain::Vram && ((vm_flags & kVmFlagGfx12Dcc) != 0ull);
    if (cpu_map) {
        req.flags |= AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED;
    } else if (use_dcc) {
        req.flags |= AMDGPU_GEM_CREATE_NO_CPU_ACCESS | AMDGPU_GEM_CREATE_GFX12_DCC;
    }

    ac_drm_bo bo = {};
    int r = ac_drm_bo_alloc(dev, &req, &bo);
    if (r != 0) {
        if (out_error) {
            char msg[128];
            std::snprintf(msg, sizeof(msg), "ac_drm_bo_alloc(size=%llu, dom=%u) failed: %d",
                          static_cast<unsigned long long>(aligned_size),
                          static_cast<unsigned>(domain), r);
            *out_error = msg;
        }
        return false;
    }

    uint32_t kms_handle = 0;
    r = ac_drm_bo_export(dev, bo, amdgpu_bo_handle_type_kms, &kms_handle);
    if (r != 0 || kms_handle == 0u) {
        ac_drm_bo_free(dev, bo);
        if (out_error)
            *out_error = "ac_drm_bo_export(kms) failed";
        return false;
    }

    uint64_t gpu_va = 0;
    amdgpu_va_handle va_handle = nullptr;
    r = ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general,
                              aligned_size, preferred_gpu_va_alignment(aligned_size, align), 0ull, &gpu_va,
                              &va_handle, 0ull);
    if (r != 0 || gpu_va == 0ull || !is_canonical_gpu_va(gpu_va)) {
        ac_drm_bo_free(dev, bo);
        if (out_error)
            *out_error = "ac_drm_va_range_alloc failed";
        return false;
    }

    const uint64_t drm_vm_flags = to_amdgpu_vm_flags(vm_flags);
    r = ac_drm_bo_va_op_raw(dev, kms_handle, 0ull, aligned_size,
                            gpu_va, drm_vm_flags, AMDGPU_VA_OP_MAP);
    if (r != 0) {
        ac_drm_va_range_free(va_handle);
        ac_drm_bo_free(dev, bo);
        if (out_error)
            *out_error = "ac_drm_bo_va_op_raw(MAP) failed";
        return false;
    }

    void *cpu = nullptr;
    if (cpu_map) {
        r = ac_drm_bo_cpu_map(dev, bo, &cpu);
        if (r != 0 || !cpu) {
            ac_drm_bo_va_op_raw(dev, kms_handle, 0ull, aligned_size,
                                gpu_va, 0ull, AMDGPU_VA_OP_UNMAP);
            ac_drm_va_range_free(va_handle);
            ac_drm_bo_free(dev, bo);
            if (out_error)
                *out_error = "ac_drm_bo_cpu_map failed";
            return false;
        }
    }

    out_bo->gpu_va = gpu_va;
    out_bo->size = aligned_size;
    out_bo->cpu = cpu;
    out_bo->kms_handle = kms_handle;
    out_bo->bo_opaque = bo.abo;
    out_bo->va_opaque = va_handle;
    out_bo->domain = domain;
    out_bo->vm_flags = vm_flags;
    out_bo->cpu_mapped = cpu_map;
    out_bo->zeroed = false;
    out_bo->has_gfx12_dcc = use_dcc;
    return true;
}

void darwin_free_bo(void *ctx, NativeBo *bo) {
    auto *dev = static_cast<ac_drm_device *>(ctx);
    if (!dev || !bo)
        return;
    ac_drm_bo drm_bo = {};
    drm_bo.abo = static_cast<amdgpu_bo_handle>(bo->bo_opaque);
    if (bo->cpu && drm_bo.abo) {
        ac_drm_bo_cpu_unmap(dev, drm_bo);
    }
    if (bo->kms_handle && bo->gpu_va && bo->size) {
        ac_drm_bo_va_op_raw(dev, bo->kms_handle, 0ull, bo->size,
                            bo->gpu_va, 0ull, AMDGPU_VA_OP_UNMAP);
    }
    if (bo->va_opaque) {
        ac_drm_va_range_free(static_cast<amdgpu_va_handle>(bo->va_opaque));
    }
    if (drm_bo.abo) {
        ac_drm_bo_free(dev, drm_bo);
    }
    *bo = {};
}

bool darwin_zero_bo(void *ctx, NativeBo *bo) {
    (void)ctx;
    if (!bo || bo->size == 0ull)
        return false;
    if (bo->cpu) {
        std::memset(bo->cpu, 0, static_cast<size_t>(bo->size));
        cpu_store_fence();
        bo->zeroed = true;
        return true;
    }
    /* Non-CPU-mapped VRAM requires a GPU clear hook; fail closed if unavailable. */
    return false;
}

} // namespace

NativeMemBackendOps make_darwin_mem_backend(void *ac_drm_device_ptr) {
    NativeMemBackendOps ops;
    ops.alloc_bo = darwin_alloc_bo;
    ops.free_bo = darwin_free_bo;
    ops.zero_bo = darwin_zero_bo;
    ops.ctx = ac_drm_device_ptr;
    return ops;
}
#endif /* HAVE_AMDGPU_DARWIN */

/* ---- PureVramRecyclePool ---- */

PureVramRecyclePool::PureVramRecyclePool(NativeMemBackendOps ops,
                                         uint64_t vram_cap_bytes,
                                         uint64_t gtt_cap_bytes,
                                         uint64_t idle_reap_ns)
    : ops_(ops),
      vram_cap_bytes_(vram_cap_bytes ? vram_cap_bytes : kDefaultVramRecycleCap),
      gtt_cap_bytes_(gtt_cap_bytes ? gtt_cap_bytes : kDefaultGttRecycleCap),
      idle_reap_ns_(idle_reap_ns ? idle_reap_ns : kRecycleIdleReapNs) {
    stats_.vram_cap_bytes = vram_cap_bytes_;
    stats_.gtt_cap_bytes = gtt_cap_bytes_;
}

PureVramRecyclePool::~PureVramRecyclePool() {
    flush_all();
}

uint64_t PureVramRecyclePool::bucket_size_for(uint64_t req_bytes) {
    if (req_bytes == 0ull)
        return kPageBytes;
    if (req_bytes <= kPageBytes)
        return kPageBytes;
    if (req_bytes > kMaxRecycleBlockBytes)
        return align_up_u64(req_bytes, kPageBytes);

    uint64_t b = kPageBytes;
    while (b < req_bytes && b < kMaxRecycleBlockBytes)
        b <<= 1u;
    return b;
}

uint32_t PureVramRecyclePool::bucket_index_for(uint64_t bucket_bytes) {
    if (!is_power_of_two(bucket_bytes))
        return kNumBuckets;
    if (bucket_bytes < (1ull << kMinBucketShift) || bucket_bytes > (1ull << kMaxBucketShift))
        return kNumBuckets;
    uint32_t shift = 0u;
    uint64_t v = bucket_bytes;
    while (v > 1ull) {
        v >>= 1u;
        ++shift;
    }
    return shift - kMinBucketShift;
}

void PureVramRecyclePool::destroy_bo(NativeBo &bo) {
    /* The GPU still writes this memory. If the clear never ends the memory is not given back. */
    if (bo.zero_seq != 0ull && !ops_.zero_done(ops_.ctx, bo.zero_seq, true)) {
        bo = {};
        return;
    }
    if (bo.gpu_va != 0ull || bo.bo_opaque != nullptr || bo.cpu != nullptr) {
        if (ops_.free_bo)
            ops_.free_bo(ops_.ctx, &bo);
    }
    bo = {};
}

void PureVramRecyclePool::zero_bucket_async(std::deque<Entry> &q) {
    std::vector<Entry> dirty;
    std::vector<NativeBo> bos;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = q.begin(); it != q.end();) {
            NativeBo &bo = it->bo;
            if (bo.zero_seq != 0ull && ops_.zero_done(ops_.ctx, bo.zero_seq, false)) {
                bo.zero_seq = 0ull;
                bo.zeroed = true;
            }
            if (bo.zeroed || bo.zero_seq != 0ull || bo.cpu || bo.has_gfx12_dcc) {
                ++it;
                continue;
            }
            vram_cached_bytes_ -= bo.size;
            bos.push_back(bo);
            dirty.push_back(*it);
            it = q.erase(it);
        }
    }
    if (dirty.empty())
        return;
    /* Submitting can free other buffers into this pool, so the lock is not held here. */
    uint64_t seq = 0ull;
    const bool started = ops_.zero_bos_async(ops_.ctx, bos, &seq) && seq != 0ull;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto &e : dirty) {
        e.bo.zero_seq = started ? seq : 0ull;
        vram_cached_bytes_ += e.bo.size;
        q.push_back(e);
    }
    std::sort(q.begin(), q.end(), [](const Entry &x, const Entry &y) { return x.lru_seq < y.lru_seq; });
    if (started)
        stats_.async_zeroes += dirty.size();
}

bool PureVramRecyclePool::acquire(uint64_t size_bytes,
                                  uint64_t alignment,
                                  MemDomain domain,
                                  uint64_t vm_flags,
                                  bool cpu_map,
                                  uint64_t owner_id,
                                  bool require_zeroed,
                                  NativeBo &out_bo,
                                  bool *out_reused,
                                  std::string &out_error) {
    out_bo = {};
    if (out_reused)
        *out_reused = false;

    if (!ops_.alloc_bo || size_bytes == 0ull || domain == MemDomain::None) {
        out_error = "invalid PureVramRecyclePool::acquire argument";
        return false;
    }
    const uint64_t eff_align = std::max(alignment ? alignment : kPageBytes, kPageBytes);
    if (!is_power_of_two(eff_align)) {
        out_error = "non-power-of-two alignment";
        return false;
    }

    const uint64_t alloc_size = (size_bytes <= kMaxRecycleBlockBytes)
                                    ? bucket_size_for(size_bytes)
                                    : align_up_u64(size_bytes, kPageBytes);
    if (alloc_size == 0ull) {
        out_error = "allocation size overflow";
        return false;
    }

    const uint32_t bidx = bucket_index_for(alloc_size);
    {
        std::vector<NativeBo> reaped;
        {
            std::lock_guard<std::mutex> lock(mu_);
            reap_idle_locked(monotonic_now_ns(), reaped);
        }
        for (auto &victim : reaped)
            destroy_bo(victim);
    }

    /* A GPU clear queues behind the work of other command queues, so do not wait for it here. */
    const bool async_zero = ops_.zero_bos_async && ops_.zero_done && domain == MemDomain::Vram && !cpu_map;
    if (async_zero && bidx < kNumBuckets)
        zero_bucket_async(vram_buckets_[bidx]);

    /* Attempt to reuse from the matching size bucket (prefer same-owner first). */
    while (bidx < kNumBuckets) {
        NativeBo candidate = {};
        bool found = false;
        bool same_owner = false;

        {
            std::lock_guard<std::mutex> lock(mu_);
            auto &q = (domain == MemDomain::Vram) ? vram_buckets_[bidx] : gtt_buckets_[bidx];
            auto chosen = q.end();

            for (auto it = q.begin(); it != q.end(); ++it) {
                const NativeBo &b = it->bo;
                if (b.domain == domain && !b.has_gfx12_dcc && (!async_zero || b.zeroed) &&
                    b.vm_flags == vm_flags &&
                    b.cpu_mapped == cpu_map &&
                    (b.gpu_va & (eff_align - 1ull)) == 0ull) {
                    if (b.owner_id == owner_id && owner_id != 0ull) {
                        chosen = it;
                        same_owner = true;
                        break;
                    }
                    if (chosen == q.end())
                        chosen = it;
                }
            }

            if (chosen != q.end()) {
                candidate = chosen->bo;
                q.erase(chosen);
                if (domain == MemDomain::Vram)
                    vram_cached_bytes_ -= candidate.size;
                else
                    gtt_cached_bytes_ -= candidate.size;
                found = true;
            }
        }

        if (!found)
            break;

        const bool cross_client = !same_owner || (candidate.owner_id != owner_id) || (owner_id == 0ull);
        const bool must_zero = require_zeroed || cross_client;

        if (must_zero && !candidate.zeroed) {
            bool zero_ok = false;
            if (ops_.zero_bo) {
                zero_ok = ops_.zero_bo(ops_.ctx, &candidate);
            } else if (candidate.cpu) {
                std::memset(candidate.cpu, 0, static_cast<size_t>(candidate.size));
                cpu_store_fence();
                zero_ok = true;
            }
            if (!zero_ok) {
                /* Fail closed: never expose unzeroed VRAM from another client. */
                destroy_bo(candidate);
                std::lock_guard<std::mutex> lock(mu_);
                stats_.zero_fail_evicts++;
                continue;
            }
            candidate.zeroed = true;
            if (cross_client) {
                std::lock_guard<std::mutex> lock(mu_);
                stats_.cross_client_zeroes++;
            }
        }

        candidate.owner_id = owner_id;
        out_bo = candidate;
        if (out_reused)
            *out_reused = true;
        {
            std::lock_guard<std::mutex> lock(mu_);
            stats_.total_acquires++;
            if (cross_client)
                stats_.cross_client_hits++;
            else
                stats_.same_owner_hits++;
        }
        return true;
    }

    /* Fresh allocation from backend (on OOM/failure, flush non-empty recycle pool once and retry). */
    if (!ops_.alloc_bo(ops_.ctx, alloc_size, eff_align, domain, vm_flags, cpu_map,
                       &out_bo, &out_error)) {
        bool had_cached = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            had_cached = (vram_cached_bytes_ > 0ull || gtt_cached_bytes_ > 0ull);
        }
        if (!had_cached) {
            return false;
        }
        flush_all();
        if (!ops_.alloc_bo(ops_.ctx, alloc_size, eff_align, domain, vm_flags, cpu_map,
                           &out_bo, &out_error)) {
            return false;
        }
    }
    if (out_bo.gpu_va == 0ull || !is_canonical_gpu_va(out_bo.gpu_va) ||
        (out_bo.gpu_va & (eff_align - 1ull)) != 0ull) {
        destroy_bo(out_bo);
        out_error = "backend returned invalid or misaligned GPU VA";
        return false;
    }

    if (require_zeroed && !out_bo.zeroed) {
        bool zero_ok = false;
        if (ops_.zero_bo) {
            zero_ok = ops_.zero_bo(ops_.ctx, &out_bo);
        } else if (out_bo.cpu) {
            std::memset(out_bo.cpu, 0, static_cast<size_t>(out_bo.size));
            cpu_store_fence();
            zero_ok = true;
        }
        if (!zero_ok) {
            destroy_bo(out_bo);
            out_error = "failed to zero freshly allocated BO";
            return false;
        }
        out_bo.zeroed = true;
    }

    out_bo.owner_id = owner_id;
    {
        std::lock_guard<std::mutex> lock(mu_);
        stats_.total_acquires++;
    }
    return true;
}

void PureVramRecyclePool::reap_idle_locked(uint64_t now_ns,
                                           std::vector<NativeBo> &out_victims) {
    auto reap = [&](std::deque<Entry> *buckets, uint64_t &cached) {
        for (uint32_t i = 0u; i < kNumBuckets; ++i) {
            while (!buckets[i].empty()) {
                const Entry &entry = buckets[i].front();
                if (now_ns < entry.idle_since_ns ||
                    now_ns - entry.idle_since_ns <= idle_reap_ns_) {
                    break;
                }
                NativeBo victim = entry.bo;
                buckets[i].pop_front();
                cached -= victim.size;
                stats_.idle_evictions++;
                out_victims.push_back(victim);
            }
        }
    };
    reap(vram_buckets_, vram_cached_bytes_);
    reap(gtt_buckets_, gtt_cached_bytes_);
}

void PureVramRecyclePool::evict_oldest_locked(MemDomain domain,
                                              uint64_t target_free_bytes,
                                              std::vector<NativeBo> &out_victims) {
    auto *buckets = (domain == MemDomain::Vram) ? vram_buckets_ : gtt_buckets_;
    uint64_t &cached = (domain == MemDomain::Vram) ? vram_cached_bytes_ : gtt_cached_bytes_;

    while (cached > 0ull && target_free_bytes > 0ull) {
        uint32_t oldest_bucket = kNumBuckets;
        uint64_t oldest_seq = UINT64_MAX;
        for (uint32_t i = 0u; i < kNumBuckets; ++i) {
            if (!buckets[i].empty() && buckets[i].front().lru_seq < oldest_seq) {
                oldest_seq = buckets[i].front().lru_seq;
                oldest_bucket = i;
            }
        }
        if (oldest_bucket == kNumBuckets)
            break;

        NativeBo victim = buckets[oldest_bucket].front().bo;
        buckets[oldest_bucket].pop_front();
        cached -= victim.size;
        stats_.cap_evictions++;
        if (victim.size >= target_free_bytes)
            target_free_bytes = 0ull;
        else
            target_free_bytes -= victim.size;
        out_victims.push_back(victim);
    }
}

uint64_t PureVramRecyclePool::dcc_class_size(uint64_t size_bytes) {
    const uint64_t bucket = bucket_size_for(size_bytes);
    if (size_bytes > kMaxRecycleBlockBytes)
        return size_bytes;
    return align_up_u64(size_bytes, std::max<uint64_t>(kDccMinAlignBytes, bucket / 16ull));
}

bool PureVramRecyclePool::reuse_dcc(uint64_t size_bytes, uint64_t alignment, uint64_t vm_flags,
                                    uint64_t owner_id, NativeBo &out_bo) {
    out_bo = {};
    const uint32_t first = bucket_index_for(bucket_size_for(size_bytes));
    if (!recycle_dcc_ || first >= kNumBuckets)
        return false;
    /* A layer that grows or shrinks asks for another size in every frame: take the smallest cached
     * BO that holds it and wastes at most a third. */
    const uint64_t limit = size_bytes + size_bytes / 3ull;
    std::vector<NativeBo> reaped;
    {
        std::lock_guard<std::mutex> lock(mu_);
        reap_idle_locked(monotonic_now_ns(), reaped);
        std::deque<Entry> *best_q = nullptr;
        std::deque<Entry>::iterator best;
        for (uint32_t i = first; i < std::min(first + 2u, kNumBuckets); ++i) {
            auto &q = vram_buckets_[i];
            for (auto it = q.begin(); it != q.end(); ++it) {
                const NativeBo &b = it->bo;
                if (b.has_gfx12_dcc && b.size >= size_bytes && b.size <= limit && b.phys_align == alignment &&
                    b.vm_flags == vm_flags && b.owner_id == owner_id && (!best_q || b.size < best->bo.size)) {
                    best_q = &q;
                    best = it;
                }
            }
        }
        if (best_q) {
            out_bo = best->bo;
            best_q->erase(best);
            vram_cached_bytes_ -= out_bo.size;
            stats_.total_acquires++;
            stats_.same_owner_hits++;
        }
    }
    for (auto &victim : reaped)
        destroy_bo(victim);
    return out_bo.gpu_va != 0ull;
}

void PureVramRecyclePool::recycle(NativeBo &bo) {
    if (bo.gpu_va == 0ull || bo.size == 0ull) {
        bo = {};
        return;
    }

    /* Mark dirty: client may have written arbitrary data to this BO. */
    bo.zeroed = false;

    const uint32_t bidx = bucket_index_for(bo.has_gfx12_dcc ? bucket_size_for(bo.size) : bo.size);
    const bool is_vram = (bo.domain == MemDomain::Vram);
    const bool is_gtt = (bo.domain == MemDomain::Gtt);
    const uint64_t cap = is_vram ? vram_cap_bytes_ : (is_gtt ? gtt_cap_bytes_ : 0ull);

    if (bidx >= kNumBuckets || (!is_vram && !is_gtt) || bo.size > cap ||
        (bo.has_gfx12_dcc && !recycle_dcc_)) {
        destroy_bo(bo);
        std::lock_guard<std::mutex> lock(mu_);
        stats_.direct_frees++;
        return;
    }

    std::vector<NativeBo> victims;
    {
        const uint64_t now_ns = monotonic_now_ns();
        std::lock_guard<std::mutex> lock(mu_);
        reap_idle_locked(now_ns, victims);
        uint64_t &cached = is_vram ? vram_cached_bytes_ : gtt_cached_bytes_;
        if (cached + bo.size > cap) {
            evict_oldest_locked(bo.domain, (cached + bo.size) - cap, victims);
        }
        if (cached + bo.size > cap) {
            victims.push_back(bo);
            bo = {};
            stats_.direct_frees++;
        } else {
            auto &q = is_vram ? vram_buckets_[bidx] : gtt_buckets_[bidx];
            q.push_back(Entry{bo, ++lru_seq_, now_ns});
            cached += bo.size;
            bo = {};
        }
    }
    for (auto &victim : victims)
        destroy_bo(victim);
}

void PureVramRecyclePool::flush_domain(MemDomain domain) {
    std::vector<NativeBo> to_free;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto *buckets = (domain == MemDomain::Vram) ? vram_buckets_ : gtt_buckets_;
        for (uint32_t i = 0u; i < kNumBuckets; ++i) {
            while (!buckets[i].empty()) {
                to_free.push_back(buckets[i].front().bo);
                buckets[i].pop_front();
            }
        }
        if (domain == MemDomain::Vram)
            vram_cached_bytes_ = 0ull;
        else
            gtt_cached_bytes_ = 0ull;
    }
    for (auto &b : to_free)
        destroy_bo(b);
}

void PureVramRecyclePool::flush_all() {
    flush_domain(MemDomain::Vram);
    flush_domain(MemDomain::Gtt);
}

RecyclePoolStats PureVramRecyclePool::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    RecyclePoolStats s = stats_;
    s.vram_cached_bytes = vram_cached_bytes_;
    s.gtt_cached_bytes = gtt_cached_bytes_;
    return s;
}

/* ---- NativeCodeHeap ---- */

NativeCodeHeap::~NativeCodeHeap() {
    shutdown();
}

bool NativeCodeHeap::init(NativeMemBackendOps ops,
                          uint64_t capacity_bytes,
                          std::string &out_error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!chunks_.empty())
        return true;
    if (!ops.alloc_bo || capacity_bytes <= kCodeChunkTailBytes) {
        out_error = "invalid NativeCodeHeap::init argument";
        return false;
    }
    ops_ = ops;
    return add_chunk_locked(capacity_bytes, out_error);
}

bool NativeCodeHeap::add_chunk_locked(uint64_t bytes, std::string &out_error) {
    const uint64_t vm_flags =
        kVmFlagReadable | kVmFlagWriteable | kVmFlagExecutable | kVmFlagMtypeUc;
    Chunk chunk;
    if (!ops_.alloc_bo(ops_.ctx, align_up_u64(bytes, kPageBytes), kPageBytes, MemDomain::Vram,
                       vm_flags, true, &chunk.bo, &out_error))
        return false;
    if (chunk.bo.gpu_va == 0ull || !is_canonical_gpu_va(chunk.bo.gpu_va) || !chunk.bo.cpu ||
        (chunk.bo.vm_flags & kVmFlagExecutable) == 0ull) {
        if (ops_.free_bo)
            ops_.free_bo(ops_.ctx, &chunk.bo);
        out_error = "code heap BO missing canonical VA, CPU map, or EXECUTABLE VM flag";
        return false;
    }
    auto *tail = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(chunk.bo.cpu) + chunk.bo.size -
                                              kCodeChunkTailBytes);
    std::fill_n(tail, kCodeChunkTailBytes / sizeof(uint32_t), kGfx12IsaCodeEnd);
    chunks_.push_back(chunk);
    return true;
}

void NativeCodeHeap::shutdown() {
    std::lock_guard<std::mutex> lock(mu_);
    if (ops_.free_bo)
        for (Chunk &chunk : chunks_)
            ops_.free_bo(ops_.ctx, &chunk.bo);
    chunks_.clear();
    uploaded_.clear();
}

bool NativeCodeHeap::upload_isa(const uint32_t *code_words,
                                size_t word_count,
                                uint64_t &out_code_va,
                                std::string &out_error) {
    out_code_va = 0ull;
    if (!code_words || word_count == 0u) {
        out_error = "empty ISA code buffer";
        return false;
    }
    const uint64_t code_bytes = static_cast<uint64_t>(word_count) * sizeof(uint32_t);
    const Sha256Digest digest = Sha256::hash_bytes(code_words, static_cast<size_t>(code_bytes));
    std::lock_guard<std::mutex> lock(mu_);
    if (chunks_.empty()) {
        out_error = "NativeCodeHeap is not initialized";
        return false;
    }
    if (const auto it = uploaded_.find(digest); it != uploaded_.end()) {
        out_code_va = it->second;
        return true;
    }

    const uint64_t needed = align_up_u64(code_bytes + kCodeGuardBytes, kCodeAlignBytes);
    uint64_t total = 0ull;
    Chunk *chunk = nullptr;
    for (Chunk &c : chunks_) {
        total += c.bo.size;
        if (!chunk && c.cursor + needed + kCodeChunkTailBytes <= c.bo.size)
            chunk = &c;
    }
    if (!chunk) {
        if (!add_chunk_locked(std::max(needed + kCodeChunkTailBytes, std::min(total, kMaxCodeChunkBytes)), out_error)) {
            out_error = "no memory for shader code: " + out_error;
            return false;
        }
        chunk = &chunks_.back();
    }

    auto *dst = static_cast<uint8_t *>(chunk->bo.cpu) + chunk->cursor;
    std::memcpy(dst, code_words, static_cast<size_t>(code_bytes));
    auto *guard = reinterpret_cast<uint32_t *>(dst + code_bytes);
    for (uint32_t i = 0u; i < kCodeGuardBytes / sizeof(uint32_t); ++i)
        guard[i] = kGfx12IsaCodeEnd;
    cpu_store_fence();

    out_code_va = chunk->bo.gpu_va + chunk->cursor;
    chunk->cursor += needed;
    uploaded_.emplace(digest, out_code_va);
    return true;
}

/* ---- NativeHeap (MTLHeap sub-allocator) ---- */

bool NativeHeap::init(const NativeBo &backing_bo, HeapType heap_type, StorageMode storage_mode) {
    std::lock_guard<std::mutex> lock(mu_);
    if (backing_bo.gpu_va == 0ull || !is_canonical_gpu_va(backing_bo.gpu_va) ||
        backing_bo.size < kLinearAlignBytes ||
        (backing_bo.gpu_va & (kLinearAlignBytes - 1ull)) != 0ull) {
        return false;
    }
    backing_bo_ = backing_bo;
    heap_type_ = heap_type;
    storage_mode_ = storage_mode;
    next_id_ = 1ull;
    used_bytes_ = 0ull;
    high_water_ = 0ull;
    use_heap_depth_ = 0u;
    free_list_.clear();
    free_list_.push_back(FreeRange{0ull, backing_bo.size});
    handles_.clear();
    initialized_ = true;
    return true;
}

void NativeHeap::reset() {
    std::lock_guard<std::mutex> lock(mu_);
    initialized_ = false;
    backing_bo_ = {};
    free_list_.clear();
    handles_.clear();
    used_bytes_ = 0ull;
    high_water_ = 0ull;
    use_heap_depth_ = 0u;
}

void NativeHeap::return_interval_locked(uint64_t offset, uint64_t size) {
    if (size == 0ull)
        return;

    auto it = std::lower_bound(free_list_.begin(), free_list_.end(), offset,
                               [](const FreeRange &r, uint64_t off) { return r.offset < off; });
    it = free_list_.insert(it, FreeRange{offset, size});

    /* Coalesce with next free range. */
    if (it + 1 != free_list_.end() && it->offset + it->size == (it + 1)->offset) {
        it->size += (it + 1)->size;
        free_list_.erase(it + 1);
    }
    /* Coalesce with previous free range. */
    if (it != free_list_.begin() && (it - 1)->offset + (it - 1)->size == it->offset) {
        (it - 1)->size += it->size;
        free_list_.erase(it);
    }
}

void NativeHeap::flush_deferred_locked() {
    if (use_heap_depth_ != 0u)
        return;
    for (auto it = handles_.begin(); it != handles_.end();) {
        HandleRecord &rec = it->second;
        if (rec.deferred_release && rec.interval_active) {
            return_interval_locked(rec.offset, rec.size);
            used_bytes_ -= rec.size;
            rec.interval_active = false;
            rec.deferred_release = false;
        }
        ++it;
    }
}

bool NativeHeap::suballocate(uint64_t req_size,
                             uint64_t alignment,
                             HeapSuballoc &out_alloc) {
    out_alloc = {};
    if (req_size == 0ull)
        return false;

    const uint64_t eff_align = std::max(alignment ? alignment : kLinearAlignBytes, kLinearAlignBytes);
    if (!is_power_of_two(eff_align))
        return false;

    const uint64_t extent = align_up_u64(req_size, eff_align);
    if (extent == 0ull)
        return false;

    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || extent > backing_bo_.size)
        return false;
    /* Backing BO base must satisfy requested alignment so gpu_va + offset is aligned. */
    if ((backing_bo_.gpu_va & (eff_align - 1ull)) != 0ull)
        return false;

    for (size_t i = 0; i < free_list_.size(); ++i) {
        const uint64_t range_start = free_list_[i].offset;
        const uint64_t range_end = range_start + free_list_[i].size;
        const uint64_t cand = align_up_u64(range_start, eff_align);
        if (cand == 0ull && range_start != 0ull)
            continue;
        if (cand <= range_end && extent <= range_end - cand) {
            const uint64_t alloc_end = cand + extent;
            const uint64_t prefix = cand - range_start;
            const uint64_t suffix = range_end - alloc_end;

            if (prefix > 0ull && suffix > 0ull) {
                free_list_[i].size = prefix;
                free_list_.insert(free_list_.begin() + static_cast<ptrdiff_t>(i + 1),
                                  FreeRange{alloc_end, suffix});
            } else if (prefix > 0ull) {
                free_list_[i].size = prefix;
            } else if (suffix > 0ull) {
                free_list_[i].offset = alloc_end;
                free_list_[i].size = suffix;
            } else {
                free_list_.erase(free_list_.begin() + static_cast<ptrdiff_t>(i));
            }

            const uint64_t id = next_id_++;
            const bool reused = (cand < high_water_);
            if (alloc_end > high_water_)
                high_water_ = alloc_end;

            handles_[id] = HandleRecord{
                cand, extent, req_size, eff_align, false, true, false
            };
            used_bytes_ += extent;

            out_alloc.alloc_id = id;
            out_alloc.offset = cand;
            out_alloc.size = extent;
            out_alloc.req_size = req_size;
            out_alloc.alignment = eff_align;
            out_alloc.gpu_va = backing_bo_.gpu_va + cand;
            out_alloc.cpu = backing_bo_.cpu
                                ? (static_cast<uint8_t *>(backing_bo_.cpu) + cand)
                                : nullptr;
            out_alloc.aliasable = false;
            out_alloc.reused = reused;
            return true;
        }
    }
    return false;
}

bool NativeHeap::suballocate_at(uint64_t offset,
                                uint64_t req_size,
                                uint64_t alignment,
                                HeapSuballoc &out_alloc) {
    out_alloc = {};
    if (req_size == 0ull)
        return false;

    const uint64_t eff_align = std::max(alignment ? alignment : kLinearAlignBytes, kLinearAlignBytes);
    if (!is_power_of_two(eff_align) || (offset & (eff_align - 1ull)) != 0ull)
        return false;

    const uint64_t extent = align_up_u64(req_size, eff_align);
    if (extent == 0ull)
        return false;

    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || heap_type_ != HeapType::Placement)
        return false;
    if ((backing_bo_.gpu_va & (eff_align - 1ull)) != 0ull)
        return false;
    if (offset > backing_bo_.size || extent > backing_bo_.size - offset)
        return false;

    const uint64_t alloc_end = offset + extent;
    for (size_t i = 0; i < free_list_.size(); ++i) {
        const uint64_t r0 = free_list_[i].offset;
        const uint64_t r1 = r0 + free_list_[i].size;
        if (offset >= r0 && alloc_end <= r1) {
            const uint64_t prefix = offset - r0;
            const uint64_t suffix = r1 - alloc_end;
            if (prefix > 0ull && suffix > 0ull) {
                free_list_[i].size = prefix;
                free_list_.insert(free_list_.begin() + static_cast<ptrdiff_t>(i + 1),
                                  FreeRange{alloc_end, suffix});
            } else if (prefix > 0ull) {
                free_list_[i].size = prefix;
            } else if (suffix > 0ull) {
                free_list_[i].offset = alloc_end;
                free_list_[i].size = suffix;
            } else {
                free_list_.erase(free_list_.begin() + static_cast<ptrdiff_t>(i));
            }

            const uint64_t id = next_id_++;
            const bool reused = (offset < high_water_);
            if (alloc_end > high_water_)
                high_water_ = alloc_end;

            handles_[id] = HandleRecord{
                offset, extent, req_size, eff_align, false, true, false
            };
            used_bytes_ += extent;

            out_alloc.alloc_id = id;
            out_alloc.offset = offset;
            out_alloc.size = extent;
            out_alloc.req_size = req_size;
            out_alloc.alignment = eff_align;
            out_alloc.gpu_va = backing_bo_.gpu_va + offset;
            out_alloc.cpu = backing_bo_.cpu
                                ? (static_cast<uint8_t *>(backing_bo_.cpu) + offset)
                                : nullptr;
            out_alloc.aliasable = false;
            out_alloc.reused = reused;
            return true;
        }
    }
    return false;
}

bool NativeHeap::make_aliasable(uint64_t alloc_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(alloc_id);
    if (it == handles_.end())
        return false;
    HandleRecord &rec = it->second;
    if (rec.aliasable)
        return true; /* Idempotent per Metal spec. */

    rec.aliasable = true;
    if (rec.interval_active) {
        if (use_heap_depth_ > 0u) {
            /* Defer returning the interval until in-flight useHeap completes. */
            rec.deferred_release = true;
        } else {
            return_interval_locked(rec.offset, rec.size);
            used_bytes_ -= rec.size;
            rec.interval_active = false;
        }
    }
    return true;
}

bool NativeHeap::is_aliasable(uint64_t alloc_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(alloc_id);
    return it != handles_.end() && it->second.aliasable;
}

bool NativeHeap::free_suballoc(uint64_t alloc_id) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = handles_.find(alloc_id);
    if (it == handles_.end())
        return false;
    HandleRecord rec = it->second;
    handles_.erase(it);
    if (rec.interval_active) {
        return_interval_locked(rec.offset, rec.size);
        used_bytes_ -= rec.size;
    }
    return true;
}

void NativeHeap::begin_use_heap() {
    std::lock_guard<std::mutex> lock(mu_);
    ++use_heap_depth_;
}

void NativeHeap::end_use_heap() {
    std::lock_guard<std::mutex> lock(mu_);
    if (use_heap_depth_ == 0u)
        return;
    --use_heap_depth_;
    if (use_heap_depth_ == 0u)
        flush_deferred_locked();
}

uint64_t NativeHeap::current_allocated_size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return used_bytes_;
}

uint64_t NativeHeap::max_available_size(uint64_t alignment) const {
    const uint64_t eff_align = std::max(alignment ? alignment : kLinearAlignBytes, kLinearAlignBytes);
    if (!is_power_of_two(eff_align))
        return 0ull;

    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || (backing_bo_.gpu_va & (eff_align - 1ull)) != 0ull)
        return 0ull;

    uint64_t best = 0ull;
    for (const auto &r : free_list_) {
        const uint64_t cand = align_up_u64(r.offset, eff_align);
        if (cand == 0ull && r.offset != 0ull)
            continue;
        const uint64_t end = r.offset + r.size;
        if (cand < end) {
            const uint64_t avail = (end - cand) & ~(eff_align - 1ull);
            if (avail > best)
                best = avail;
        }
    }
    return best;
}

/* ---- NativeMemoryManager ---- */

NativeMemoryManager::~NativeMemoryManager() {
    shutdown();
}

bool NativeMemoryManager::init(NativeMemBackendOps ops,
                               const BarClassification &bar_info,
                               uint64_t code_heap_bytes,
                               uint64_t vram_recycle_cap,
                               uint64_t gtt_recycle_cap,
                               std::string &out_error) {
    if (initialized_)
        return true;
    if (!ops.alloc_bo || !ops.free_bo || bar_info.bar_class == BarClass::Unknown) {
        out_error = "invalid NativeMemoryManager::init arguments";
        return false;
    }

    ops_ = ops;
    bar_info_ = bar_info;

    /* 1. Allocate and zero the global zero-page BO (never 0x0 BDA for unbound slots). */
    const uint64_t zero_vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
    if (!ops_.alloc_bo(ops_.ctx, kPageBytes, kPageBytes, MemDomain::Gtt,
                       zero_vm_flags, true, &zero_page_bo_, &out_error)) {
        shutdown();
        return false;
    }
    if (zero_page_bo_.gpu_va == 0ull || !is_canonical_gpu_va(zero_page_bo_.gpu_va) ||
        !zero_page_bo_.cpu) {
        out_error = "zero-page BO missing valid canonical VA or CPU mapping";
        shutdown();
        return false;
    }
    std::memset(zero_page_bo_.cpu, 0, static_cast<size_t>(zero_page_bo_.size));
    cpu_store_fence();
    zero_page_bo_.zeroed = true;

    /* 2. Allocate executable VRAM code heap (AMDGPU_VM_PAGE_EXECUTABLE). */
    const uint64_t heap_sz = code_heap_bytes ? code_heap_bytes : kDefaultCodeHeapBytes;
    if (!code_heap_.init(ops_, heap_sz, out_error)) {
        shutdown();
        return false;
    }

    /* 3. Create size-bucketed recycle pool with separate VRAM and 128 MiB GTT caps. */
    pool_ = new PureVramRecyclePool(ops_,
                                    vram_recycle_cap ? vram_recycle_cap : kDefaultVramRecycleCap,
                                    gtt_recycle_cap ? gtt_recycle_cap : kDefaultGttRecycleCap);
    initialized_ = true;
    return true;
}

void NativeMemoryManager::shutdown() {
    delete pool_;
    pool_ = nullptr;
    code_heap_.shutdown();
    if (zero_page_bo_.gpu_va != 0ull && ops_.free_bo) {
        ops_.free_bo(ops_.ctx, &zero_page_bo_);
    }
    zero_page_bo_ = {};
    initialized_ = false;
}

bool NativeMemoryManager::alloc_resource(uint64_t size_bytes,
                                         uint64_t alignment,
                                         StorageMode storage_mode,
                                         CpuCacheMode cpu_cache_mode,
                                         uint64_t owner_id,
                                         bool require_zeroed,
                                         NativeBo &out_bo,
                                         bool *out_reused,
                                         std::string &out_error) {
    out_bo = {};
    if (out_reused)
        *out_reused = false;
    if (!initialized_ || !pool_) {
        out_error = "NativeMemoryManager is not initialized";
        return false;
    }

    const PlacementDecision place =
        choose_memory_placement(bar_info_.bar_class, storage_mode, cpu_cache_mode, false);
    if (!place.valid) {
        out_error = "storage mode does not permit backing allocation";
        return false;
    }

    if (pool_->acquire(size_bytes, alignment, place.domain, place.vm_flags,
                       place.cpu_mapped, owner_id, require_zeroed,
                       out_bo, out_reused, out_error)) {
        return true;
    }

    /* On Full-BAR VRAM exhaustion for CPU-accessible Shared/Managed resources, fall back cleanly to GTT. */
    if (place.domain == MemDomain::Vram && place.cpu_mapped) {
        pool_->flush_domain(MemDomain::Vram);
        if (pool_->acquire(size_bytes, alignment, MemDomain::Vram, place.vm_flags,
                           place.cpu_mapped, owner_id, require_zeroed,
                           out_bo, out_reused, out_error)) {
            return true;
        }
        return pool_->acquire(size_bytes, alignment, MemDomain::Gtt, place.vm_flags,
                              place.cpu_mapped, owner_id, require_zeroed,
                              out_bo, out_reused, out_error);
    }

    if (place.domain == MemDomain::Vram) {
        pool_->flush_domain(MemDomain::Vram);
        return pool_->acquire(size_bytes, alignment, MemDomain::Vram, place.vm_flags,
                              place.cpu_mapped, owner_id, require_zeroed,
                              out_bo, out_reused, out_error);
    }
    return false;
}

void NativeMemoryManager::free_resource(NativeBo &bo) {
    if (!pool_) {
        if (ops_.free_bo && bo.gpu_va != 0ull)
            ops_.free_bo(ops_.ctx, &bo);
        bo = {};
        return;
    }
    pool_->recycle(bo);
}

} // namespace gm::native
