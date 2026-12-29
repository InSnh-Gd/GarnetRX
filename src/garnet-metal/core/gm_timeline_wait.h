/*
 * gm_timeline_wait.h - One policy for CPU waits on GPU work.
 *
 * WindowServer must never stall, so it waits one short slice and carries on. An app may submit
 * work that runs for a long time, so a slice that ends without a result is not a failure: the wait
 * goes on until the work finishes, the device is lost, or nothing at all moves for two minutes.
 */
#ifndef GM_TIMELINE_WAIT_H
#define GM_TIMELINE_WAIT_H

#include "gm_timeline_sync.h"
#include "gm_vk_device.h"

#define GM_TL_WAIT_SLICE_NS UINT64_C(5000000000)
#define GM_TL_WAIT_STALL_NS UINT64_C(120000000000)

/* Zero-initialize before the first slice. */
typedef struct {
    uint64_t progress;
    uint64_t stalled_ns;
} gm_tl_stall_t;

/* Call after a slice of `slice_ns` timed out. `progress` grows when any of the awaited work
 * completes; pass a constant when that cannot be seen. */
static inline bool gm_tl_keep_waiting(gm_tl_stall_t *s, bool is_ws, uint64_t progress, uint64_t slice_ns) {
    if (is_ws) return false;
    if (progress > s->progress) {
        s->progress = progress;
        s->stalled_ns = 0u;
        return true;
    }
    s->stalled_ns += slice_ns;
    return s->stalled_ns < GM_TL_WAIT_STALL_NS;
}

/* Wait until every semaphore reaches its value. Returns VK_SUCCESS, VK_TIMEOUT when the wait gave
 * up, or the device error. The caller must not touch the producer's output after VK_TIMEOUT.
 * `page` may be NULL; it reports a hung ring without a system call. */
static inline VkResult gm_tl_wait_all(const gm_vk_device_t *d, const gm_seqno_page_t *page, bool is_ws,
                                      uint32_t count, const VkSemaphore *sems, const uint64_t *vals) {
    if (!count) return VK_SUCCESS;
    const VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = count,
        .pSemaphores = sems,
        .pValues = vals,
    };
    gm_tl_stall_t stall = {0};
    for (;;) {
        if (gm_vk_is_quarantined(d)) return VK_ERROR_DEVICE_LOST;
        const VkResult r = d->vk.wait_semaphores(d->dev, &wi, GM_TL_WAIT_SLICE_NS);
        if (r != VK_TIMEOUT) return r;
        bool hung = false, poisoned = false;
        if (page && page->attached && gm_seqno_page_is_faulted(page, &hung, &poisoned) && hung)
            return VK_ERROR_DEVICE_LOST;
        uint64_t progress = 0u;
        for (uint32_t i = 0u; i < count && d->vk.get_semaphore_counter_value; ++i) {
            uint64_t now = 0u;
            const VkResult cr = d->vk.get_semaphore_counter_value(d->dev, sems[i], &now);
            if (cr == VK_ERROR_DEVICE_LOST) return cr;
            if (cr == VK_SUCCESS) progress += now < vals[i] ? now : vals[i];
        }
        if (!gm_tl_keep_waiting(&stall, is_ws, progress, GM_TL_WAIT_SLICE_NS)) return VK_TIMEOUT;
    }
}

/* The same policy for one fence. After VK_TIMEOUT the GPU may still use the fence: leak it, never
 * destroy or reuse it. */
static inline VkResult gm_tl_wait_fence(const gm_vk_device_t *d, const gm_seqno_page_t *page, bool is_ws,
                                        VkFence fence) {
    gm_tl_stall_t stall = {0};
    for (;;) {
        if (gm_vk_is_quarantined(d)) return VK_ERROR_DEVICE_LOST;
        const VkResult r = d->vk.wait_for_fences(d->dev, 1u, &fence, VK_TRUE, GM_TL_WAIT_SLICE_NS);
        if (r != VK_TIMEOUT) return r;
        bool hung = false, poisoned = false;
        if (page && page->attached && gm_seqno_page_is_faulted(page, &hung, &poisoned) && hung)
            return VK_ERROR_DEVICE_LOST;
        if (!gm_tl_keep_waiting(&stall, is_ws, 0u, GM_TL_WAIT_SLICE_NS)) return VK_TIMEOUT;
    }
}

#endif /* GM_TIMELINE_WAIT_H */
