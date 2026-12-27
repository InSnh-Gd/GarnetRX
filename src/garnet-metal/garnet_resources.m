/*
 * garnet_resources.m - Production RDNA4Buffer ObjC ABI shell over core/gm_memory_pool
 * and core/gm_managed_lifecycle.
 * Implements complete VkBuffer creation, memory binding (Shared/Private/Managed/NoCopy/Heap),
 * BDA resolution, managed dual-copy BDA pinning, BAR0 VRAM opt-in for >64 MiB Shared buffers,
 * and linear buffer-backed texture views.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_async_compute.h"
#include "core/gm_nocopy_bounds.h"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <string.h>

static bool gm_mach_vm_recurse_step(void *ctx, uint64_t *in_out_addr,
                                    uint32_t *in_out_depth,
                                    gm_vm_recurse_entry_t *out_entry) {
    const mach_port_t selfTask = *(const mach_port_t *)ctx;
    mach_vm_address_t cur = (mach_vm_address_t)*in_out_addr;
    mach_vm_size_t sz = 0u;
    natural_t depth = (natural_t)*in_out_depth;
    vm_region_submap_short_info_data_64_t info;
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    kern_return_t kr = mach_vm_region_recurse(selfTask, &cur, &sz, &depth,
                                              (vm_region_recurse_info_t)&info, &cnt);
    *in_out_addr = (uint64_t)cur;
    *in_out_depth = (uint32_t)depth;
    if (kr != KERN_SUCCESS || sz == 0u) return false;
    out_entry->addr = (uint64_t)cur;
    out_entry->size = (uint64_t)sz;
    out_entry->readable = ((info.protection & VM_PROT_READ) != 0);
    out_entry->writable = ((info.protection & VM_PROT_WRITE) != 0);
    out_entry->is_submap = (info.is_submap != 0);
    return true;
}

static BOOL gm_host_ptr_is_readonly(const void *ptr, size_t len) {
    if (!ptr || !len) return NO;
    mach_port_t selfTask = mach_task_self();
    return gm_vm_range_is_readonly((uint64_t)(uintptr_t)ptr, len, 16u,
                                   gm_mach_vm_recurse_step, &selfTask) ? YES : NO;
}

static bool gm_mach_vm_region_query(void *ctx, uint64_t query_addr,
                                    gm_vm_region_span_t *out_span) {
    gm_vm_recurse_entry_t leaf;
    if (!gm_vm_resolve_leaf_region(query_addr, 16u, gm_mach_vm_recurse_step, ctx, &leaf)) {
        return false;
    }
    out_span->addr = leaf.addr;
    out_span->size = leaf.size;
    out_span->readable = leaf.readable;
    return true;
}

GARNET_INTERNAL size_t gm_host_ptr_readable_extent(const void *ptr, size_t len) {
    if (!ptr || len == 0u) return 0u;
    mach_port_t selfTask = mach_task_self();
    return gm_vm_readable_extent_walk((uint64_t)(uintptr_t)ptr, len,
                                      gm_mach_vm_region_query, &selfTask);
}

@interface RDNA4Buffer () {
    _Atomic uint32_t _writeGen;
}
@end

static NSHashTable<RDNA4Buffer *> *g_bufReg = nil;
static pthread_mutex_t g_bufRegMu = PTHREAD_MUTEX_INITIALIZER;

static VkBufferUsageFlags gm_metal_buffer_usage_flags(void) {
    VkBufferUsageFlags u =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (RDNA4R.bufferAddress) u |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (RDNA4R.accelStruct) {
        u |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
             VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR;
    }
    return u;
}

static uint32_t gm_collect_buffer_qfis(uint32_t qfis[3]) {
    uint32_t n = 0u;
    qfis[n++] = RDNA4R.qfi;
    if (RDNA4R.asyncComputeOn && RDNA4R.computeQfi != RDNA4R.qfi) {
        qfis[n++] = RDNA4R.computeQfi;
    }
    if (RDNA4R.coreDev.async_transfer_on) {
        uint32_t xq = RDNA4R.coreDev.transfer_qfi;
        BOOL seen = NO;
        for (uint32_t i = 0u; i < n; ++i) {
            if (qfis[i] == xq) { seen = YES; break; }
        }
        if (!seen) qfis[n++] = xq;
    }
    return n;
}

#define RDNA4_AZERO_MAX_INFLIGHT 64u
typedef struct {
    VkCommandBuffer cmd;
    VkBuffer        buf;
    VkFence         fence;
    uint64_t        serial;
    uint64_t        azeroSeq;
} RDNA4AsyncZeroSlot;

static pthread_mutex_t    g_azeroMu = PTHREAD_MUTEX_INITIALIZER;
static VkCommandPool      g_azeroPool = VK_NULL_HANDLE;
static VkSemaphore        g_azeroSem = VK_NULL_HANDLE; /* guarded by g_azeroMu on lazy init */
static uint32_t           g_azeroKhandle = 0u;         /* exported kernel timeline handle */
static bool               g_azeroSemTried = false;
static RDNA4AsyncZeroSlot g_azeroSlots[RDNA4_AZERO_MAX_INFLIGHT];
static uint32_t           g_azeroCount = 0u;
static _Atomic uint32_t   g_azeroPending = 0u;
static _Atomic uintptr_t  g_azeroSemAtomic = 0u;       /* lockless read after publish */
static _Atomic uint32_t   g_azeroKhandleAtomic = 0u;
static _Atomic uint64_t   g_azeroSubmittedSeq = 0ull;  /* updated under g_azeroMu ONLY on VK_SUCCESS */
static _Atomic uint64_t   g_azeroCompletedSeq = 0ull;  /* advanced on fence reap / HW counter probe */
static _Atomic uint64_t   g_privFillAlign = 0ull;

static void rdna4_azero_advance_completed(uint64_t val) {
    uint64_t prev = atomic_load_explicit(&g_azeroCompletedSeq, memory_order_relaxed);
    while (val > prev &&
           !atomic_compare_exchange_weak_explicit(&g_azeroCompletedSeq, &prev, val,
                                                   memory_order_release, memory_order_relaxed)) {}
}

GARNET_INTERNAL uint64_t rdna4_private_fill_align(void) {
    uint64_t cached = atomic_load_explicit(&g_privFillAlign, memory_order_acquire);
    if (cached != 0ull) return cached;

    uint64_t align = 16ull;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE &&
        vk->create_buffer && vk->get_buffer_memory_requirements && vk->destroy_buffer) {
        const VkBufferCreateInfo info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = 16ull,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        };
        VkBuffer probe = VK_NULL_HANDLE;
        if (vk->create_buffer(RDNA4R.dev, &info, NULL, &probe) == VK_SUCCESS) {
            VkMemoryRequirements req;
            vk->get_buffer_memory_requirements(RDNA4R.dev, probe, &req);
            vk->destroy_buffer(RDNA4R.dev, probe, NULL);
            if (req.alignment > align && gm_is_pow2_u64((uint64_t)req.alignment))
                align = (uint64_t)req.alignment;
            if (req.size > align && gm_is_pow2_u64((uint64_t)req.size))
                align = (uint64_t)req.size;
        }
    }
    atomic_store_explicit(&g_privFillAlign, align, memory_order_release);
    return align;
}

