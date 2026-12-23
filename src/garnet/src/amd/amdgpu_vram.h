// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_vram.h,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)
// Extended with dynamic free-node pool growth, explicit alloc_at(), and
// compact stack footprint for large 16/32 GiB RDNA4 VRAM pools.

#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <IOKit/IOLib.h>
#else
#include <stdlib.h>
#include <string.h>
#endif

namespace amdgpu {

struct VRAMAllocation {
    uint64_t gpu_va;
    void    *cpu_ptr;
    uint64_t size;
    uint64_t alignment;
    // Optional v0.3.0 O(1) slab metadata (slab_valid == 0 => range allocator).
    uint32_t slab_requested;
    uint32_t slab_chunk_idx;
    uint32_t slab_slot_idx;
    uint32_t slab_chunk_gen;
    uint32_t slab_slot_gen;
    uint8_t  slab_bucket_idx;
    uint8_t  slab_valid;
    uint8_t  slab_hi;
    uint8_t  _slab_pad;
};

class VRAMBumpAllocator {
public:
    static constexpr uint32_t kInitialCapacity = 256u;
    static constexpr uint32_t kMaxCapacity     = 65535u;
    static constexpr uint64_t kMinAlign        = 16384ull;

    VRAMBumpAllocator() = default;
    ~VRAMBumpAllocator() { destroy(); }

    VRAMBumpAllocator(const VRAMBumpAllocator &) = delete;
    VRAMBumpAllocator &operator=(const VRAMBumpAllocator &) = delete;

    void init(uint64_t base, uint64_t size, void *cpuBase = nullptr) {
        destroy();
        m_base = base;
        m_size = size;
        m_cpu_base = static_cast<uint8_t *>(cpuBase);
        __atomic_store_n(&m_bytes_used, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&m_largest_free, 0ull, __ATOMIC_RELAXED);
        m_alloc_count = 0;
        m_head = kInvalid;
        __atomic_store_n(&m_inited, false, __ATOMIC_RELEASE);

        if (size == 0ull || base > UINT64_MAX - size) {
            return;
        }
        if (!grow_pool(kInitialCapacity)) {
            return;
        }

        const uint32_t root = pool_take();
        if (root == kInvalid) {
            destroy();
            return;
        }
        m_pool[root].offset = 0;
        m_pool[root].length = size;
        m_pool[root].next = kInvalid;
        m_head = root;
        __atomic_store_n(&m_largest_free, size, __ATOMIC_RELAXED);
        __atomic_store_n(&m_inited, true, __ATOMIC_RELEASE);
    }

    void reset() {
        if (m_size == 0ull || m_base > UINT64_MAX - m_size) {
            destroy();
            return;
        }
        if (!m_pool && !grow_pool(kInitialCapacity)) {
            __atomic_store_n(&m_inited, false, __ATOMIC_RELEASE);
            __atomic_store_n(&m_largest_free, 0ull, __ATOMIC_RELAXED);
            return;
        }
        for (uint32_t i = 0; i < m_cap; ++i) {
            m_pool[i].offset = 0;
            m_pool[i].length = 0;
            m_pool[i].next = kInvalid;
            m_pool[i].in_use = 0;
        }
        __atomic_store_n(&m_bytes_used, 0ull, __ATOMIC_RELAXED);
        m_alloc_count = 0;
        const uint32_t root = pool_take();
        m_pool[root].offset = 0;
        m_pool[root].length = m_size;
        m_pool[root].next = kInvalid;
        m_head = root;
        __atomic_store_n(&m_largest_free, m_size, __ATOMIC_RELAXED);
        __atomic_store_n(&m_inited, true, __ATOMIC_RELEASE);
    }

    void destroy() {
        __atomic_store_n(&m_inited, false, __ATOMIC_RELEASE);
        __atomic_store_n(&m_largest_free, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&m_bytes_used, 0ull, __ATOMIC_RELAXED);
        if (m_pool) {
            const size_t bytes = static_cast<size_t>(m_cap) * sizeof(FreeNode);
#ifdef KERNEL
            IOFree(m_pool, bytes);
#else
            (void)bytes;
            ::free(m_pool);
#endif
            m_pool = nullptr;
        }
        m_cap = 0;
        m_head = kInvalid;
        m_base = 0;
        m_size = 0;
        m_alloc_count = 0;
        m_cpu_base = nullptr;
    }

