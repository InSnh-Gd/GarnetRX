/*
 * test-core-timeline-wait.c - CPU wait policy: long app work is waited for, a stuck GPU is not,
 * WindowServer gets one slice, and a lost device or hung ring ends the wait at once.
 */
#include "core/gm_timeline_wait.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct {
    uint32_t waits;
    uint32_t finish_on_wait; /* 0 = never */
    uint32_t progress_every; /* 0 = the counter never moves */
    uint32_t lost_on_wait;
    uint64_t counter[2];
} gpu;

static VKAPI_ATTR VkResult VKAPI_CALL fake_wait(VkDevice dev, const VkSemaphoreWaitInfo *info, uint64_t ns) {
    (void)dev;
    assert(ns == GM_TL_WAIT_SLICE_NS && info->semaphoreCount >= 1u);
    ++gpu.waits;
    if (gpu.lost_on_wait && gpu.waits == gpu.lost_on_wait) return VK_ERROR_DEVICE_LOST;
    if (gpu.finish_on_wait && gpu.waits == gpu.finish_on_wait) return VK_SUCCESS;
    if (gpu.progress_every && gpu.waits % gpu.progress_every == 0u) ++gpu.counter[0];
    return VK_TIMEOUT;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_counter(VkDevice dev, VkSemaphore sem, uint64_t *out) {
    (void)dev;
    *out = gpu.counter[(uintptr_t)sem - 1u];
    return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL fake_fence_wait(VkDevice dev, uint32_t n, const VkFence *f, VkBool32 all, uint64_t ns) {
    (void)dev; (void)f; (void)all;
    assert(n == 1u && ns == GM_TL_WAIT_SLICE_NS);
    return ++gpu.waits == gpu.finish_on_wait ? VK_SUCCESS : VK_TIMEOUT;
}

static VkResult run_fence(bool is_ws, const gm_seqno_page_t *page) {
    static gm_vk_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.vk.wait_for_fences = fake_fence_wait;
    return gm_tl_wait_fence(&dev, page, is_ws, (VkFence)(uintptr_t)1);
}

static VkResult run(bool is_ws, const gm_seqno_page_t *page) {
    static gm_vk_device_t dev;
    memset(&dev, 0, sizeof(dev));
    dev.vk.wait_semaphores = fake_wait;
    dev.vk.get_semaphore_counter_value = fake_counter;
    const VkSemaphore sems[2] = {(VkSemaphore)(uintptr_t)1, (VkSemaphore)(uintptr_t)2};
    const uint64_t vals[2] = {1000u, 7u};
    return gm_tl_wait_all(&dev, page, is_ws, 2u, sems, vals);
}

int main(void) {
    const uint32_t stall_slices = (uint32_t)(GM_TL_WAIT_STALL_NS / GM_TL_WAIT_SLICE_NS);

    /* 100 s of work with no visible progress still completes for an app. */
    memset(&gpu, 0, sizeof(gpu));
    gpu.finish_on_wait = 20u;
    assert(run(false, NULL) == VK_SUCCESS && gpu.waits == 20u);

    /* WindowServer waits one slice. */
    memset(&gpu, 0, sizeof(gpu));
    gpu.finish_on_wait = 20u;
    assert(run(true, NULL) == VK_TIMEOUT && gpu.waits == 1u);

    /* Nothing moves: give up after the stall limit. */
    memset(&gpu, 0, sizeof(gpu));
    assert(run(false, NULL) == VK_TIMEOUT && gpu.waits == stall_slices);

    /* A queue that keeps completing earlier work may take as long as it needs. */
    memset(&gpu, 0, sizeof(gpu));
    gpu.progress_every = stall_slices - 1u;
    gpu.finish_on_wait = stall_slices * 5u;
    assert(run(false, NULL) == VK_SUCCESS && gpu.waits == stall_slices * 5u);

    /* A lost device is reported at once. */
    memset(&gpu, 0, sizeof(gpu));
    gpu.lost_on_wait = 3u;
    assert(run(false, NULL) == VK_ERROR_DEVICE_LOST && gpu.waits == 3u);

    /* So is a ring that the kernel marked hung. */
    struct rdna4n_session_seqno_page hung;
    memset(&hung, 0, sizeof(hung));
    hung.flags = RDNA4N_SEQNO_PAGE_F_HUNG;
    gm_seqno_page_t page = {.page = &hung, .attached = true};
    memset(&gpu, 0, sizeof(gpu));
    assert(run(false, &page) == VK_ERROR_DEVICE_LOST && gpu.waits == 1u);

    /* Fences follow the same rules. */
    memset(&gpu, 0, sizeof(gpu));
    gpu.finish_on_wait = 20u;
    assert(run_fence(false, NULL) == VK_SUCCESS && gpu.waits == 20u);
    memset(&gpu, 0, sizeof(gpu));
    assert(run_fence(false, NULL) == VK_TIMEOUT && gpu.waits == stall_slices);
    memset(&gpu, 0, sizeof(gpu));
    assert(run_fence(true, NULL) == VK_TIMEOUT && gpu.waits == 1u);
    memset(&gpu, 0, sizeof(gpu));
    assert(run_fence(false, &page) == VK_ERROR_DEVICE_LOST && gpu.waits == 1u);

    puts("test-core-timeline-wait: long work waits, stalled work ends, faults end at once");
    return 0;
}