static BOOL rdna4_azero_reap_locked(BOOL waitAll, BOOL waitOne, VkResult *faultOut) {
    if (faultOut) *faultOut = VK_SUCCESS;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE || !vk->wait_for_fences) return NO;

    /* Share one cumulative deadline across all queued slots so WindowServer drain
     * never multiplies per-slot waits under g_azeroMu. */
    const uint64_t deadlineNs = (waitAll || waitOne)
        ? (rdna4_now() + gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false))
        : 0ull;

    BOOL reaped = NO;
    while (g_azeroCount > 0u) {
        RDNA4AsyncZeroSlot slot = g_azeroSlots[0];
        const BOOL shouldWait = waitAll || (waitOne && !reaped);
        const uint64_t timeout = shouldWait
            ? gm_deadline_remaining_ns(rdna4_now(), deadlineNs)
            : 0ull;
        VkResult wr = vk->wait_for_fences(RDNA4R.dev, 1u, &slot.fence, VK_TRUE, timeout);
        if (wr == VK_TIMEOUT) {
            if (!shouldWait) break;
            /* Keep slot queued so a later poll/drain reaps its fence and completes slot.serial. */
            if (faultOut) *faultOut = wr;
            return NO;
        }

        if (g_azeroCount > 1u) {
            memmove(&g_azeroSlots[0], &g_azeroSlots[1],
                    (g_azeroCount - 1u) * sizeof(g_azeroSlots[0]));
        }
        g_azeroCount--;
        atomic_store_explicit(&g_azeroPending, g_azeroCount, memory_order_release);

        if (wr == VK_SUCCESS) {
            if (slot.buf != VK_NULL_HANDLE && vk->destroy_buffer)
                vk->destroy_buffer(RDNA4R.dev, slot.buf, NULL);
            if (slot.cmd != VK_NULL_HANDLE && g_azeroPool != VK_NULL_HANDLE && vk->free_command_buffers)
                vk->free_command_buffers(RDNA4R.dev, g_azeroPool, 1u, &slot.cmd);
            if (slot.fence != VK_NULL_HANDLE)
                rdna4_fence_give(slot.fence);
            if (slot.serial != 0ull)
                gm_memory_pool_complete_serial(&RDNA4P.core, slot.serial);
            if (slot.azeroSeq != 0ull)
                rdna4_azero_advance_completed(slot.azeroSeq);
            reaped = YES;
        } else {
            /* Device lost / hard error: leak handles rather than risking GPU UAF. */
            if (faultOut) *faultOut = wr;
            return NO;
        }
    }
    return YES;
}

GARNET_INTERNAL void rdna4_mem_zero_poll(void) {
    if (atomic_load_explicit(&g_azeroPending, memory_order_acquire) == 0u) return;
    VkResult fault = VK_SUCCESS;
    pthread_mutex_lock(&g_azeroMu);
    (void)rdna4_azero_reap_locked(NO, NO, &fault);
    pthread_mutex_unlock(&g_azeroMu);
    if (fault == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, fault);
}

GARNET_INTERNAL void rdna4_mem_zero_drain(void) {
    if (atomic_load_explicit(&g_azeroPending, memory_order_acquire) == 0u) return;
    VkResult fault = VK_SUCCESS;
    pthread_mutex_lock(&g_azeroMu);
    (void)rdna4_azero_reap_locked(YES, NO, &fault);
    pthread_mutex_unlock(&g_azeroMu);
    if (fault == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, fault);
}

GARNET_INTERNAL BOOL rdna4_mem_zero_get_gpu_wait(VkSemaphore *outSem,
                                                 uint64_t *outVal,
                                                 uint32_t *outKhandle,
                                                 BOOL *needCpuDrainOut) {
    if (outSem) *outSem = VK_NULL_HANDLE;
    if (outVal) *outVal = 0ull;
    if (outKhandle) *outKhandle = 0u;
    if (needCpuDrainOut) *needCpuDrainOut = NO;

    VkSemaphore sem = (VkSemaphore)atomic_load_explicit(&g_azeroSemAtomic, memory_order_acquire);
    uint32_t kh = atomic_load_explicit(&g_azeroKhandleAtomic, memory_order_acquire);
    if (sem == VK_NULL_HANDLE || kh == 0u) {
        if (atomic_load_explicit(&g_azeroPending, memory_order_acquire) != 0u) {
            if (needCpuDrainOut) *needCpuDrainOut = YES;
        }
        return NO;
    }

    uint64_t sub = atomic_load_explicit(&g_azeroSubmittedSeq, memory_order_acquire);
    uint64_t done = atomic_load_explicit(&g_azeroCompletedSeq, memory_order_acquire);
    if (sub <= done) return NO;

    if (RDNA4R.ok && RDNA4R.coreDev.vk.get_semaphore_counter_value) {
        uint64_t hwVal = 0ull;
        if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, sem, &hwVal) == VK_SUCCESS &&
            hwVal >= sub) {
            rdna4_azero_advance_completed(hwVal);
            return NO;
        }
    }

    if (outSem) *outSem = sem;
    if (outVal) *outVal = sub;
    if (outKhandle) *outKhandle = kh;
    return YES;
}