    bool     is_inited() const { return __atomic_load_n(&m_inited, __ATOMIC_ACQUIRE); }
    uint64_t base() const { return m_base; }
    uint64_t size() const { return m_size; }
    uint64_t bytes_used() const { return __atomic_load_n(&m_bytes_used, __ATOMIC_RELAXED); }
    uint64_t bytes_free() const {
        const uint64_t used = __atomic_load_n(&m_bytes_used, __ATOMIC_RELAXED);
        return (used <= m_size) ? (m_size - used) : 0ull;
    }
    uint32_t alloc_count() const { return m_alloc_count; }
    uint32_t node_capacity() const { return m_cap; }

    uint64_t largest_free_span() const {
        return is_inited() ? __atomic_load_n(&m_largest_free, __ATOMIC_RELAXED) : 0ull;
    }

    bool alloc(uint64_t bytes, uint64_t alignment, VRAMAllocation *out) {
        if (!m_inited || !m_pool || bytes == 0ull || out == nullptr) {
            return false;
        }
        if (alignment != 0ull && (alignment & (alignment - 1ull)) != 0ull) {
            return false;
        }
        if (alignment < kMinAlign) {
            alignment = kMinAlign;
        }
        if (bytes > UINT64_MAX - (alignment - 1ull)) {
            return false;
        }
        return alloc_rounded((bytes + alignment - 1ull) & ~(alignment - 1ull), alignment, out);
    }

    // Place at `placement` alignment when a span allows it, else at `alignment`. The size is
    // rounded to `alignment` either way, so a stricter placement costs no memory.
    bool alloc_preferring(uint64_t bytes, uint64_t alignment, uint64_t placement, VRAMAllocation *out) {
        if (placement > alignment && (placement & (placement - 1ull)) == 0ull && m_inited && m_pool &&
            bytes != 0ull && out != nullptr && (alignment & (alignment - 1ull)) == 0ull) {
            const uint64_t unit = alignment < kMinAlign ? kMinAlign : alignment;
            if (bytes <= UINT64_MAX - (unit - 1ull) && placement >= unit &&
                alloc_rounded((bytes + unit - 1ull) & ~(unit - 1ull), placement, out)) {
                return true;
            }
        }
        return alloc(bytes, alignment, out);
    }

private:
    bool alloc_rounded(uint64_t rounded, uint64_t alignment, VRAMAllocation *out) {
        uint32_t prev = kInvalid;
        uint32_t cur = m_head;
        while (cur != kInvalid) {
            const uint64_t nodeOff = m_pool[cur].offset;
            const uint64_t nodeLen = m_pool[cur].length;
            const uint64_t startAbs = m_base + nodeOff;
            if (startAbs > UINT64_MAX - (alignment - 1ull)) {
                return false;
            }
            const uint64_t alignedAbs = (startAbs + alignment - 1ull) & ~(alignment - 1ull);
            const uint64_t pad = alignedAbs - startAbs;
            if (pad <= nodeLen && rounded <= nodeLen - pad) {
                const uint64_t allocOff = nodeOff + pad;
                if (!carve_node(prev, cur, pad, rounded)) {
                    return false;
                }
                __atomic_store_n(&m_bytes_used, m_bytes_used + rounded, __ATOMIC_RELAXED);
                ++m_alloc_count;
                if (nodeLen >= __atomic_load_n(&m_largest_free, __ATOMIC_RELAXED)) {
                    recompute_largest_free();
                }
                *out = VRAMAllocation {};
                out->gpu_va = m_base + allocOff;
                out->size = rounded;
                out->alignment = alignment;
                out->cpu_ptr = m_cpu_base ? (m_cpu_base + allocOff) : nullptr;
                return true;
            }
            prev = cur;
            cur = m_pool[cur].next;
        }
        return false;
    }

public:
    bool alloc_at(uint64_t gpuVa, uint64_t bytes, VRAMAllocation *out) {
        if (!m_inited || !m_pool || bytes == 0ull || out == nullptr) {
            return false;
        }
        if ((gpuVa & (kMinAlign - 1ull)) != 0ull) {
            return false;
        }
        if (bytes > UINT64_MAX - (kMinAlign - 1ull)) {
            return false;
        }
        const uint64_t rounded = (bytes + kMinAlign - 1ull) & ~(kMinAlign - 1ull);
        if (gpuVa < m_base || gpuVa - m_base > m_size ||
            rounded > m_size - (gpuVa - m_base)) {
            return false;
        }
        const uint64_t targetOff = gpuVa - m_base;

        uint32_t prev = kInvalid;
        uint32_t cur = m_head;
        while (cur != kInvalid) {
            const uint64_t nodeOff = m_pool[cur].offset;
            const uint64_t nodeLen = m_pool[cur].length;
            if (targetOff < nodeOff) {
                return false;
            }
            const uint64_t pad = targetOff - nodeOff;
            if (pad <= nodeLen && rounded <= nodeLen - pad) {
                if (!carve_node(prev, cur, pad, rounded)) {
                    return false;
                }
                __atomic_store_n(&m_bytes_used, m_bytes_used + rounded, __ATOMIC_RELAXED);
                ++m_alloc_count;
                if (nodeLen >= __atomic_load_n(&m_largest_free, __ATOMIC_RELAXED)) {
                    recompute_largest_free();
                }
                *out = VRAMAllocation {};
                out->gpu_va = gpuVa;
                out->size = rounded;
                out->alignment = kMinAlign;
                out->cpu_ptr = m_cpu_base ? (m_cpu_base + targetOff) : nullptr;
                return true;
            }
            prev = cur;
            cur = m_pool[cur].next;
        }
        return false;
    }

