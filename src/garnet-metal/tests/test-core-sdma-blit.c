/*
 * test-core-sdma-blit.c - Linux ASan+UBSan behavioral test suite for
 * core/gm_sdma_blit.{h,c} and dedicated transfer queue discovery in gm_vk_device:
 * verifies removal of the 1 MiB copy cap, >= 1 MiB and > 16 MiB multi-chunk
 * segmentation, exact bounds/alignment/overlap/host-only fallback edges,
 * fail-closed read-only/OOB rejection, and transfer queue submission + quarantine.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_sdma_blit.h"

typedef struct {
    uint64_t calls;
    uint64_t total_bytes;
    uint64_t expected_src_off;
    uint64_t expected_dst_off;
    uint64_t max_chunk_seen;
    int      fail_at_seg; /* >= 0: return -EAGAIN on that segment */
} sdma_rec_t;

static int test_async_chunk_cb(void *ctx,
                               VkBuffer src, uint64_t src_off,
                               VkBuffer dst, uint64_t dst_off,
                               uint64_t chunk_size,
                               uint64_t seg_index,
                               uint64_t seg_total) {
    (void)src; (void)dst;
    sdma_rec_t *r = (sdma_rec_t *)ctx;
    assert(seg_index == r->calls);
    assert(seg_index < seg_total);
    assert(src_off == r->expected_src_off);
    assert(dst_off == r->expected_dst_off);
    assert(chunk_size > 0ull && chunk_size <= GM_SDMA_BLIT_CHUNK_MAX_BYTES);
    assert((src_off & 3ull) == 0ull && (dst_off & 3ull) == 0ull && (chunk_size & 3ull) == 0ull);
    if (r->fail_at_seg >= 0 && (uint64_t)r->fail_at_seg == seg_index)
        return -EAGAIN;
    r->expected_src_off += chunk_size;
    r->expected_dst_off += chunk_size;
    r->total_bytes += chunk_size;
    if (chunk_size > r->max_chunk_seen) r->max_chunk_seen = chunk_size;
    r->calls++;
    return 0;
}

static uint64_t g_vk_copy_regions_total = 0ull;
static uint64_t g_vk_copy_bytes_total = 0ull;
static uint64_t g_vk_copy_max_region = 0ull;

static VKAPI_ATTR void VKAPI_CALL rec_vk_copy_buffer(VkCommandBuffer cmd,
                                                     VkBuffer src, VkBuffer dst,
                                                     uint32_t count, const VkBufferCopy *regions) {
    (void)cmd; (void)src; (void)dst;
    for (uint32_t i = 0u; i < count; ++i) {
        g_vk_copy_regions_total++;
        g_vk_copy_bytes_total += regions[i].size;
        if (regions[i].size > g_vk_copy_max_region)
            g_vk_copy_max_region = regions[i].size;
    }
}