GARNET_INTERNAL VkResult rdna4_mem_alloc(uint32_t memType, VkMemoryRequirements mr,
                                         BOOL hostMap, BOOL dedicated,
                                         VkBuffer dedBuf, VkImage dedImg,
                                         RDNA4Mem *out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    rdna4_mem_zero_poll();
    memset(out, 0, sizeof(*out));
    gm_mem_alloc_t a;
    memset(&a, 0, sizeof(a));
    VkResult r = VK_SUCCESS;
    if (dedicated && (dedBuf != VK_NULL_HANDLE || dedImg != VK_NULL_HANDLE) &&
        RDNA4R.ok && RDNA4R.coreDev.vk.allocate_memory) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        VkMemoryDedicatedAllocateInfo dai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
            .image = dedImg,
            .buffer = dedBuf,
        };
        VkMemoryAllocateFlagsInfo afi = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .pNext = &dai,
            .flags = RDNA4R.bufferAddress ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
        };
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = afi.flags ? (const void *)&afi : (const void *)&dai,
            .allocationSize = mr.size,
            .memoryTypeIndex = memType,
        };
        const bool isDevLocal = (memType < RDNA4R.mp.memoryTypeCount) &&
                                ((RDNA4R.mp.memoryTypes[memType].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u);
        VkDeviceMemory mem = VK_NULL_HANDLE;
        r = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
        if (r != VK_SUCCESS) {
            if (gm_memory_pool_oom_reclaim_ready(&RDNA4P.core, memType, isDevLocal)) {
                r = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
            }
            if (r != VK_SUCCESS && gm_memory_pool_oom_wait_idle(&RDNA4P.core, memType, isDevLocal)) {
                r = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
            }
        }
        if (r == VK_SUCCESS) {
            void *mapped = NULL;
            if (hostMap && vk->map_memory) {
                if (vk->map_memory(RDNA4R.dev, mem, 0u, mr.size, 0u, &mapped) != VK_SUCCESS)
                    mapped = NULL;
            }
            if (isDevLocal) gm_memory_pool_account_vram(&RDNA4P.core, (int64_t)mr.size);
            gm_memory_pool_account_logical(&RDNA4P.core, (int64_t)mr.size);
            a.mem = mem;
            a.offset = 0u;
            a.size = mr.size;
            a.mem_type = memType;
            a.is_device_local = isDevLocal;
            a.is_host_imported = true; /* Prevent generic pool recycling of a dedicated VkDeviceMemory. */
            a.pooled = false;
            a.mapped = mapped;
        }
    } else {
        uint64_t allocSize = (uint64_t)mr.size;
        uint64_t allocAlign = (uint64_t)(mr.alignment ? mr.alignment : 1u);
        if (!hostMap) {
            /* Pad Private spans to TRANSFER_DST buffer alignment so D32S8/unaligned images can always be zero-filled on reuse. */
            const uint64_t fillAlign = rdna4_private_fill_align();
            allocSize = gm_align_up_u64(allocSize, fillAlign);
            if (allocSize == 0ull) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            if (allocAlign < fillAlign) allocAlign = fillAlign;
        }
        bool allowSuballoc = (!dedicated && allocSize <= (hostMap ? GM_POOL_SUBALLOC_MAX_BYTES
                                                                  : GM_POOL_PRIVATE_SUBALLOC_MAX_BYTES));
        r = gm_memory_pool_alloc(&RDNA4P.core, memType, allocSize, allocAlign,
                                 hostMap ? true : false, false, allowSuballoc, &a);
    }
    if (r != VK_SUCCESS) {
        RDNA4LOG_WARN("rdna4_mem_alloc failed: r=%d mt=%u size=%llu hostMap=%d ded=%d vram=%llu nret=%zu backlog=%llu nrec=%zu nslabs=%zu sub=%llu comp=%llu",
                      (int)r, memType, (unsigned long long)mr.size, hostMap ? 1 : 0, dedicated ? 1 : 0,
                      (unsigned long long)atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_relaxed),
                      RDNA4P.core.nretired, (unsigned long long)RDNA4P.core.retire_backlog_bytes,
                      RDNA4P.core.nrecycled, RDNA4P.core.nslabs,
                      (unsigned long long)atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_relaxed),
                      (unsigned long long)atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_relaxed));
        return r;
    }
    out->mem = a.mem;
    out->off = a.offset;
    out->size = a.size;
    out->mt = a.mem_type;
    out->devLocal = a.is_device_local ? YES : NO;
    out->pooled = a.pooled ? YES : NO;
    out->map = a.mapped;
    out->core = a;
    atomic_store_explicit(&rdna4_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.alloc_total, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&rdna4_vram_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                          memory_order_release);
    return VK_SUCCESS;
}

GARNET_INTERNAL void rdna4_mem_free(RDNA4Mem *m) {
    if (!m || m->mem == VK_NULL_HANDLE) return;
    rdna4_mem_zero_poll();
    gm_mem_alloc_t a = m->core;
    if (a.mem == VK_NULL_HANDLE) {
        a.mem = m->mem;
        a.offset = m->off;
        a.size = m->size;
        a.mem_type = m->mt;
        a.is_device_local = m->devLocal ? true : false;
        a.pooled = m->pooled ? true : false;
        a.mapped = m->map;
    }
    uint64_t ser = gm_memory_pool_retire_serial(&RDNA4P.core);
    gm_memory_pool_free(&RDNA4P.core, &a, ser);
    memset(m, 0, sizeof(*m));
    atomic_store_explicit(&rdna4_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.alloc_total, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&rdna4_vram_alloc_total,
                          atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                          memory_order_release);
}

static BOOL rdna4_mem_zero_reused_gpu(RDNA4Mem *m) {
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE || gm_vk_is_quarantined(&RDNA4R.coreDev))
        return NO;

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->cmd_fill_buffer || !vk->create_buffer || !vk->get_buffer_memory_requirements ||
        !vk->bind_buffer_memory || !vk->destroy_buffer || !vk->create_command_pool ||
        !vk->allocate_command_buffers || !vk->begin_command_buffer || !vk->end_command_buffer ||
        !vk->queue_submit || !vk->wait_for_fences || !vk->free_command_buffers)
        return NO;

    const VkBufferCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = m->size,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    if (vk->create_buffer(RDNA4R.dev, &info, NULL, &buffer) != VK_SUCCESS) return NO;
    VkMemoryRequirements req;
    vk->get_buffer_memory_requirements(RDNA4R.dev, buffer, &req);
    if (!(req.memoryTypeBits & (1u << m->mt)) || req.size > m->size ||
        (req.alignment != 0ull && (m->off % req.alignment) != 0ull) || (m->size % 4u) != 0u ||
        vk->bind_buffer_memory(RDNA4R.dev, buffer, m->mem, m->off) != VK_SUCCESS) {
        vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
        return NO;
    }

    VkResult fault = VK_SUCCESS;
    VkResult sr = VK_SUCCESS;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    pthread_mutex_lock(&g_azeroMu);
    if (g_azeroPool == VK_NULL_HANDLE && vk->create_command_pool) {
        const VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = RDNA4R.qfi,
        };
        if (vk->create_command_pool(RDNA4R.dev, &pci, NULL, &g_azeroPool) != VK_SUCCESS) {
            pthread_mutex_unlock(&g_azeroMu);
            vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
            return NO;
        }
    }
    if (!g_azeroSemTried) {
        g_azeroSemTried = true;
        if (RDNA4R.coreDev.feats.timeline_semaphore &&
            vk->create_semaphore && vk->radv_export_timeline_syncobj_v1) {
            VkSemaphoreTypeCreateInfo tci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
                .initialValue = 0ull,
            };
            VkSemaphoreCreateInfo sci = {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                .pNext = &tci,
            };
            VkSemaphore sem = VK_NULL_HANDLE;
            if (vk->create_semaphore(RDNA4R.dev, &sci, NULL, &sem) == VK_SUCCESS &&
                sem != VK_NULL_HANDLE) {
                uint32_t kh = 0u;
                if (vk->radv_export_timeline_syncobj_v1(RDNA4R.dev, sem, &kh) == 0 && kh != 0u) {
                    g_azeroSem = sem;
                    g_azeroKhandle = kh;
                    atomic_store_explicit(&g_azeroKhandleAtomic, kh, memory_order_release);
                    atomic_store_explicit(&g_azeroSemAtomic, (uintptr_t)sem, memory_order_release);
                } else if (vk->destroy_semaphore) {
                    vk->destroy_semaphore(RDNA4R.dev, sem, NULL);
                }
            }
        }
    }

    (void)rdna4_azero_reap_locked(NO, NO, &fault);
    if (fault == VK_SUCCESS && g_azeroCount >= RDNA4_AZERO_MAX_INFLIGHT) {
        if (!rdna4_azero_reap_locked(NO, YES, &fault)) {
            pthread_mutex_unlock(&g_azeroMu);
            vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
            if (fault == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, fault);
            return NO;
        }
    }
    if (fault != VK_SUCCESS) {
        pthread_mutex_unlock(&g_azeroMu);
        vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
        if (fault == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, fault);
        return NO;
    }

    const VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g_azeroPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    const VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vk->allocate_command_buffers(RDNA4R.dev, &ai, &cmd) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_azeroMu);
        vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
        return NO;
    }
    if (vk->begin_command_buffer(cmd, &bi) != VK_SUCCESS) {
        vk->free_command_buffers(RDNA4R.dev, g_azeroPool, 1u, &cmd);
        pthread_mutex_unlock(&g_azeroMu);
        vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
        return NO;
    }
    vk->cmd_fill_buffer(cmd, buffer, 0, VK_WHOLE_SIZE, 0);
    rdna4_full_barrier(cmd);
    sr = vk->end_command_buffer(cmd);
    if (sr == VK_SUCCESS) sr = rdna4_fence_take(&fence);

    uint64_t ser = 0ull;
    uint64_t nextVal = 0ull;
    if (sr == VK_SUCCESS) {
        VkTimelineSemaphoreSubmitInfo tsi = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        };
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1u,
            .pCommandBuffers = &cmd,
        };
        if (g_azeroSem != VK_NULL_HANDLE) {
            nextVal = atomic_load_explicit(&g_azeroSubmittedSeq, memory_order_relaxed) + 1ull;
            tsi.signalSemaphoreValueCount = 1u;
            tsi.pSignalSemaphoreValues = &nextVal;
            si.pNext = &tsi;
            si.signalSemaphoreCount = 1u;
            si.pSignalSemaphores = &g_azeroSem;
        }
        rdna4_qlock();
        ser = gm_memory_pool_next_serial(&RDNA4P.core);
        sr = vk->queue_submit(RDNA4R.q, 1u, &si, fence);
        rdna4_qunlock();
    }
    if (sr == VK_SUCCESS) {
        g_azeroSlots[g_azeroCount++] = (RDNA4AsyncZeroSlot){
            .cmd = cmd,
            .buf = buffer,
            .fence = fence,
            .serial = ser,
            .azeroSeq = nextVal,
        };
        if (nextVal != 0ull) {
            atomic_store_explicit(&g_azeroSubmittedSeq, nextVal, memory_order_release);
        }
        atomic_store_explicit(&g_azeroPending, g_azeroCount, memory_order_release);
        pthread_mutex_unlock(&g_azeroMu);
        return YES;
    }

    if (ser != 0ull) gm_memory_pool_complete_serial(&RDNA4P.core, ser);
    if (fence != VK_NULL_HANDLE) rdna4_fence_give(fence);
    vk->free_command_buffers(RDNA4R.dev, g_azeroPool, 1u, &cmd);
    pthread_mutex_unlock(&g_azeroMu);
    vk->destroy_buffer(RDNA4R.dev, buffer, NULL);
    if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, sr);
    return NO;
}