    void free(const VRAMAllocation &a) {
        if (!m_inited || !m_pool || a.size == 0ull) {
            return;
        }
        if (a.gpu_va < m_base || a.gpu_va - m_base > m_size ||
            a.size > m_size - (a.gpu_va - m_base) || a.size > m_bytes_used) {
            return;
        }
        const uint64_t offset = a.gpu_va - m_base;
        const uint64_t length = a.size;

        uint32_t prev = kInvalid;
        uint32_t cur = m_head;
        while (cur != kInvalid && m_pool[cur].offset < offset) {
            prev = cur;
            cur = m_pool[cur].next;
        }

        if ((prev != kInvalid && m_pool[prev].offset + m_pool[prev].length > offset) ||
            (cur != kInvalid && offset + length > m_pool[cur].offset)) {
            return;
        }

        bool mergedPrev = false;
        uint64_t mergedLen = length;
        if (prev != kInvalid && m_pool[prev].offset + m_pool[prev].length == offset) {
            m_pool[prev].length += length;
            mergedPrev = true;
            mergedLen = m_pool[prev].length;
        }
        if (cur != kInvalid && offset + length == m_pool[cur].offset) {
            if (mergedPrev) {
                m_pool[prev].length += m_pool[cur].length;
                m_pool[prev].next = m_pool[cur].next;
                pool_release(cur);
                mergedLen = m_pool[prev].length;
            } else {
                m_pool[cur].offset = offset;
                m_pool[cur].length += length;
                mergedLen = m_pool[cur].length;
            }
        } else if (!mergedPrev) {
            uint32_t fresh = pool_take();
            if (fresh == kInvalid) {
                if (!grow_pool(m_cap < kMaxCapacity / 2u ? m_cap * 2u : kMaxCapacity)) {
                    return;
                }
                fresh = pool_take();
                if (fresh == kInvalid) {
                    return;
                }
            }
            m_pool[fresh].offset = offset;
            m_pool[fresh].length = length;
            m_pool[fresh].next = cur;
            if (prev == kInvalid) {
                m_head = fresh;
            } else {
                m_pool[prev].next = fresh;
            }
            mergedLen = length;
        }

        __atomic_store_n(&m_bytes_used, m_bytes_used - length, __ATOMIC_RELAXED);
        if (mergedLen > __atomic_load_n(&m_largest_free, __ATOMIC_RELAXED)) {
            __atomic_store_n(&m_largest_free, mergedLen, __ATOMIC_RELAXED);
        }
        if (m_alloc_count > 0u) {
            --m_alloc_count;
        }
    }

private:
    static constexpr uint32_t kInvalid = 0xFFFFFFFFu;