static void test_transfer_queue_discovery_and_killswitch(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Dedicated SDMA transfer queue is default-ON for non-WS processes when RADV exposes
     * a transfer-only queue family. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.async_transfer_on);
    assert(dev.transfer_qfi != dev.gfx_qfi);
    assert(dev.transfer_q != VK_NULL_HANDLE && dev.transfer_q != dev.gfx_q);
    gm_vk_device_close(&dev);

    /* WindowServer keeps async transfer OFF by default and even if GARNET_ASYNC_SDMA=1. */
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, true) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    /* GARNET_ASYNC_SDMA=0 kill-switch disables dedicated transfer queue for non-WS processes. */
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "0");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    /* GARNET_NO_ASYNC_SDMA=1 overrides default-ON and GARNET_ASYNC_SDMA=1 cleanly. */
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");
    mock_vk_set_env(&mv, "GARNET_NO_ASYNC_SDMA", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.async_transfer_on);
    assert(dev.transfer_qfi == dev.gfx_qfi);
    gm_vk_device_close(&dev);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_routing_segmentation_and_edges(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.cmd_copy_buffer = rec_vk_copy_buffer;
    mock_vk_fill_platform(&mv, &plat);
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x5001u;
    const VkBuffer bufA = (VkBuffer)(uintptr_t)0x6001u;
    const VkBuffer bufB = (VkBuffer)(uintptr_t)0x6002u;

    gm_sdma_blit_caps_t caps = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    /* 1. < 1 MiB stays on inline fallback. */
    gm_sdma_copy_req_t req = {
        .src = bufA, .src_off = 0ull, .src_len = 2ull << 30,
        .dst = bufB, .dst_off = 0ull, .dst_len = 2ull << 30,
        .copy_size = (1ull << 20) - 4ull,
    };
    gm_sdma_copy_plan_t plan;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK);
    assert(plan.reason == GM_SDMA_REASON_BELOW_THRESHOLD);
    assert(stats.fallback_copies == 1ull);

    /* 2. Exactly 1 MiB & 4 MiB route async (1 MiB cap removed!). */
    req.copy_size = 1ull << 20;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 1ull);

    req.copy_size = 4ull << 20;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 1ull);

    /* 3. Multi-chunk > 16 MiB (50 MiB = 16 + 16 + 16 + 2 MiB = 4 segments) via async_fn. */
    req.src_off = 4096ull;
    req.dst_off = 8192ull;
    req.copy_size = 50ull << 20;
    sdma_rec_t rec = {
        .expected_src_off = 4096ull,
        .expected_dst_off = 8192ull,
        .fail_at_seg = -1,
    };
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, test_async_chunk_cb, &rec, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 4ull);
    assert(rec.calls == 4ull && rec.total_bytes == (50ull << 20));
    assert(rec.max_chunk_seen == (16ull << 20));

    /* 4. > 64 segments (1 GiB + 4 B = 65 segments) exercises multi-batch vkCmdCopyBuffer emission. */
    g_vk_copy_regions_total = 0ull;
    g_vk_copy_bytes_total = 0ull;
    g_vk_copy_max_region = 0ull;
    req.src_off = 0ull;
    req.dst_off = 0ull;
    req.copy_size = (1024ull << 20) + 4ull;
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 65ull);
    assert(g_vk_copy_regions_total == 65ull);
    assert(g_vk_copy_bytes_total == req.copy_size);
    assert(g_vk_copy_max_region == (16ull << 20));

    /* 5. Mid-stream async_fn error safely falls back for remaining bytes. */
    g_vk_copy_bytes_total = 0ull;
    req.copy_size = 50ull << 20;
    sdma_rec_t fail_rec = { .expected_src_off = 0ull, .expected_dst_off = 0ull, .fail_at_seg = 2 };
    assert(gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, test_async_chunk_cb, &fail_rec, &stats, &plan));
    assert(fail_rec.calls == 2ull && fail_rec.total_bytes == (32ull << 20));
    assert(g_vk_copy_bytes_total == (18ull << 20));

    /* 6. Edge fallbacks: unaligned offset/size, host-only, self-overlap vs non-overlapping same buffer. */
    req.copy_size = 4ull << 20;
    req.src_off = 2ull;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_UNALIGNED);

    req.src_off = 0ull;
    req.copy_size = (4ull << 20) + 2ull;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_UNALIGNED);

    req.copy_size = 4ull << 20;
    req.src_host_only = true;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_HOST_ONLY);
    req.src_host_only = false;

    /* Overlapping self-copy falls back; non-overlapping same-buffer copy routes async! */
    req.dst = bufA;
    req.src_off = 0ull;
    req.dst_off = 2ull << 20;
    req.copy_size = 4ull << 20;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_OVERLAP);

    req.dst_off = 4ull << 20;
    plan = gm_sdma_blit_plan_copy(&caps, &req);
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 1ull);

    /* Kernel async flag alone OR Vulkan transfer queue alone enables async routing; disabled_by_env turns it off. */
    gm_sdma_blit_caps_t kern_only = { .sdma_ring_flags = GARNET_SDMA_RING_F_KERNEL_ASYNC };
    assert(gm_sdma_blit_plan_copy(&kern_only, &req).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    gm_sdma_blit_caps_t xfer_only = { .has_vk_transfer_queue = true };
    assert(gm_sdma_blit_plan_copy(&xfer_only, &req).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    gm_sdma_blit_caps_t killed = { .sdma_ring_flags = GARNET_SDMA_RING_F_KERNEL_ASYNC, .has_vk_transfer_queue = true, .disabled_by_env = true };
    assert(gm_sdma_blit_plan_copy(&killed, &req).route == GM_SDMA_ROUTE_INLINE_FALLBACK);

    /* 7. Fail-closed rejections: OOB/overflow and read-only dst fail CB. */
    req.dst = bufB;
    req.src_off = req.src_len - 4096ull;
    req.copy_size = 8192ull;
    assert(!gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ERANGE);

    memset(&cb, 0, sizeof(cb));
    req.src_off = 0ull;
    req.copy_size = 4ull << 20;
    req.dst_read_only = true;
    assert(!gm_sdma_blit_record_copy(&dev, &cb, cmd, &caps, &req, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -EACCES);
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -EACCES);

    /* 8. Transfer queue submission + DEVICE_LOST quarantine. */
    assert(gm_sdma_blit_submit_transfer(&dev, cmd, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(mv.submit_calls == 1u);
    mv.inject_device_lost = true;
    assert(gm_sdma_blit_submit_transfer(&dev, cmd, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE, 0ull, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST);
    assert(gm_vk_is_quarantined(&dev));

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef struct {
    gm_vk_device_t *dev;
    VkCommandBuffer xfer_cmd;
    VkSemaphore     wait_sem;
    uint64_t        wait_val;
    VkFence         fence;
    uint64_t        submits;
    uint64_t        bytes;
} sdma_xfer_cb_ctx_t;

static int test_transfer_queue_chunk_cb(void *ctx,
                                        VkBuffer src, uint64_t src_off,
                                        VkBuffer dst, uint64_t dst_off,
                                        uint64_t chunk_size,
                                        uint64_t seg_index,
                                        uint64_t seg_total) {
    (void)src; (void)src_off; (void)dst; (void)dst_off; (void)seg_total;
    sdma_xfer_cb_ctx_t *xc = (sdma_xfer_cb_ctx_t *)ctx;
    VkSemaphore ws = (seg_index == 0ull) ? xc->wait_sem : VK_NULL_HANDLE;
    uint64_t wv = (seg_index == 0ull) ? xc->wait_val : 0ull;
    VkResult r = gm_sdma_blit_submit_transfer(xc->dev, xc->xfer_cmd, ws, wv,
                                              VK_NULL_HANDLE, 0ull, xc->fence);
    if (r != VK_SUCCESS) return -EIO;
    xc->submits++;
    xc->bytes += chunk_size;
    return 0;
}

static void test_transfer_queue_caps_and_timeline_sync(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    mock_vk_set_env(&mv, "GARNET_ASYNC_SDMA", "1");

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Same queue family as gfx must NOT advertise a distinct Vulkan transfer queue. */
    gm_vk_device_t same_qfi = dev;
    same_qfi.transfer_qfi = same_qfi.gfx_qfi;
    gm_sdma_blit_caps_t same_caps = gm_sdma_blit_caps_from_device(&same_qfi, 0u, false);
    assert(!same_caps.has_vk_transfer_queue);

    /* Timeline wait/signal chaining succeeds when timeline_semaphore is enabled,
     * and fails closed with VK_ERROR_FEATURE_NOT_PRESENT when disabled. */
    const VkCommandBuffer xcmd = (VkCommandBuffer)(uintptr_t)0x5101u;
    const VkSemaphore tsem = (VkSemaphore)(uintptr_t)0x5201u;
    const VkFence fence = (VkFence)(uintptr_t)0x5301u;
    assert(gm_sdma_blit_submit_transfer(&dev, xcmd, tsem, 7ull, VK_NULL_HANDLE, 0ull, fence) == VK_SUCCESS);
    assert(mv.submit_calls == 1u);

    dev.feats.timeline_semaphore = false;
    assert(gm_sdma_blit_submit_transfer(&dev, xcmd, tsem, 8ull, VK_NULL_HANDLE, 0ull, fence) ==
           VK_ERROR_FEATURE_NOT_PRESENT);
    assert(mv.submit_calls == 1u);
    dev.feats.timeline_semaphore = true;

    /* End-to-end multi-chunk (> 16 MiB) transfer via async_fn -> gm_sdma_blit_submit_transfer. */
    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    gm_sdma_blit_caps_t caps = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);
    assert(caps.has_vk_transfer_queue);
    gm_sdma_copy_req_t req = {
        .src = (VkBuffer)(uintptr_t)0x6101u, .src_off = 0ull, .src_len = 64ull << 20,
        .dst = (VkBuffer)(uintptr_t)0x6102u, .dst_off = 0ull, .dst_len = 64ull << 20,
        .copy_size = 34ull << 20,
    };
    sdma_xfer_cb_ctx_t xc = {
        .dev = &dev, .xfer_cmd = xcmd, .wait_sem = tsem, .wait_val = 9ull, .fence = fence,
    };
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    gm_sdma_copy_plan_t plan;
    assert(gm_sdma_blit_record_copy(&dev, &cb, (VkCommandBuffer)(uintptr_t)0x5002u,
                                    &caps, &req, test_transfer_queue_chunk_cb, &xc, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 3ull);
    assert(xc.submits == 3ull && xc.bytes == (34ull << 20));
    assert(stats.async_copies == 1ull && stats.async_segments == 3ull);
    assert(mv.submit_calls == 4u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static uint64_t g_vk_b2i_regions = 0ull;
static uint64_t g_vk_i2b_regions = 0ull;

static VKAPI_ATTR void VKAPI_CALL rec_vk_b2i(VkCommandBuffer cmd,
                                             VkBuffer src, VkImage dst, VkImageLayout lay,
                                             uint32_t count, const VkBufferImageCopy *regions) {
    (void)cmd; (void)src; (void)dst; (void)lay; (void)regions;
    g_vk_b2i_regions += count;
}

static VKAPI_ATTR void VKAPI_CALL rec_vk_i2b(VkCommandBuffer cmd,
                                             VkImage src, VkImageLayout lay, VkBuffer dst,
                                             uint32_t count, const VkBufferImageCopy *regions) {
    (void)cmd; (void)src; (void)lay; (void)dst; (void)regions;
    g_vk_i2b_regions += count;
}

typedef struct {
    uint64_t calls;
    uint32_t total_rows;
    int      fail_at;
} bt_async_rec_t;

static int test_bt_async_cb(void *ctx,
                            const gm_sdma_buf_tex_req_t *req,
                            const VkBufferImageCopy *region,
                            uint64_t seg_index,
                            uint64_t seg_total) {
    (void)req;
    bt_async_rec_t *r = (bt_async_rec_t *)ctx;
    assert(seg_index == r->calls && seg_index < seg_total);
    if (r->fail_at >= 0 && (uint64_t)r->fail_at == seg_index) return -EAGAIN;
    r->calls++;
    r->total_rows += region->imageExtent.height;
    return 0;
}

static void test_buf_tex_async_routing_and_timeline_handoff(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.cmd_copy_buffer_to_image = rec_vk_b2i;
    vk.cmd_copy_image_to_buffer = rec_vk_i2b;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x7001u;
    const VkBuffer buf = (VkBuffer)(uintptr_t)0x7101u;
    const VkImage img = (VkImage)(uintptr_t)0x7201u;

    gm_sdma_blit_caps_t caps = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);
    gm_sdma_blit_caps_t caps_off = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, true);

    /* 1. < 1 MiB (256x256 RGBA8 = 256 KiB) stays on inline fallback. */
    gm_sdma_buf_tex_req_t small_req = {
        .dir = GM_SDMA_DIR_BUF_TO_TEX,
        .buf = buf, .buf_off = 0ull, .buf_len = 1ull << 20,
        .bytes_per_row = 256u * 4u, .bytes_per_image = 256u * 256u * 4u,
        .img = img, .img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
        .width = 256u, .height = 256u, .depth = 1u, .bpp = 4u, .block_dim = 1u, .sample_count = 1u,
    };
    gm_sdma_buf_tex_plan_t plan = gm_sdma_blit_plan_buf_tex(&caps, &small_req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_BELOW_THRESHOLD);
    assert(!plan.needs_timeline_handoff);

    /* 2. >= 1 MiB (1024x1024 RGBA8 = 4 MiB) routes to ASYNC_SDMA with timeline handoff. */
    gm_sdma_buf_tex_req_t med_req = small_req;
    med_req.buf_len = 64ull << 20;
    med_req.width = 1024u; med_req.height = 1024u;
    med_req.bytes_per_row = 1024u * 4u; med_req.bytes_per_image = 4ull << 20;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &med_req);
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.reason == GM_SDMA_REASON_OK);
    assert(plan.needs_timeline_handoff && plan.total_bytes == (4ull << 20) && plan.segment_count == 1ull);

    /* GARNET_NO_ASYNC_SDMA=1 kill-switch forces inline fallback. */
    plan = gm_sdma_blit_plan_buf_tex(&caps_off, &med_req);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_NO_ASYNC_ENGINE);

    /* 3. > 16 MiB (4096x2048 RGBA8 = 32 MiB) splits into 2x 16 MiB row-band segments for both directions. */
    gm_sdma_buf_tex_req_t big_b2t = med_req;
    big_b2t.width = 4096u; big_b2t.height = 2048u;
    big_b2t.bytes_per_row = 4096u * 4u; big_b2t.bytes_per_image = 32ull << 20;
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    g_vk_b2i_regions = 0ull;
    g_vk_i2b_regions = 0ull;
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &big_b2t, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 2ull && plan.rows_per_chunk == 1024u);
    assert(g_vk_b2i_regions == 2ull && stats.async_copies == 1ull && stats.async_segments == 2ull);

    /* TEX_TO_BUF direction with async callback + partial failure fallback. */
    gm_sdma_buf_tex_req_t big_t2b = big_b2t;
    big_t2b.dir = GM_SDMA_DIR_TEX_TO_BUF;
    big_t2b.img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bt_async_rec_t rec = { .calls = 0u, .total_rows = 0u, .fail_at = 1 };
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &big_t2b, test_bt_async_cb, &rec, &stats, &plan));
    assert(rec.calls == 1u && rec.total_rows == 1024u && g_vk_i2b_regions == 1ull);

    /* 4. 3D texture (512x512x4 RGBA8 = 4 MiB) segments cleanly per depth slice. */
    gm_sdma_buf_tex_req_t req3d = med_req;
    req3d.is_3d = true; req3d.width = 512u; req3d.height = 512u; req3d.depth = 4u;
    req3d.bytes_per_row = 512u * 4u; req3d.bytes_per_image = 1ull << 20;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &req3d);
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.segment_count == 4ull && plan.total_bytes == (4ull << 20));

    /* 5. Fallback edges: depth-stencil, multisample, unaligned offset, host-only. */
    gm_sdma_buf_tex_req_t edge = med_req;
    edge.is_depth_stencil = true;
    assert(gm_sdma_blit_plan_buf_tex(&caps, &edge).reason == GM_SDMA_REASON_UNSUPPORTED_IMG);
    edge = med_req; edge.sample_count = 4u;
    assert(gm_sdma_blit_plan_buf_tex(&caps, &edge).reason == GM_SDMA_REASON_UNSUPPORTED_IMG);
    edge = med_req; edge.buf_off = 2u;
    assert(gm_sdma_blit_plan_buf_tex(&caps, &edge).reason == GM_SDMA_REASON_UNALIGNED);
    edge = med_req; edge.host_only = true;
    assert(gm_sdma_blit_plan_buf_tex(&caps, &edge).reason == GM_SDMA_REASON_HOST_ONLY);

    /* 6. Tight-padded 2D / H=1 / 3D bounds checks: last row requires only min_row_bytes. */
    gm_sdma_buf_tex_req_t tight2d = small_req;
    tight2d.width = 100u; tight2d.height = 10u; tight2d.depth = 1u;
    tight2d.bpp = 4u; tight2d.bytes_per_row = 512u; tight2d.bytes_per_image = 0u;
    tight2d.buf_len = 9ull * 512ull + 400ull; /* 5008 B (exact tight span, < 10 * 512 = 5120 B) */
    plan = gm_sdma_blit_plan_buf_tex(&caps, &tight2d);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.total_bytes == 5008ull);
    /* 1 byte short of tight span must still fail closed with -ERANGE. */
    tight2d.buf_len = 5007ull;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &tight2d);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* H=1 texture with bpr > buf_len >= min_row_bytes is valid per Metal/Vulkan specs. */
    gm_sdma_buf_tex_req_t single_row = small_req;
    single_row.width = 100u; single_row.height = 1u; single_row.depth = 1u;
    single_row.bpp = 4u; single_row.bytes_per_row = 512u; single_row.bytes_per_image = 0u;
    single_row.buf_len = 400ull; /* bpr (512) > buf_len (400) == min_row_bytes (400) */
    plan = gm_sdma_blit_plan_buf_tex(&caps, &single_row);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.total_bytes == 400ull);
    single_row.buf_len = 399ull;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &single_row);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* 3D tight-padded last slice: (depth - 1) * slice_bytes + tight_slice_bytes. */
    gm_sdma_buf_tex_req_t tight3d = tight2d;
    tight3d.is_3d = true; tight3d.depth = 2u; tight3d.bytes_per_image = 5120ull;
    tight3d.buf_len = 5120ull + 5008ull; /* 10128 B */
    plan = gm_sdma_blit_plan_buf_tex(&caps, &tight3d);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.total_bytes == 10128ull);
    tight3d.buf_len = 10127ull;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &tight3d);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);
    /* slice_bytes < tight_slice_bytes must fail closed with -ERANGE. */
    tight3d.buf_len = 65536ull; tight3d.bytes_per_image = 5007ull;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &tight3d);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* 7. Fail-closed rejections: dst_read_only (-EACCES) and OOB (-ERANGE). */
    gm_sdma_buf_tex_req_t ro = med_req; ro.dst_read_only = true;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &ro);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -EACCES);

    gm_sdma_buf_tex_req_t oob = med_req; oob.buf_len = 2ull << 20;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &oob);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* 8. Timeline-semaphore handoff helper validates monotonic signal > wait and submits on transfer queue. */
    const VkSemaphore tsem = (VkSemaphore)(uintptr_t)0x7301u;
    assert(gm_sdma_blit_submit_buf_tex_handoff(&dev, cmd, tsem, 5ull, 5ull, VK_NULL_HANDLE) ==
           VK_ERROR_INITIALIZATION_FAILED);
    assert(gm_sdma_blit_submit_buf_tex_handoff(&dev, cmd, VK_NULL_HANDLE, 0ull, 6ull, VK_NULL_HANDLE) ==
           VK_ERROR_INITIALIZATION_FAILED);
    assert(gm_sdma_blit_submit_buf_tex_handoff(&dev, cmd, tsem, 5ull, 6ull, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(mv.submit_calls == 1u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

typedef enum {
    DS_OP_COPY_BUF = 1,
    DS_OP_BARRIER  = 2,
    DS_OP_B2I      = 3,
    DS_OP_I2B      = 4,
} ds_op_kind_t;

typedef struct {
    ds_op_kind_t       ops[16];
    uint32_t           op_count;
    VkBuffer           last_copy_src;
    VkBuffer           last_copy_dst;
    VkBufferCopy       last_copy;
    VkBufferCopy       copy_regions[32];
    uint32_t           copy_region_count;
    VkPipelineStageFlags last_bar_src_stage;
    VkPipelineStageFlags last_bar_dst_stage;
    VkAccessFlags      last_bar_src_access;
    VkAccessFlags      last_bar_dst_access;
    VkBuffer           last_img_buf;
    VkBufferImageCopy  last_bic;
} ds_trace_t;

static ds_trace_t g_ds_trace;

static void ds_trace_reset(void) {
    memset(&g_ds_trace, 0, sizeof(g_ds_trace));
}

static VKAPI_ATTR void VKAPI_CALL ds_rec_copy_buf(VkCommandBuffer cmd,
                                                  VkBuffer src, VkBuffer dst,
                                                  uint32_t count, const VkBufferCopy *regions) {
    (void)cmd;
    assert(count >= 1u && regions != NULL);
    assert(g_ds_trace.op_count < 16u);
    g_ds_trace.ops[g_ds_trace.op_count++] = DS_OP_COPY_BUF;
    g_ds_trace.last_copy_src = src;
    g_ds_trace.last_copy_dst = dst;
    g_ds_trace.last_copy = regions[0];
    for (uint32_t i = 0u; i < count && g_ds_trace.copy_region_count < 32u; ++i) {
        g_ds_trace.copy_regions[g_ds_trace.copy_region_count++] = regions[i];
    }
}

static VKAPI_ATTR void VKAPI_CALL ds_rec_barrier(VkCommandBuffer cmd,
                                                 VkPipelineStageFlags srcStage,
                                                 VkPipelineStageFlags dstStage,
                                                 VkDependencyFlags flags,
                                                 uint32_t memCount, const VkMemoryBarrier *memBars,
                                                 uint32_t bufCount, const VkBufferMemoryBarrier *bufBars,
                                                 uint32_t imgCount, const VkImageMemoryBarrier *imgBars) {
    (void)cmd; (void)flags; (void)bufCount; (void)bufBars; (void)imgCount; (void)imgBars;
    assert(memCount == 1u && memBars != NULL);
    assert(g_ds_trace.op_count < 16u);
    g_ds_trace.ops[g_ds_trace.op_count++] = DS_OP_BARRIER;
    g_ds_trace.last_bar_src_stage = srcStage;
    g_ds_trace.last_bar_dst_stage = dstStage;
    g_ds_trace.last_bar_src_access = memBars[0].srcAccessMask;
    g_ds_trace.last_bar_dst_access = memBars[0].dstAccessMask;
}

static VKAPI_ATTR void VKAPI_CALL ds_rec_b2i(VkCommandBuffer cmd,
                                             VkBuffer src, VkImage dst, VkImageLayout lay,
                                             uint32_t count, const VkBufferImageCopy *regions) {
    (void)cmd; (void)dst; (void)lay;
    assert(count == 1u && regions != NULL);
    assert(g_ds_trace.op_count < 16u);
    g_ds_trace.ops[g_ds_trace.op_count++] = DS_OP_B2I;
    g_ds_trace.last_img_buf = src;
    g_ds_trace.last_bic = regions[0];
}

static VKAPI_ATTR void VKAPI_CALL ds_rec_i2b(VkCommandBuffer cmd,
                                             VkImage src, VkImageLayout lay, VkBuffer dst,
                                             uint32_t count, const VkBufferImageCopy *regions) {
    (void)cmd; (void)src; (void)lay;
    assert(count == 1u && regions != NULL);
    assert(g_ds_trace.op_count < 16u);
    g_ds_trace.ops[g_ds_trace.op_count++] = DS_OP_I2B;
    g_ds_trace.last_img_buf = dst;
    g_ds_trace.last_bic = regions[0];
}

typedef struct {
    VkBuffer buf;
    uint64_t offset;
    uint64_t force_size; /* 0 => honor requested size rounded up to 4 */
    bool     fail_oom;
    uint32_t calls;
    uint64_t last_req_size;
} ds_scratch_mock_t;

static bool ds_scratch_alloc_cb(void *ctx, uint64_t size, gm_sdma_scratch_slice_t *out) {
    ds_scratch_mock_t *m = (ds_scratch_mock_t *)ctx;
    m->calls++;
    m->last_req_size = size;
    if (m->fail_oom) return false;
    out->buf = m->buf;
    out->offset = m->offset;
    out->size = m->force_size ? m->force_size : ((size + 3ull) & ~3ull);
    return true;
}

static void test_depth_stencil_bpp_view_aspect_and_unaligned_staging(void) {
    /* 1. Core gm_tex_copy_bpp and gm_tex_blit_copy_aspect unit checks. */
    assert(gm_tex_copy_bpp(VK_FORMAT_D32_SFLOAT_S8_UINT, 8u, VK_IMAGE_ASPECT_STENCIL_BIT) == 1u);
    assert(gm_tex_copy_bpp(VK_FORMAT_D32_SFLOAT_S8_UINT, 8u, VK_IMAGE_ASPECT_DEPTH_BIT) == 4u);
    assert(gm_tex_copy_bpp(VK_FORMAT_S8_UINT, 1u, VK_IMAGE_ASPECT_STENCIL_BIT) == 1u);
    assert(gm_tex_copy_bpp(VK_FORMAT_D16_UNORM, 2u, VK_IMAGE_ASPECT_DEPTH_BIT) == 2u);
    assert(gm_tex_copy_bpp(VK_FORMAT_D32_SFLOAT, 4u, VK_IMAGE_ASPECT_DEPTH_BIT) == 4u);
    assert(gm_tex_copy_bpp(VK_FORMAT_R8G8B8A8_UNORM, 4u, VK_IMAGE_ASPECT_COLOR_BIT) == 4u);

    /* X32_Stencil8 view without explicit stencil option resolves STENCIL aspect (not DEPTH/COLOR). */
    assert(gm_tex_blit_copy_aspect(GM_PF_X32_Stencil8, VK_IMAGE_ASPECT_DEPTH_BIT, false, false) ==
           VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_X32_Stencil8, 0u, false, false) ==
           VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_Depth32Float_Stencil8, VK_IMAGE_ASPECT_DEPTH_BIT, false, true) ==
           VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_Depth32Float_Stencil8, VK_IMAGE_ASPECT_DEPTH_BIT, true, false) ==
           VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_Stencil8, VK_IMAGE_ASPECT_STENCIL_BIT, false, false) ==
           VK_IMAGE_ASPECT_STENCIL_BIT);

    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.cmd_copy_buffer = ds_rec_copy_buf;
    vk.cmd_pipeline_barrier = ds_rec_barrier;
    vk.cmd_copy_buffer_to_image = ds_rec_b2i;
    vk.cmd_copy_image_to_buffer = ds_rec_i2b;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x8001u;
    const VkBuffer userBuf = (VkBuffer)(uintptr_t)0x8101u;
    const VkBuffer scratchBuf = (VkBuffer)(uintptr_t)0x8201u;
    const VkImage dsImg = (VkImage)(uintptr_t)0x8301u;
    const gm_sdma_blit_caps_t caps = gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);

    ds_scratch_mock_t sm = { .buf = scratchBuf, .offset = 64ull, .fail_oom = false };
    gm_sdma_buf_tex_plan_t plan;
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    /* 2. Depth32Float_Stencil8 stencil-only (1 B): tight & non-tight bytesPerRow even with raw bpp=8. */
    gm_sdma_buf_tex_req_t d32s8_s_tight = {
        .dir = GM_SDMA_DIR_BUF_TO_TEX,
        .buf = userBuf, .buf_off = 0ull, .buf_len = 85ull, /* 17 * 5 * 1 B exact */
        .bytes_per_row = 17u, .bytes_per_image = 0u,
        .img = dsImg, .img_vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT,
        .img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .aspect_mask = VK_IMAGE_ASPECT_STENCIL_BIT,
        .width = 17u, .height = 5u, .depth = 1u, .bpp = 8u, .block_dim = 1u, .sample_count = 1u,
        .is_depth_stencil = true,
        .scratch_alloc = ds_scratch_alloc_cb, .scratch_ctx = &sm,
    };
    ds_trace_reset();
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d32s8_s_tight, NULL, NULL, &stats, &plan));
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && !plan.needs_ds_align_staging);
    assert(plan.total_bytes == 85ull && sm.calls == 0u);
    assert(g_ds_trace.op_count == 1u && g_ds_trace.ops[0] == DS_OP_B2I);
    assert(g_ds_trace.last_bic.bufferRowLength == 17u);
    assert(g_ds_trace.last_bic.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);

    gm_sdma_buf_tex_req_t d32s8_s_padded = d32s8_s_tight;
    d32s8_s_padded.bytes_per_row = 32u;
    d32s8_s_padded.buf_len = 4ull * 32ull + 17ull; /* 145 B exact tight last row */
    ds_trace_reset();
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d32s8_s_padded, NULL, NULL, &stats, &plan));
    assert(plan.total_bytes == 145ull && g_ds_trace.last_bic.bufferRowLength == 32u);

    /* 3. Depth32Float_Stencil8 depth-only (4 B): tight & non-tight bytesPerRow with raw bpp=8. */
    gm_sdma_buf_tex_req_t d32s8_d_tight = {
        .dir = GM_SDMA_DIR_TEX_TO_BUF,
        .buf = userBuf, .buf_off = 0ull, .buf_len = 160ull, /* 10 * 4 * 4 B exact */
        .bytes_per_row = 40u, .bytes_per_image = 0u,
        .img = dsImg, .img_vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT,
        .img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .aspect_mask = VK_IMAGE_ASPECT_DEPTH_BIT,
        .width = 10u, .height = 4u, .depth = 1u, .bpp = 8u, .block_dim = 1u, .sample_count = 1u,
        .is_depth_stencil = true,
        .scratch_alloc = ds_scratch_alloc_cb, .scratch_ctx = &sm,
    };
    ds_trace_reset();
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d32s8_d_tight, NULL, NULL, &stats, &plan));
    assert(plan.total_bytes == 160ull && !plan.needs_ds_align_staging && sm.calls == 0u);
    assert(g_ds_trace.op_count == 1u && g_ds_trace.ops[0] == DS_OP_I2B);
    assert(g_ds_trace.last_bic.bufferRowLength == 10u);

    gm_sdma_buf_tex_req_t d32s8_d_padded = d32s8_d_tight;
    d32s8_d_padded.bytes_per_row = 64u;
    d32s8_d_padded.buf_len = 3ull * 64ull + 40ull; /* 232 B */
    ds_trace_reset();
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d32s8_d_padded, NULL, NULL, &stats, &plan));
    assert(plan.total_bytes == 232ull && g_ds_trace.last_bic.bufferRowLength == 16u);

    /* 4. Stencil8 unaligned offsets (1 and 3) in BOTH directions: staged through 4B-aligned scratch. */
    const uint64_t stencil_offs[2] = { 1ull, 3ull };
    for (uint32_t k = 0u; k < 2u; ++k) {
        const uint64_t off = stencil_offs[k];
        gm_sdma_buf_tex_req_t s8_b2t = {
            .dir = GM_SDMA_DIR_BUF_TO_TEX,
            .buf = userBuf, .buf_off = off, .buf_len = off + 15ull,
            .bytes_per_row = 5u, .bytes_per_image = 0u,
            .img = dsImg, .img_vk_fmt = VK_FORMAT_S8_UINT,
            .img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .aspect_mask = VK_IMAGE_ASPECT_STENCIL_BIT,
            .width = 5u, .height = 3u, .depth = 1u, .bpp = 1u, .block_dim = 1u, .sample_count = 1u,
            .is_depth_stencil = true,
            .scratch_alloc = ds_scratch_alloc_cb, .scratch_ctx = &sm,
        };
        ds_trace_reset();
        sm.calls = 0u;
        assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &s8_b2t, NULL, NULL, &stats, &plan));
        assert(plan.needs_ds_align_staging && plan.total_bytes == 15ull && sm.calls == 1u);
        assert(g_ds_trace.op_count == 3u);
        assert(g_ds_trace.ops[0] == DS_OP_COPY_BUF);
        assert(g_ds_trace.ops[1] == DS_OP_BARRIER);
        assert(g_ds_trace.ops[2] == DS_OP_B2I);
        assert(g_ds_trace.last_copy_src == userBuf && g_ds_trace.last_copy_dst == scratchBuf);
        assert(g_ds_trace.last_copy.srcOffset == off && g_ds_trace.last_copy.dstOffset == sm.offset);
        assert(g_ds_trace.last_copy.size == 15ull);
        assert(g_ds_trace.last_bar_src_stage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
               g_ds_trace.last_bar_dst_stage == VK_PIPELINE_STAGE_TRANSFER_BIT);
        assert(g_ds_trace.last_bar_src_access == VK_ACCESS_TRANSFER_WRITE_BIT &&
               g_ds_trace.last_bar_dst_access == VK_ACCESS_TRANSFER_READ_BIT);
        assert(g_ds_trace.last_img_buf == scratchBuf);
        assert(g_ds_trace.last_bic.bufferOffset == sm.offset && (g_ds_trace.last_bic.bufferOffset & 3ull) == 0ull);
        assert(g_ds_trace.last_bic.bufferRowLength == 5u);

        /* Symmetric TEX_TO_BUF direction: I2B -> barrier -> COPY_BUF back to unaligned user offset. */
        gm_sdma_buf_tex_req_t s8_t2b = s8_b2t;
        s8_t2b.dir = GM_SDMA_DIR_TEX_TO_BUF;
        s8_t2b.img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ds_trace_reset();
        sm.calls = 0u;
        assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &s8_t2b, NULL, NULL, &stats, &plan));
        assert(plan.needs_ds_align_staging && sm.calls == 1u);
        assert(g_ds_trace.op_count == 3u);
        assert(g_ds_trace.ops[0] == DS_OP_I2B);
        assert(g_ds_trace.ops[1] == DS_OP_BARRIER);
        assert(g_ds_trace.ops[2] == DS_OP_COPY_BUF);
        assert(g_ds_trace.last_img_buf == scratchBuf);
        assert(g_ds_trace.last_bic.bufferOffset == sm.offset && (g_ds_trace.last_bic.bufferOffset & 3ull) == 0ull);
        assert(g_ds_trace.last_copy_src == scratchBuf && g_ds_trace.last_copy_dst == userBuf);
        assert(g_ds_trace.last_copy.srcOffset == sm.offset && g_ds_trace.last_copy.dstOffset == off);
        assert(g_ds_trace.last_copy.size == 15ull);
    }

    /* 4b. Strided Stencil8 TEX_TO_BUF at unaligned offset=3 copies only active row bytes,
     * preserving caller's inter-row padding instead of clobbering it with scratch garbage. */
    gm_sdma_buf_tex_req_t s8_t2b_strided = {
        .dir = GM_SDMA_DIR_TEX_TO_BUF,
        .buf = userBuf, .buf_off = 3ull, .buf_len = 3ull + 2ull * 16ull + 5ull,
        .bytes_per_row = 16u, .bytes_per_image = 0u,
        .img = dsImg, .img_vk_fmt = VK_FORMAT_S8_UINT,
        .img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .aspect_mask = VK_IMAGE_ASPECT_STENCIL_BIT,
        .width = 5u, .height = 3u, .depth = 1u, .bpp = 1u, .block_dim = 1u, .sample_count = 1u,
        .is_depth_stencil = true,
        .scratch_alloc = ds_scratch_alloc_cb, .scratch_ctx = &sm,
    };
    ds_trace_reset();
    sm.calls = 0u;
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &s8_t2b_strided, NULL, NULL, &stats, &plan));
    assert(plan.needs_ds_align_staging && plan.total_bytes == 37ull && sm.calls == 1u);
    assert(g_ds_trace.op_count == 3u && g_ds_trace.ops[0] == DS_OP_I2B && g_ds_trace.ops[2] == DS_OP_COPY_BUF);
    assert(g_ds_trace.copy_region_count == 3u);
    for (uint32_t r = 0u; r < 3u; ++r) {
        assert(g_ds_trace.copy_regions[r].srcOffset == sm.offset + (uint64_t)r * 16ull);
        assert(g_ds_trace.copy_regions[r].dstOffset == 3ull + (uint64_t)r * 16ull);
        assert(g_ds_trace.copy_regions[r].size == 5ull);
    }

    /* 5. Depth16Unorm at offset=2 (2B aligned, not 4B aligned) in both directions. */
    gm_sdma_buf_tex_req_t d16 = {
        .dir = GM_SDMA_DIR_BUF_TO_TEX,
        .buf = userBuf, .buf_off = 2ull, .buf_len = 2ull + 30ull,
        .bytes_per_row = 10u, .bytes_per_image = 0u,
        .img = dsImg, .img_vk_fmt = VK_FORMAT_D16_UNORM,
        .img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .aspect_mask = VK_IMAGE_ASPECT_DEPTH_BIT,
        .width = 5u, .height = 3u, .depth = 1u, .bpp = 2u, .block_dim = 1u, .sample_count = 1u,
        .is_depth_stencil = true,
        .scratch_alloc = ds_scratch_alloc_cb, .scratch_ctx = &sm,
    };
    ds_trace_reset();
    sm.calls = 0u;
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d16, NULL, NULL, &stats, &plan));
    assert(plan.needs_ds_align_staging && plan.total_bytes == 30ull && sm.calls == 1u);
    assert(g_ds_trace.op_count == 3u && g_ds_trace.ops[0] == DS_OP_COPY_BUF && g_ds_trace.ops[2] == DS_OP_B2I);
    assert(g_ds_trace.last_bic.bufferRowLength == 5u);

    /* 6. Non-zero base rdna4VkOffset (including host_only NoCopy buffers!):
     * base=2 + metal_off=0 -> total=2 (staged!); base=1 + metal_off=3 -> total=4 (direct!). */
    gm_sdma_buf_tex_req_t base_unaligned = d16;
    base_unaligned.buf_off = 2ull + 0ull; /* rdna4VkOffset=2, metal_off=0 */
    base_unaligned.buf_len = 2ull + 64ull;
    base_unaligned.host_only = true;
    ds_trace_reset();
    sm.calls = 0u;
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &base_unaligned, NULL, NULL, &stats, &plan));
    assert(plan.reason == GM_SDMA_REASON_HOST_ONLY && plan.needs_ds_align_staging && sm.calls == 1u);
    assert(g_ds_trace.op_count == 3u && g_ds_trace.ops[2] == DS_OP_B2I);

    gm_sdma_buf_tex_req_t base_cancels = d16;
    base_cancels.buf_off = 1ull + 3ull; /* rdna4VkOffset=1, metal_off=3 => total=4 (aligned!) */
    base_cancels.buf_len = 1ull + 64ull;
    ds_trace_reset();
    sm.calls = 0u;
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &base_cancels, NULL, NULL, &stats, &plan));
    assert(!plan.needs_ds_align_staging && sm.calls == 0u);
    assert(g_ds_trace.op_count == 1u && g_ds_trace.ops[0] == DS_OP_B2I);
    assert(g_ds_trace.last_bic.bufferOffset == 4ull);

    /* 7. X32_Stencil8 view copy with aspect_mask=STENCIL_BIT stages even if is_depth_stencil=false. */
    gm_sdma_buf_tex_req_t x32_view = {
        .dir = GM_SDMA_DIR_TEX_TO_BUF,
        .buf = userBuf, .buf_off = 5ull, .buf_len = 5ull + 12ull,
        .bytes_per_row = 4u, .bytes_per_image = 0u,
        .img = dsImg, .img_vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT,
        .img_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .aspect_mask = gm_tex_blit_copy_aspect(GM_PF_X32_Stencil8, VK_IMAGE_ASPECT_DEPTH_BIT, false, false),
        .width = 4u, .height = 3u, .depth = 1u,
        .bpp = gm_tex_copy_bpp(VK_FORMAT_D32_SFLOAT_S8_UINT, 8u, VK_IMAGE_ASPECT_STENCIL_BIT),
        .block_dim = 1u, .sample_count = 1u,
        .is_depth_stencil = false,
        .scratch_alloc = ds_scratch_alloc_cb, .scratch_ctx = &sm,
    };
    ds_trace_reset();
    sm.calls = 0u;
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &x32_view, NULL, NULL, &stats, &plan));
    assert(plan.needs_ds_align_staging && plan.total_bytes == 12ull && sm.calls == 1u);
    assert(g_ds_trace.op_count == 3u && g_ds_trace.ops[0] == DS_OP_I2B && g_ds_trace.ops[2] == DS_OP_COPY_BUF);
    assert(g_ds_trace.last_bic.imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);

    /* 8. Scratch OOM (callback failure, missing callback, or misaligned scratch) fails closed with -ENOMEM. */
    memset(&cb, 0, sizeof(cb));
    sm.fail_oom = true;
    sm.calls = 0u;
    ds_trace_reset();
    const uint64_t rej_before = stats.rejected_copies;
    assert(!gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d16, NULL, NULL, &stats, &plan));
    assert(sm.calls == 1u && g_ds_trace.op_count == 0u);
    assert(cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ENOMEM);
    assert(stats.rejected_copies == rej_before + 1ull);

    memset(&cb, 0, sizeof(cb));
    sm.fail_oom = false;
    sm.offset = 2ull; /* misaligned scratch returned by broken allocator must fail closed */
    ds_trace_reset();
    assert(!gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &d16, NULL, NULL, &stats, &plan));
    assert(g_ds_trace.op_count == 0u && cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ENOMEM);

    memset(&cb, 0, sizeof(cb));
    gm_sdma_buf_tex_req_t no_alloc = d16;
    no_alloc.scratch_alloc = NULL;
    ds_trace_reset();
    assert(!gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &no_alloc, NULL, NULL, &stats, &plan));
    assert(g_ds_trace.op_count == 0u && cb.status == GM_CB_STATUS_ERROR && cb.error_code == -ENOMEM);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_dcc_depth_guard_and_4b_pitched_boundaries(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    vk.cmd_copy_buffer = ds_rec_copy_buf;
    vk.cmd_pipeline_barrier = ds_rec_barrier;
    vk.cmd_copy_buffer_to_image = ds_rec_b2i;
    vk.cmd_copy_image_to_buffer = ds_rec_i2b;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_cb_state_t cb;
    memset(&cb, 0, sizeof(cb));
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x9001u;
    const VkBuffer userBuf = (VkBuffer)(uintptr_t)0x9101u;
    const VkBuffer scratchBuf = (VkBuffer)(uintptr_t)0x9201u;
    const VkImage img = (VkImage)(uintptr_t)0x9301u;
    const gm_sdma_blit_caps_t caps =
        gm_sdma_blit_caps_from_device(&dev, GARNET_SDMA_RING_F_KERNEL_ASYNC, false);

    ds_scratch_mock_t sm = { .buf = scratchBuf, .offset = 64ull, .fail_oom = false };
    gm_sdma_buf_tex_plan_t plan;
    gm_sdma_blit_stats_t stats;
    memset(&stats, 0, sizeof(stats));

    /* 1. DCC depth/stencil iron-rule guard: EVERY Vulkan depth/stencil format (including
     * >= 1 MiB and > 16 MiB copies, with or without img_has_dcc / is_depth_stencil / aspect_mask)
     * MUST fail closed to INLINE_FALLBACK and NEVER invoke async_fn. */
    const struct {
        VkFormat           fmt;
        VkImageAspectFlags aspect;
        uint32_t           raw_bpp;
    } ds_fmts[] = {
        { VK_FORMAT_D16_UNORM,           VK_IMAGE_ASPECT_DEPTH_BIT,   2u },
        { VK_FORMAT_X8_D24_UNORM_PACK32, VK_IMAGE_ASPECT_DEPTH_BIT,   4u },
        { VK_FORMAT_D32_SFLOAT,          VK_IMAGE_ASPECT_DEPTH_BIT,   4u },
        { VK_FORMAT_S8_UINT,             VK_IMAGE_ASPECT_STENCIL_BIT, 1u },
        { VK_FORMAT_D16_UNORM_S8_UINT,   VK_IMAGE_ASPECT_DEPTH_BIT,   4u },
        { VK_FORMAT_D24_UNORM_S8_UINT,   VK_IMAGE_ASPECT_DEPTH_BIT,   4u },
        { VK_FORMAT_D32_SFLOAT_S8_UINT,  VK_IMAGE_ASPECT_DEPTH_BIT,   8u },
        { VK_FORMAT_D32_SFLOAT_S8_UINT,  VK_IMAGE_ASPECT_STENCIL_BIT, 8u },
    };
    for (uint32_t i = 0u; i < (uint32_t)(sizeof(ds_fmts) / sizeof(ds_fmts[0])); ++i) {
        assert(gm_sdma_vk_fmt_is_depth_stencil(ds_fmts[i].fmt));
        for (uint32_t dir = 0u; dir < 2u; ++dir) {
            /* Case A: explicit img_has_dcc=true, is_depth_stencil=true, 2048x2048 (>= 4 MiB). */
            gm_sdma_buf_tex_req_t req = {
                .dir = (dir == 0u) ? GM_SDMA_DIR_BUF_TO_TEX : GM_SDMA_DIR_TEX_TO_BUF,
                .buf = userBuf, .buf_off = 0ull, .buf_len = 64ull << 20,
                .bytes_per_row = 0u, .bytes_per_image = 0u,
                .img = img, .img_vk_fmt = ds_fmts[i].fmt,
                .img_layout = (dir == 0u) ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                                          : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .aspect_mask = ds_fmts[i].aspect,
                .width = 2048u, .height = 2048u, .depth = 1u,
                .bpp = ds_fmts[i].raw_bpp, .block_dim = 1u, .sample_count = 1u,
                .is_depth_stencil = true, .img_has_dcc = true,
            };
            bt_async_rec_t rec = { .calls = 0u, .total_rows = 0u, .fail_at = -1 };
            ds_trace_reset();
            assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &req,
                                               test_bt_async_cb, &rec, &stats, &plan));
            assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK);
            assert(plan.reason == GM_SDMA_REASON_UNSUPPORTED_IMG);
            assert(!plan.needs_timeline_handoff && rec.calls == 0u);
            assert(g_ds_trace.op_count == 1u);
            assert(g_ds_trace.ops[0] == ((dir == 0u) ? DS_OP_B2I : DS_OP_I2B));

            /* Case B: caller forgets is_depth_stencil AND aspect_mask (format-only guard!). */
            gm_sdma_buf_tex_req_t fmt_only = req;
            fmt_only.is_depth_stencil = false;
            fmt_only.aspect_mask = 0u;
            fmt_only.img_has_dcc = true;
            fmt_only.buf_off = 2ull; /* Must also trigger DS 4B alignment staging! */
            fmt_only.scratch_alloc = ds_scratch_alloc_cb;
            fmt_only.scratch_ctx = &sm;
            rec.calls = 0u;
            sm.calls = 0u;
            ds_trace_reset();
            assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &fmt_only,
                                               test_bt_async_cb, &rec, &stats, &plan));
            assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK);
            assert(plan.reason == GM_SDMA_REASON_UNSUPPORTED_IMG);
            assert(plan.needs_ds_align_staging && sm.calls == 1u);
            assert(!plan.needs_timeline_handoff && rec.calls == 0u);
            assert(g_ds_trace.op_count == 3u);
        }
    }
    assert(!gm_sdma_vk_fmt_is_depth_stencil(VK_FORMAT_R8G8B8A8_UNORM));
    assert(!gm_sdma_vk_fmt_is_depth_stencil(VK_FORMAT_B8G8R8A8_UNORM));
    assert(!gm_sdma_vk_fmt_is_depth_stencil(VK_FORMAT_UNDEFINED));

    /* 2. 4B-aligned pitched copy bounds, stride divisibility, and overflow guards. */
    gm_sdma_buf_tex_req_t pitched = {
        .dir = GM_SDMA_DIR_BUF_TO_TEX,
        .buf = userBuf, .buf_off = 4ull, .buf_len = 64ull << 20,
        .bytes_per_row = 4096u, .bytes_per_image = 0u,
        .img = img, .img_vk_fmt = VK_FORMAT_R8G8B8A8_UNORM,
        .img_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .aspect_mask = VK_IMAGE_ASPECT_COLOR_BIT,
        .width = 512u, .height = 512u, .depth = 1u,
        .bpp = 4u, .block_dim = 1u, .sample_count = 1u,
    };
    plan = gm_sdma_blit_plan_buf_tex(&caps, &pitched);
    assert(plan.route == GM_SDMA_ROUTE_ASYNC_SDMA && plan.reason == GM_SDMA_REASON_OK);
    assert(plan.row_stride_bytes == 4096ull);
    /* Exact tight last row: 511 * 4096 + 512 * 4 = 2095104 B. */
    assert(plan.total_bytes == 511ull * 4096ull + 2048ull);
    pitched.buf_len = 4ull + plan.total_bytes;
    assert(gm_sdma_blit_plan_buf_tex(&caps, &pitched).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    pitched.buf_len -= 1ull;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &pitched);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* Non-4B-aligned row stride on 1B/2B formats stays off ASYNC_SDMA (GM_SDMA_REASON_UNALIGNED). */
    gm_sdma_buf_tex_req_t pitch_1b = pitched;
    pitch_1b.buf_off = 0ull; pitch_1b.buf_len = 64ull << 20;
    pitch_1b.img_vk_fmt = VK_FORMAT_R8_UNORM; pitch_1b.bpp = 1u;
    pitch_1b.width = 1024u; pitch_1b.height = 1025u; pitch_1b.bytes_per_row = 1025u;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &pitch_1b);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_UNALIGNED);

    gm_sdma_buf_tex_req_t pitch_2b = pitch_1b;
    pitch_2b.img_vk_fmt = VK_FORMAT_R16_UNORM; pitch_2b.bpp = 2u;
    pitch_2b.width = 513u; pitch_2b.height = 1024u; pitch_2b.bytes_per_row = 1026u;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &pitch_2b);
    assert(plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK && plan.reason == GM_SDMA_REASON_UNALIGNED);

    /* Non-divisible bytes_per_row (bpp=4, bpr=10) rejects -ERANGE instead of truncating bufferRowLength. */
    gm_sdma_buf_tex_req_t bad_bpr = pitched;
    bad_bpr.buf_len = 64ull << 20;
    bad_bpr.width = 2u; bad_bpr.height = 2u; bad_bpr.bytes_per_row = 10u;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &bad_bpr);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* Non-divisible 3D bytes_per_image rejects -ERANGE instead of truncating bufferImageHeight. */
    gm_sdma_buf_tex_req_t bad_bpi = pitched;
    bad_bpi.buf_len = 64ull << 20;
    bad_bpi.is_3d = true; bad_bpi.width = 16u; bad_bpi.height = 16u; bad_bpi.depth = 2u;
    bad_bpi.bytes_per_row = 64u; bad_bpi.bytes_per_image = 64u * 16u + 4u;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &bad_bpi);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* 3D with bytes_per_row==0 and explicit bytes_per_image computes exact bufferImageHeight. */
    gm_sdma_buf_tex_req_t bpi_no_bpr = pitched;
    bpi_no_bpr.buf_off = 0ull; bpi_no_bpr.buf_len = 64ull << 20;
    bpi_no_bpr.is_3d = true; bpi_no_bpr.width = 16u; bpi_no_bpr.height = 16u; bpi_no_bpr.depth = 2u;
    bpi_no_bpr.bytes_per_row = 0u; bpi_no_bpr.bytes_per_image = 64u * 20u; /* 20 rows per slice */
    ds_trace_reset();
    assert(gm_sdma_blit_record_buf_tex(&dev, &cb, cmd, &caps, &bpi_no_bpr, NULL, NULL, &stats, &plan));
    assert(g_ds_trace.last_bic.bufferImageHeight == 20u);

    /* uint32_t bufferRowLength / bufferImageHeight overflow rejects -ERANGE. */
    gm_sdma_buf_tex_req_t ovf_bpr = pitched;
    ovf_bpr.bytes_per_row = ((uint64_t)UINT32_MAX + 1ull) * 4ull;
    ovf_bpr.buf_len = UINT64_MAX;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &ovf_bpr);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    gm_sdma_buf_tex_req_t ovf_bpi = pitched;
    ovf_bpi.is_3d = true; ovf_bpi.width = 4u; ovf_bpi.height = 4u; ovf_bpi.depth = 2u;
    ovf_bpi.bytes_per_row = 16u;
    ovf_bpi.bytes_per_image = ((uint64_t)UINT32_MAX + 1ull) * 16ull;
    ovf_bpi.buf_len = UINT64_MAX;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &ovf_bpi);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    /* Signed int32 origin_y/origin_z overflow and non-3D depth>1 reject cleanly. */
    gm_sdma_buf_tex_req_t ovf_oy = pitched;
    ovf_oy.origin_y = INT32_MAX - 1; ovf_oy.height = 4u;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &ovf_oy);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -ERANGE);

    gm_sdma_buf_tex_req_t bad_2d_depth = pitched;
    bad_2d_depth.is_3d = false; bad_2d_depth.depth = 2u;
    plan = gm_sdma_blit_plan_buf_tex(&caps, &bad_2d_depth);
    assert(plan.route == GM_SDMA_ROUTE_REJECT && plan.err_code == -EINVAL);

    /* 3. Buffer-to-buffer 4B boundary and UINT64_MAX overflow edges. */
    gm_sdma_copy_req_t c = {
        .src = userBuf, .src_off = 0ull, .src_len = 64ull << 20,
        .dst = scratchBuf, .dst_off = 0ull, .dst_len = 64ull << 20,
        .copy_size = GM_SDMA_BLIT_ASYNC_MIN_BYTES,
    };
    assert(gm_sdma_blit_plan_copy(&caps, &c).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    for (uint64_t delta = 1ull; delta <= 3ull; ++delta) {
        c.copy_size = GM_SDMA_BLIT_ASYNC_MIN_BYTES + delta;
        assert(gm_sdma_blit_plan_copy(&caps, &c).reason == GM_SDMA_REASON_UNALIGNED);
    }
    c.copy_size = GM_SDMA_BLIT_ASYNC_MIN_BYTES + 4ull;
    assert(gm_sdma_blit_plan_copy(&caps, &c).route == GM_SDMA_ROUTE_ASYNC_SDMA);
    c.src_off = UINT64_MAX - 4ull; c.src_len = UINT64_MAX;
    assert(gm_sdma_blit_plan_copy(&caps, &c).err_code == -ERANGE);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_transfer_queue_discovery_and_killswitch();
    test_routing_segmentation_and_edges();
    test_transfer_queue_caps_and_timeline_sync();
    test_buf_tex_async_routing_and_timeline_handoff();
    test_depth_stencil_bpp_view_aspect_and_unaligned_staging();
    test_dcc_depth_guard_and_4b_pitched_boundaries();
    printf("PASS test-core-sdma-blit\n");
    return 0;
}