GARNET_INTERNAL BOOL rdna4_mem_zero_reused_ex(RDNA4Mem *m, BOOL preferGpu, BOOL *outUsedGpu) {
    if (outUsedGpu) *outUsedGpu = NO;
    if (!m->core.reused) return YES;
    /* Large BAR0 WC textures (> 256 KiB) stall CPU threads under bzero_sse_np; prefer
     * async GPU vkCmdFillBuffer and fall back to CPU memset only if GPU fill cannot run. */
    if (preferGpu && m->devLocal && m->size > (256u * 1024u)) {
        if (rdna4_mem_zero_reused_gpu(m)) {
            if (outUsedGpu) *outUsedGpu = YES;
            return YES;
        }
    }
    if (m->map) {
        memset(m->map, 0, (size_t)m->size);
        if (m->devLocal) {
            gm_bar0_wc_flush_after_memset(&RDNA4R.coreDev, m->map, (size_t)m->size);
        }
        return YES;
    }
    if (rdna4_mem_zero_reused_gpu(m)) {
        if (outUsedGpu) *outUsedGpu = YES;
        return YES;
    }
    return NO;
}

GARNET_INTERNAL BOOL rdna4_mem_zero_reused(RDNA4Mem *m) {
    return rdna4_mem_zero_reused_ex(m, NO, NULL);
}

static void gm_buf_reg_add(RDNA4Buffer *b) {
    if (!b) return;
    pthread_mutex_lock(&g_bufRegMu);
    if (!g_bufReg) g_bufReg = [NSHashTable weakObjectsHashTable];
    [g_bufReg addObject:b];
    pthread_mutex_unlock(&g_bufRegMu);
}

static void gm_buf_reg_remove(RDNA4Buffer *b) {
    if (!b) return;
    pthread_mutex_lock(&g_bufRegMu);
    [g_bufReg removeObject:b];
    pthread_mutex_unlock(&g_bufRegMu);
}

GARNET_INTERNAL void rdna4_buf_reg_add(RDNA4Buffer *b) { gm_buf_reg_add(b); }
GARNET_INTERNAL void rdna4_buf_reg_remove(RDNA4Buffer *b) { gm_buf_reg_remove(b); }

GARNET_INTERNAL RDNA4Buffer *rdna4_mtl4_lookup_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff) {
    if (!gpuAddr) return nil;
    RDNA4Buffer *found = nil;
    pthread_mutex_lock(&g_bufRegMu);
    for (RDNA4Buffer *b in g_bufReg) {
        if (!b) continue;
        const uint64_t va = [b rdna4InternalGpuAddress];
        if (!va) continue;
        if (dev && b->_dev && b->_dev != dev) continue;
        if (gpuAddr >= va && gpuAddr <= va + b->_len) {
            uint64_t off = gpuAddr - va;
            if (reqBytes > b->_len || off > b->_len - reqBytes) continue;
            found = b;
            if (outOff) *outOff = (VkDeviceSize)off;
            break;
        }
    }
    pthread_mutex_unlock(&g_bufRegMu);
    return found;
}

GARNET_INTERNAL id rdna4_mtl4_indirect_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff) {
    return rdna4_mtl4_lookup_buffer(dev, gpuAddr, reqBytes, outOff);
}

@implementation RDNA4Buffer

+ (void)load {
    const char *n[] = { "MTLBuffer", "MTLBufferSPI", "MTLResource", "MTLResourceSPI", "MTLAllocation" };
    rdna4_add_protocols(self, n, sizeof(n) / sizeof(n[0]), "RDNA4Buffer");
}

- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                         error:(NSError **)err {
    self = [self initWithDevice:dev length:len options:opts bytes:NULL noCopy:NO readOnly:NO heap:nil];
    if (!self && err) *err = rdna4_err(20, @"failed to allocate RDNA4Buffer");
    return self;
}

- (instancetype)initWithDevice:(id)dev bytesNoCopy:(void *)ptr length:(NSUInteger)len
                       options:(MTLResourceOptions)opts
                   deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
                         error:(NSError **)err {
    if (!ptr || !len) {
        if (err) *err = rdna4_err(21, @"newBufferWithBytesNoCopy requires non-null pointer and non-zero length");
        return nil;
    }
    self = [self initWithDevice:dev length:len options:opts bytes:ptr noCopy:YES readOnly:NO heap:nil];
    if (!self) {
        if (err) *err = rdna4_err(21, @"failed to create NoCopy RDNA4Buffer");
        return nil;
    }
    if (deallocator) _deallocator = [deallocator copy];
    return self;
}

- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                          heap:(RDNA4Heap *)heap offset:(NSUInteger)offset error:(NSError **)err {
    self = [self initWithDevice:dev length:len options:opts heap:heap placementOffset:offset];
    if (!self && err) *err = rdna4_err(22, @"failed to create placement heap RDNA4Buffer");
    return self;
}