    struct FreeNode {
        uint64_t offset;
        uint64_t length;
        uint32_t next;
        uint32_t in_use;
    };

    bool grow_pool(uint32_t newCap) {
        if (newCap <= m_cap || newCap > kMaxCapacity) {
            return false;
        }
        const size_t newBytes = static_cast<size_t>(newCap) * sizeof(FreeNode);
#ifdef KERNEL
        FreeNode *nextPool = static_cast<FreeNode *>(IOMalloc(newBytes));
#else
        FreeNode *nextPool = static_cast<FreeNode *>(::malloc(newBytes));
#endif
        if (!nextPool) {
            return false;
        }
        if (m_pool && m_cap > 0u) {
            const size_t oldBytes = static_cast<size_t>(m_cap) * sizeof(FreeNode);
            memcpy(nextPool, m_pool, oldBytes);
#ifdef KERNEL
            IOFree(m_pool, oldBytes);
#else
            ::free(m_pool);
#endif
        }
        for (uint32_t i = m_cap; i < newCap; ++i) {
            nextPool[i].offset = 0;
            nextPool[i].length = 0;
            nextPool[i].next = kInvalid;
            nextPool[i].in_use = 0;
        }
        m_pool = nextPool;
        m_cap = newCap;
        return true;
    }

    uint32_t pool_take() {
        for (uint32_t i = 0; i < m_cap; ++i) {
            if (m_pool[i].in_use == 0u) {
                m_pool[i].in_use = 1u;
                return i;
            }
        }
        return kInvalid;
    }

    void pool_release(uint32_t idx) {
        if (idx >= m_cap) return;
        m_pool[idx].in_use = 0u;
        m_pool[idx].next = kInvalid;
        m_pool[idx].offset = 0;
        m_pool[idx].length = 0;
    }

    bool carve_node(uint32_t prev, uint32_t cur, uint64_t pad, uint64_t rounded) {
        const uint64_t nodeOff = m_pool[cur].offset;
        const uint64_t nodeLen = m_pool[cur].length;
        const uint32_t nextIdx = m_pool[cur].next;

        if (pad == 0ull && nodeLen == rounded) {
            if (prev == kInvalid) m_head = nextIdx;
            else m_pool[prev].next = nextIdx;
            pool_release(cur);
            return true;
        }
        if (pad == 0ull) {
            m_pool[cur].offset = nodeOff + rounded;
            m_pool[cur].length = nodeLen - rounded;
            return true;
        }
        if (nodeLen == pad + rounded) {
            m_pool[cur].length = pad;
            return true;
        }

        uint32_t tail = pool_take();
        if (tail == kInvalid) {
            if (!grow_pool(m_cap < kMaxCapacity / 2u ? m_cap * 2u : kMaxCapacity)) {
                return false;
            }
            tail = pool_take();
            if (tail == kInvalid) {
                return false;
            }
        }
        m_pool[tail].offset = nodeOff + pad + rounded;
        m_pool[tail].length = nodeLen - pad - rounded;
        m_pool[tail].next = nextIdx;
        m_pool[cur].length = pad;
        m_pool[cur].next = tail;
        return true;
    }

    void recompute_largest_free() {
        uint64_t largest = 0ull;
        for (uint32_t cur = m_head; cur != kInvalid; cur = m_pool[cur].next) {
            if (m_pool[cur].length > largest) {
                largest = m_pool[cur].length;
            }
        }
        __atomic_store_n(&m_largest_free, largest, __ATOMIC_RELAXED);
    }

    uint64_t  m_base         { 0 };
    uint64_t  m_size         { 0 };
    uint64_t  m_bytes_used   { 0 };
    uint64_t  m_largest_free { 0 };
    uint8_t  *m_cpu_base     { nullptr };
    FreeNode *m_pool        { nullptr };
    uint32_t  m_cap         { 0 };
    uint32_t  m_head        { kInvalid };
    uint32_t  m_alloc_count { 0 };
    bool      m_inited      { false };
};

} // namespace amdgpu