- (instancetype)initWithDevice:(id)dev bytesRingChunk:(const gm_bytes_chunk_t *)chunk {
    if (!chunk || chunk->vk_buf == VK_NULL_HANDLE) return nil;
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _len = (NSUInteger)chunk->size;
    _sm = MTLStorageModeShared;
    _cm = MTLCPUCacheModeDefaultCache;
    _hz = MTLHazardTrackingModeUntracked;
    _opts = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
    _noacct = YES;
    _isRingChunk = YES;
    _buf = chunk->vk_buf;
    _vkbuf = chunk->vk_buf;
    _va = chunk->gpu_va;
    _gpuAddress = chunk->gpu_va;
    _ptr = chunk->mapped;
    _resUid = rdna4_resource_uid(NULL);
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    return self;
}

- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                         bytes:(const void *)bytes noCopy:(BOOL)noCopy readOnly:(BOOL)ro
                          heap:(RDNA4Heap *)heap {
    self = [super init];
    if (!self) return nil;
    if (heap && len == 0u) return nil;
    _dev = dev;
    _len = len;
    _sm = (opts >> 4) & 0xfu;
    _cm = opts & 0xfu;
    _hz = (opts >> 8) & 0x3u;
    _opts = opts;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid(NULL);
    _hostReadOnly = ro;
    _origHostPtr = noCopy ? (void *)bytes : NULL;
    _isImported = NO;
    _purgeState = GM_PURGEABLE_NON_VOLATILE;

    const VkDeviceSize vkLen = (VkDeviceSize)(len ? len : 16u);
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_buffer) return nil;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    if (!heap && !noCopy && _sm == MTLStorageModeManaged) {
        if (gm_managed_buf_create(&RDNA4R.managedMgr, (uint64_t)vkLen,
                                  (bytes != NULL && len > 0), bytes, &_managed) != VK_SUCCESS) {
            return nil;
        }
        _hasManaged = YES;
        _buf = _managed.active_buf;
        _ptr = _managed.contents;
        _va = _managed.active_va;
        gm_buf_reg_add(self);
        return self;
    }

    gm_nocopy_bounds_t noCopyBounds = gm_nocopy_bounds_plan((size_t)len, (size_t)len, false);
    BOOL effectiveRo = ro;
    const BOOL trustedIosLock = ((_opts & RDNA4_OPT_TRUSTED_IOSURFACE_LOCK) != 0u);
    if (noCopy && bytes != NULL && len > 0u) {
        if (!gm_nocopy_should_probe_vm_region(trustedIosLock ? true : false)) {
            /* Internal initGarnetStandinWithDevice already locked the IOSurface and validated
             * [lockedSurfBase, lockedSurfBase + allocSz) via gm_ios_standin_locked_import_ok.
             * Avoid mach_vm_region_recurse quirks on macOS 26.7.3 while untrusted public
             * newBufferWithBytesNoCopy: callers strip RDNA4_OPT_INTERNAL_MASK and remain
             * strictly fail-closed via gm_host_ptr_readable_extent below. */
            noCopyBounds = gm_nocopy_bounds_plan_trusted_iosurface((size_t)len, !effectiveRo);
        } else {
            const size_t readable = gm_host_ptr_readable_extent(bytes, (size_t)len);
            if (!effectiveRo && readable > 0u && gm_host_ptr_is_readonly(bytes, readable)) {
                effectiveRo = YES;
                _hostReadOnly = YES;
            }
            noCopyBounds = gm_nocopy_bounds_plan((size_t)len, readable, !effectiveRo);
            if (noCopyBounds.fail_closed) {
                RDNA4LOG_DIAG_RL("buf-init: nocopy bounds fail-closed len=%lu readable=%zu ro=%d sm=%lu",
                                 (unsigned long)len, readable, effectiveRo ? 1 : 0, (unsigned long)_sm);
                return nil;
            }
        }
    }

    VkExternalMemoryBufferCreateInfo extBufCi = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const uint64_t hostAlign = 4096ull;
    uint64_t hostBaseAddr = 0ull, hostSpan = 0ull, hostDelta = 0ull;
    BOOL hostRangeOk = NO;
    if (noCopy && noCopyBounds.allow_host_import && bytes != NULL &&
        RDNA4R.coreDev.feats.external_memory_host &&
        vk->get_mem_host_ptr_props != NULL) {
        const uint64_t pAddr = (uint64_t)(uintptr_t)bytes;
        hostBaseAddr = pAddr & ~(hostAlign - 1ull);
        hostDelta = pAddr - hostBaseAddr;
        if (hostDelta <= UINT64_MAX - (uint64_t)vkLen) {
            const uint64_t rawEnd = hostDelta + (uint64_t)vkLen;
            if (rawEnd <= UINT64_MAX - (hostAlign - 1ull)) {
                hostSpan = (rawEnd + (hostAlign - 1ull)) & ~(hostAlign - 1ull);
                hostRangeOk = (hostSpan > 0ull) ? YES : NO;
            }
        }
    }
    BOOL wantHostImport = hostRangeOk;
    const BOOL createdWithExt = wantHostImport;

    uint32_t qfis[3];
    const uint32_t nQfis = gm_collect_buffer_qfis(qfis);
    const BOOL concurrentQ = (nQfis > 1u);

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = wantHostImport ? &extBufCi : NULL,
        .size = wantHostImport ? (VkDeviceSize)hostSpan : vkLen,
        .usage = gm_metal_buffer_usage_flags(),
        .sharingMode = concurrentQ ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrentQ ? nQfis : 0u,
        .pQueueFamilyIndices = concurrentQ ? qfis : NULL,
    };
    if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &_buf) != VK_SUCCESS) {
        return nil;
    }

    VkMemoryRequirements mr;
    BOOL prefersDed = NO, requiresDed = NO;
    rdna4_requirements2(_buf, VK_NULL_HANDLE, &mr, &prefersDed, &requiresDed, NO);

    if (heap) {
        /* Sub-allocate from heap backing memory (Private -> VRAM, Shared -> cached GTT). */
        if (![heap rdna4EnsureBackingReady]) {
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        uint64_t off = 0, aid = 0;
        uint64_t align = (uint64_t)(mr.alignment ? mr.alignment : 256u);
        pthread_mutex_lock(&heap->_allocMu);
        bool allocOk = (heap->_backing.mem != VK_NULL_HANDLE) &&
                       gm_heap_alloc_ext(&heap->_alloc, (uint64_t)vkLen, (uint64_t)mr.size,
                                         align, &off, &aid);
        pthread_mutex_unlock(&heap->_allocMu);
        if (!allocOk) {
            /* Reap completed deferred span frees before failing heap sub-allocation. */
            gm_memory_pool_reap(&RDNA4P.core,
                                atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                                rdna4_now());
            pthread_mutex_lock(&heap->_allocMu);
            allocOk = (heap->_backing.mem != VK_NULL_HANDLE) &&
                      gm_heap_alloc_ext(&heap->_alloc, (uint64_t)vkLen, (uint64_t)mr.size,
                                        align, &off, &aid);
            pthread_mutex_unlock(&heap->_allocMu);
        }
        if (!allocOk) {
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        if (vk->bind_buffer_memory(RDNA4R.dev, _buf, heap->_backing.mem, (VkDeviceSize)off) != VK_SUCCESS) {
            pthread_mutex_lock(&heap->_allocMu);
            gm_heap_alloc_free(&heap->_alloc, aid);
            pthread_mutex_unlock(&heap->_allocMu);
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        _heapOff = (NSUInteger)off;
        _hpOff = (NSUInteger)off;
        _hpSize = (NSUInteger)mr.size;
        _heapAllocId = aid;
        _ptr = heap->_backing.map ? ((uint8_t *)heap->_backing.map + off) : NULL;
        [heap rdna4TrackResource:self];
    } else if (wantHostImport) {
        void *hostBase = (void *)(uintptr_t)hostBaseAddr;
        VkMemoryHostPointerPropertiesEXT hp = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
        };
        if (mr.size <= hostSpan &&
            vk->get_mem_host_ptr_props(RDNA4R.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                       hostBase, &hp) == VK_SUCCESS) {
            int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits & hp.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                         VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
            if (mt >= 0) {
                VkImportMemoryHostPointerInfoEXT imp = {
                    .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                    .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                    .pHostPointer = hostBase,
                };
                VkMemoryAllocateFlagsInfo afi = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                    .pNext = &imp,
                    .flags = RDNA4R.bufferAddress ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
                };
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .pNext = &afi,
                    .allocationSize = (VkDeviceSize)hostSpan,
                    .memoryTypeIndex = (uint32_t)mt,
                };
                VkResult impR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &_mem.mem);
                if (impR != VK_SUCCESS) {
                    const bool impDevLocal = ((uint32_t)mt < RDNA4R.mp.memoryTypeCount) &&
                                             ((RDNA4R.mp.memoryTypes[(uint32_t)mt].propertyFlags &
                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u);
                    if (gm_memory_pool_oom_reclaim_ready(&RDNA4P.core, (uint32_t)mt, impDevLocal)) {
                        impR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &_mem.mem);
                    }
                    if (impR != VK_SUCCESS && gm_memory_pool_oom_wait_idle(&RDNA4P.core, (uint32_t)mt, impDevLocal)) {
                        impR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &_mem.mem);
                    }
                }
                if (impR == VK_SUCCESS &&
                    vk->bind_buffer_memory(RDNA4R.dev, _buf, _mem.mem, 0u) == VK_SUCCESS) {
                    _mem.size = mai.allocationSize;
                    _mem.mt = (uint32_t)mt;
                    _mem.map = hostBase;
                    _mem.hostImported = YES;
                    _vkoff = (VkDeviceSize)hostDelta;
                    _ptr = (void *)bytes;
                    _isImported = YES;
                    if (!_hostReadOnly && !trustedIosLock && gm_host_ptr_is_readonly(hostBase, (size_t)hostSpan)) {
                        _hostReadOnly = YES;
                    }
                } else {
                    RDNA4LOG_DIAG_RL("buf-init: host-import alloc/bind failed vk=%d len=%lu span=%llu mt=%d ro=%d sm=%lu",
                                     (int)impR, (unsigned long)len, (unsigned long long)hostSpan,
                                     mt, effectiveRo ? 1 : 0, (unsigned long)_sm);
                    if (_mem.mem != VK_NULL_HANDLE) vk->free_memory(RDNA4R.dev, _mem.mem, NULL);
                    _mem.mem = VK_NULL_HANDLE;
                    wantHostImport = NO;
                }
            } else {
                RDNA4LOG_DIAG_RL("buf-init: host-import no compatible memtype len=%lu bits=0x%x hpBits=0x%x ro=%d sm=%lu",
                                 (unsigned long)len, mr.memoryTypeBits, hp.memoryTypeBits,
                                 effectiveRo ? 1 : 0, (unsigned long)_sm);
                wantHostImport = NO;
            }
        } else {
            RDNA4LOG_DIAG_RL("buf-init: host-import props/size rejected len=%lu mr=%llu span=%llu ro=%d sm=%lu",
                             (unsigned long)len, (unsigned long long)mr.size, (unsigned long long)hostSpan,
                             effectiveRo ? 1 : 0, (unsigned long)_sm);
            wantHostImport = NO;
        }
    }

    if (!heap && !wantHostImport) {
        if (noCopy && !effectiveRo) {
            /* Writable NoCopy buffer MUST alias caller memory; fail closed instead of dropping writeback. */
            RDNA4LOG_DIAG_RL("buf-init: writable nocopy host-import failed; returning nil len=%lu sm=%lu",
                             (unsigned long)len, (unsigned long)_sm);
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        if (createdWithExt) {
            /* Recreate VkBuffer without VkExternalMemoryBufferCreateInfo before binding pooled memory. */
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            bci.pNext = NULL;
            bci.size = vkLen;
            if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &_buf) != VK_SUCCESS) {
                return nil;
            }
            rdna4_requirements2(_buf, VK_NULL_HANDLE, &mr, &prefersDed, &requiresDed, NO);
        }
        if (_sm == MTLStorageModePrivate) {
            int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
            if (mt < 0) mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt < 0 ||
                rdna4_mem_alloc((uint32_t)mt, mr, NO, requiresDed, _buf, VK_NULL_HANDLE, &_mem) != VK_SUCCESS ||
                (!bytes && !(_opts & RDNA4_OPT_NOZERO) && !rdna4_mem_zero_reused(&_mem))) {
                rdna4_mem_free(&_mem);
                vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
                _buf = VK_NULL_HANDLE;
                return nil;
            }
        } else {
            /* Full-BAR tiered auto placement: non-WS >= 64 KiB Shared compute weight buffers
             * prefer BAR0 VRAM with GTT fallback when GARNET_MLX_VRAM_RESIDENCY is active
             * (default-ON, GARNET_MLX_VRAM_RESIDENCY=0 restores baseline GTT threshold);
             * RDNA4_OPT_GTT_ONLY stays strictly in host-cached GTT (never WC BAR0);
             * RDNA4_OPT_HOST_CACHED and read-only Managed NoCopy fallbacks prefer HOST_CACHED GTT
             * first and spill to Full-BAR VRAM only on GTT OOM unless GARNET_SHARED_VRAM=0 is set. */
            static bool s_mlxVramRes = true;
            static dispatch_once_t s_mlxVramOnce;
            dispatch_once(&s_mlxVramOnce, ^{
                s_mlxVramRes = gm_mlx_vram_residency_env_enabled(garnet_getenv("GARNET_MLX_VRAM_RESIDENCY"));
            });
            gm_mem_alloc_t a;
            bool fellBack = false;
            bool wantZero = (bytes == NULL) && !(_opts & RDNA4_OPT_NOZERO);
            gm_shared_vram_mode_t svMode = gm_buffer_select_shared_vram_mode(
                RDNA4R.coreDev.bar.shared_vram_mode,
                (uint32_t)_sm,
                (_opts & RDNA4_OPT_HOST_CACHED) != 0u,
                (_opts & RDNA4_OPT_GTT_ONLY) != 0u,
                (noCopy && effectiveRo) ? true : false);
            bool allowMlxRes = s_mlxVramRes &&
                               svMode != GM_SHARED_VRAM_GTT_PREFER_FALLBACK &&
                               svMode != GM_SHARED_VRAM_GTT_ONLY;
            VkResult sr = gm_memory_pool_alloc_shared_buffer_mlx(&RDNA4P.core, mr.memoryTypeBits, false,
                                                                 (uint32_t)_sm,
                                                                 (uint64_t)mr.size,
                                                                 (uint64_t)(mr.alignment ? mr.alignment : 256u),
                                                                 svMode,
                                                                 allowMlxRes,
                                                                 wantZero,
                                                                 &a, &fellBack);
            if (sr != VK_SUCCESS) {
                RDNA4LOG_DIAG_RL("buf-init: shared pool alloc failed vk=%d len=%lu mr=%llu sm=%lu mode=%d opts=0x%lx",
                                 (int)sr, (unsigned long)len, (unsigned long long)mr.size,
                                 (unsigned long)_sm, (int)svMode, (unsigned long)_opts);
                vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
                _buf = VK_NULL_HANDLE;
                return nil;
            }
            _mem.mem = a.mem;
            _mem.off = a.offset;
            _mem.size = a.size;
            _mem.mt = a.mem_type;
            _mem.devLocal = a.is_device_local ? YES : NO;
            _mem.pooled = a.pooled ? YES : NO;
            _mem.map = a.mapped;
            _mem.core = a;
            _ptr = a.mapped;
            atomic_store_explicit(&rdna4_alloc_total,
                                  atomic_load_explicit(&RDNA4P.core.alloc_total, memory_order_acquire),
                                  memory_order_release);
            atomic_store_explicit(&rdna4_vram_alloc_total,
                                  atomic_load_explicit(&RDNA4P.core.vram_alloc_total, memory_order_acquire),
                                  memory_order_release);
        }
        if (vk->bind_buffer_memory(RDNA4R.dev, _buf, _mem.mem, _mem.off) != VK_SUCCESS) {
            rdna4_mem_free(&_mem);
            vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
            _buf = VK_NULL_HANDLE;
            return nil;
        }
        if (bytes && len && _ptr) {
            const size_t copyBytes = noCopy ? noCopyBounds.copy_bytes : len;
            const bool isWcBar0 = _mem.devLocal &&
                gm_vk_mem_type_is_wc_bar0(&RDNA4R.coreDev.mem_props, _mem.mt);
            if (copyBytes > 0u) {
                if (isWcBar0) {
                    gm_wc_memcpy(_ptr, bytes, copyBytes);
                } else {
                    memcpy(_ptr, bytes, copyBytes);
                }
            }
            if (noCopy && noCopyBounds.zero_tail_bytes > 0u) {
                memset((uint8_t *)_ptr + noCopyBounds.copy_bytes, 0, noCopyBounds.zero_tail_bytes);
            }
            if (_mem.devLocal) gm_wc_sfence();
        }
    }

    {
        VkBufferDeviceAddressInfo bda = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = _buf,
        };
        VkDeviceAddress baseVa = rdna4_vkGetBufferAddress(RDNA4R.dev, &bda);
        _va = baseVa ? (baseVa + _vkoff) : 0ull;
    }
    gm_buf_reg_add(self);
    return self;
}

- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                          heap:(RDNA4Heap *)heap placementOffset:(NSUInteger)offset {
    self = [super init];
    if (!self || !heap || len == 0u) return nil;
    _dev = dev;
    _len = len;
    _sm = (opts >> 4) & 0xfu;
    _cm = opts & 0xfu;
    _hz = (opts >> 8) & 0x3u;
    _opts = opts;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid(NULL);
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    const VkDeviceSize vkLen = (VkDeviceSize)len;
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_buffer || heap->_backing.mem == VK_NULL_HANDLE)
        return nil;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    uint32_t qfis[3];
    const uint32_t nQfis = gm_collect_buffer_qfis(qfis);
    const BOOL concurrentQ = (nQfis > 1u);
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = vkLen,
        .usage = gm_metal_buffer_usage_flags(),
        .sharingMode = concurrentQ ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrentQ ? nQfis : 0u,
        .pQueueFamilyIndices = concurrentQ ? qfis : NULL,
    };
    if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &_buf) != VK_SUCCESS) return nil;
    VkMemoryRequirements mr;
    BOOL requiresDed = NO;
    rdna4_requirements2(_buf, VK_NULL_HANDLE, &mr, NULL, &requiresDed, NO);
    uint64_t align = (mr.alignment > 256ull) ? (uint64_t)mr.alignment : 256ull;
    uint64_t gran = (RDNA4R.ok && RDNA4R.lim.bufferImageGranularity)
        ? (uint64_t)RDNA4R.lim.bufferImageGranularity : 1ull;
    if (requiresDed ||
        !gm_heap_validate_placement_range((uint64_t)heap->_size, (uint64_t)offset,
                                          (uint64_t)mr.size, align, gran) ||
        heap->_backing.mt >= 32u || (mr.memoryTypeBits & (1u << heap->_backing.mt)) == 0u) {
        vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
        _buf = VK_NULL_HANDLE;
        return nil;
    }
    if (vk->bind_buffer_memory(RDNA4R.dev, _buf, heap->_backing.mem, (VkDeviceSize)offset) != VK_SUCCESS) {
        vk->destroy_buffer(RDNA4R.dev, _buf, NULL);
        _buf = VK_NULL_HANDLE;
        return nil;
    }
    _heapOff = offset;
    _hpOff = offset;
    _hpSize = (NSUInteger)mr.size;
    _heapAllocId = [heap rdna4TrackPlacementOffset:(uint64_t)offset extent:(uint64_t)mr.size reqSize:(uint64_t)len];
    _ptr = heap->_backing.map ? ((uint8_t *)heap->_backing.map + offset) : NULL;
    [heap rdna4TrackResource:self];
    {
        VkBufferDeviceAddressInfo bda = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = _buf,
        };
        VkDeviceAddress baseVa = rdna4_vkGetBufferAddress(RDNA4R.dev, &bda);
        _va = baseVa ? (baseVa + _vkoff) : 0ull;
    }
    gm_buf_reg_add(self);
    return self;
}

typedef struct {
    void      *block_retained;
    void      *ptr;
    NSUInteger len;
} gm_nocopy_dealloc_ctx_t;

static void gm_nocopy_dealloc_cb(void *arg) {
    gm_nocopy_dealloc_ctx_t *c = (gm_nocopy_dealloc_ctx_t *)arg;
    if (!c) return;
    void (^blk)(void *, NSUInteger) = (__bridge_transfer void (^)(void *, NSUInteger))c->block_retained;
    if (blk && c->ptr) blk(c->ptr, c->len);
    free(c);
}

static void gm_ios_cf_release_cb(void *arg) {
    if (arg) CFRelease((CFTypeRef)arg);
}

- (void)dealloc {
    if (_isRingChunk) {
        /* Backing VkBuffer and memory belong to gm_bytes_pool_t. */
        _buf = VK_NULL_HANDLE;
        _vkbuf = VK_NULL_HANDLE;
        _ptr = NULL;
        return;
    }
    gm_buf_reg_remove(self);
    uint64_t ser = gm_memory_pool_retire_serial(&RDNA4P.core);
    BOOL deferredImportMem = NO;
    if (_hasManaged) {
        gm_managed_buf_destroy(&RDNA4R.managedMgr, &_managed, ser);
        _buf = VK_NULL_HANDLE;
        _ptr = NULL;
    } else {
        VkBuffer deferBuf = _buf;
        _buf = VK_NULL_HANDLE;
        if (_hpHeap && _heapAllocId) {
            uint64_t aid = __atomic_exchange_n(&_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
            if (deferBuf != VK_NULL_HANDLE && RDNA4R.ok) {
                gm_memory_pool_defer_buffer(&RDNA4P.core, deferBuf, VK_NULL_HANDLE, 0ull, 0u, false, ser);
            }
            if (aid) [(RDNA4Heap *)_hpHeap rdna4ReleaseAliasSpan:aid immediateIfIdle:NO];
        } else if (!_hpHeap && _mem.mem != VK_NULL_HANDLE) {
            if (_isImported && RDNA4R.ok) {
                gm_memory_pool_defer_buffer(&RDNA4P.core, deferBuf, _mem.mem,
                                            (uint64_t)_mem.size, _mem.mt, false, ser);
                memset(&_mem, 0, sizeof(_mem));
                deferredImportMem = YES;
            } else {
                if (deferBuf != VK_NULL_HANDLE && RDNA4R.ok) {
                    gm_memory_pool_defer_buffer(&RDNA4P.core, deferBuf, VK_NULL_HANDLE, 0ull, 0u, false, ser);
                }
                rdna4_mem_free(&_mem);
            }
        } else if (deferBuf != VK_NULL_HANDLE && RDNA4R.ok) {
            gm_memory_pool_defer_buffer(&RDNA4P.core, deferBuf, VK_NULL_HANDLE, 0ull, 0u, false, ser);
        }
    }
    if (_ios) {
        if (deferredImportMem) {
            gm_memory_pool_defer_callback(&RDNA4P.core, gm_ios_cf_release_cb, (void *)_ios, ser);
        } else {
            CFRelease(_ios);
        }
        _ios = NULL;
    }
    if (_deallocator) {
        void *orig = _origHostPtr ? _origHostPtr : _ptr;
        if (orig) {
            gm_nocopy_dealloc_ctx_t *dc = (gm_nocopy_dealloc_ctx_t *)malloc(sizeof(*dc));
            if (dc) {
                dc->block_retained = (void *)CFBridgingRetain(_deallocator);
                dc->ptr = orig;
                dc->len = _len;
                gm_memory_pool_defer_callback(&RDNA4P.core, gm_nocopy_dealloc_cb, dc, ser);
            } else {
                _deallocator(orig, _len);
            }
        }
        _deallocator = nil;
    }
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)length { return _len; }
- (NSUInteger)allocatedSize { return _mem.size ? (NSUInteger)_mem.size : (_hpSize ? _hpSize : _len); }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)_cm; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)_hz; }
- (MTLResourceOptions)resourceOptions { return (_sm << 4) | _cm | (_hz << 8); }
- (IOSurfaceRef)iosurface { return _ios; }
- (uint64_t)virtualAddress { return [self gpuAddress]; }
- (void *)contents { return _hasManaged ? _managed.contents : _ptr; }
- (BOOL)rdna4HostReadOnly { return _hostReadOnly; }
- (BOOL)rdna4ManagedDual { return _hasManaged && _managed.managed_dual ? YES : NO; }
/* Sub-page imported host buffers carry their delta in _vkoff; all other buffers have _vkoff == 0. */
- (VkDeviceSize)rdna4VkOffset { return _vkoff; }

- (VkBuffer)vkBuffer {
    return _hasManaged ? _managed.active_buf : (_buf ?: _vkbuf);
}

- (uint32_t)rdna4BackingGen {
    return _hasManaged ? atomic_load_explicit(&_managed.backing_gen, memory_order_acquire) : 1u;
}

- (uint64_t)gpuAddress {
    if (_hasManaged) {
        return (uint64_t)gm_managed_pin_bda(&RDNA4R.managedMgr, &_managed, GM_BDA_PIN_GPU_ADDRESS);
    }
    return (uint64_t)(_va ?: _gpuAddress);
}

- (uint64_t)rdna4InternalGpuAddress {
    return _hasManaged ? (uint64_t)gm_managed_internal_va(&_managed) : (uint64_t)(_va ?: _gpuAddress);
}

- (uint32_t)rdna4WriteGen {
    return atomic_load_explicit(&_writeGen, memory_order_acquire);
}

- (void)rdna4BumpWriteGen {
    atomic_fetch_add_explicit(&_writeGen, 1u, memory_order_acq_rel);
    if (atomic_load_explicit(&_argScanCached, memory_order_acquire) && _len > 0u) {
        rdna4_argument_note_dirty_range(self, NSMakeRange(0u, _len));
    }
}

- (void)didModifyRange:(NSRange)r {
    rdna4_argument_note_dirty_range(self, r);
    atomic_fetch_add_explicit(&_writeGen, 1u, memory_order_acq_rel);
    if (_hasManaged) {
        gm_managed_did_modify_range(&RDNA4R.managedMgr, &_managed, (uint64_t)r.location, (uint64_t)r.length);
    }
}

- (void)rdna4NotePreEncodeWrite:(BOOL)isWrite optimalTex:(BOOL)isOptTex {
    if (isWrite) {
        atomic_fetch_add_explicit(&_writeGen, 1u, memory_order_acq_rel);
        if (atomic_load_explicit(&_argScanCached, memory_order_acquire) && _len > 0u) {
            rdna4_argument_note_dirty_range(self, NSMakeRange(0u, _len));
        }
    }
    if (_hasManaged) {
        if (_managed.managed_dual && !RDNA4R.managedMgr.adaptive_enabled) {
            if (isWrite) _managed.vram_dirty_for_host = true;
            return;
        }
        (void)gm_managed_on_pre_encode_touch(&RDNA4R.managedMgr, &_managed,
                                             isWrite ? true : false, isOptTex ? true : false,
                                             rdna4_now());
    }
}

- (void)rdna4NotePreEncodeComputeRead {
    if (_hasManaged && !_managed.managed_dual) {
        (void)gm_managed_on_pre_encode_touch_ex(&RDNA4R.managedMgr, &_managed,
                                                false, false, true, rdna4_now());
    }
}

- (BOOL)rdna4ManagedHasDirty {
    return _hasManaged && (_managed.dirty.count > 0u);
}
- (BOOL)rdna4ResourceAliasable { return _aliasable; }
- (void)rdna4ResourceMakeAliasable {
    _aliasable = YES;
    __atomic_store_n(&_hpAl, YES, __ATOMIC_RELEASE);
    /* Never free the heap span while any uncommitted/in-flight CB still retains this buffer;
     * otherwise a concurrent KCQ/KGQ queue can reuse the span and overwrite live tensor data. */
    if (_hpHeap && __atomic_load_n(&_hpEncodeRefs, __ATOMIC_SEQ_CST) == 0u) {
        uint64_t aid = __atomic_exchange_n(&_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
        if (aid) {
            BOOL immediate = ([(RDNA4Heap *)_hpHeap type] == MTLHeapTypePlacement);
            [(RDNA4Heap *)_hpHeap rdna4ReleaseAliasSpan:aid immediateIfIdle:immediate];
        }
    }
}

- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}

RDNA4_RESOURCE_SPI
@end

@implementation RDNA4Buffer (Textures)

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    if (!desc) return nil;
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithBuffer:self descriptor:desc
                                                        offset:offset bytesPerRow:bytesPerRow];
}

- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}

- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                         offset:(NSUInteger)offset
                                    bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}

@end
