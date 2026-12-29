/*
 * test-core-command-sched.c - Linux ASan+UBSan Mock-VkDevice suite for
 * core/gm_command_sched.c:
 * 4-deep bounded multi-CB pipelining & serial-queue kill-switch, submit-time
 * superseded dispCopyVk elision, strict FIFO completion, CB-scoped Managed dirty
 * upload filtering vs fail-closed indirect global drain, queue-scoped upload
 * barriers, NoCopy read-only writeback refusal, and
 * deferred IOSurface publication for both linear and copy-back surfaces.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mock_vk_device.h"
#include "GarnetNativeABI.h"
#include "core/gm_command_sched.h"
#include "core/gm_render_compute_encode.h"
#include "core/gm_texture_format.h"

static void test_pipelining_fifo_and_superseded_dispcopy(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);

    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);
    assert(sched.max_inflight == 16u);

    gm_cb_state_t cbs[17];
    for (int i = 0; i < 17; ++i) {
        gm_cb_state_init(&cbs[i], (uint64_t)(i + 1), (VkCommandBuffer)(uintptr_t)(0x5000 + i));
    }

    /* CB 0 & CB 1 target the same display surface sid=42; CB 1 supersedes CB 0's dispCopyVk. */
    cbs[0].has_disp_copy = true;
    cbs[0].disp_sid = 42u;
    cbs[0].disp_commit_order = 10ull;
    cbs[0].disp_copy_cmd = (VkCommandBuffer)(uintptr_t)0x6001u;

    cbs[1].has_disp_copy = true;
    cbs[1].disp_sid = 42u;
    cbs[1].disp_commit_order = 11ull;
    cbs[1].disp_copy_cmd = (VkCommandBuffer)(uintptr_t)0x6002u;

    assert(gm_cmd_sched_submit(&sched, &cbs[0]) == VK_SUCCESS);
    assert(gm_cmd_sched_submit(&sched, &cbs[1]) == VK_SUCCESS);
    assert(cbs[0].disp_copy_superseded && sched.disp_copies_elided == 1ull);
    for (int i = 2; i < 16; ++i) {
        assert(gm_cmd_sched_submit(&sched, &cbs[i]) == VK_SUCCESS);
    }
    /* 17th concurrent CB hits 16-deep non-WS cap -> VK_NOT_READY. */
    assert(gm_cmd_sched_submit(&sched, &cbs[16]) == VK_NOT_READY);

    /* Strict FIFO completion order across all 16 in-flight slots. */
    for (int i = 0; i < 16; ++i) {
        gm_cb_state_t *done = gm_cmd_sched_complete_next_fifo(&sched);
        assert(done == &cbs[i] && done->status == GM_CB_STATUS_COMPLETED);
    }
    assert(gm_cmd_sched_complete_next_fifo(&sched) == NULL);

    for (int i = 0; i < 17; ++i) gm_cb_state_destroy(&cbs[i]);
    gm_cmd_sched_destroy(&sched);

    /* WindowServer device caps pipelining at 8-deep (for multi-head 240Hz + 160Hz cadence). */
    dev.is_ws = true;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);
    assert(sched.max_inflight == 8u);
    gm_cb_state_t wscbs[9];
    for (int i = 0; i < 9; ++i) {
        gm_cb_state_init(&wscbs[i], (uint64_t)(100 + i), (VkCommandBuffer)(uintptr_t)(0x5500 + i));
    }
    for (int i = 0; i < 8; ++i) {
        assert(gm_cmd_sched_submit(&sched, &wscbs[i]) == VK_SUCCESS);
    }
    assert(gm_cmd_sched_submit(&sched, &wscbs[8]) == VK_NOT_READY);
    for (int i = 0; i < 8; ++i) {
        assert(gm_cmd_sched_complete_next_fifo(&sched) == &wscbs[i]);
    }
    for (int i = 0; i < 9; ++i) gm_cb_state_destroy(&wscbs[i]);
    gm_cmd_sched_destroy(&sched);
    dev.is_ws = false;

    /* Serial-queue kill-switch forces depth 1. */
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, true) == VK_SUCCESS);
    assert(sched.max_inflight == 1u);
    gm_cmd_sched_destroy(&sched);

    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_cb_scoped_managed_filter_and_gfx12_dst_stage(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    gm_managed_buf_t b_touched, b_untouched;
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b_touched) == VK_SUCCESS);
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b_untouched) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b_touched, mv.mock_clock_ns) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b_untouched, mv.mock_clock_ns) == VK_SUCCESS);
    assert(gm_managed_did_modify_range(&mmgr, &b_touched, 0ull, 4096ull));
    assert(gm_managed_did_modify_range(&mmgr, &b_untouched, 0ull, 4096ull));

    /* CB 1 touches ONLY b_touched -> b_untouched stays dirty (CB-scoped filter). */
    gm_cb_state_t cb1;
    gm_cb_state_init(&cb1, 1ull, (VkCommandBuffer)(uintptr_t)0x7001u);
    cb1.segment_work_mask = GM_SEG_WORK_COMPUTE;
    assert(gm_cb_touch_managed(&cb1, &b_touched));

    uint32_t uploaded = gm_cmd_sched_prepare_managed_uploads(&sched, &cb1, (VkCommandBuffer)(uintptr_t)0x7002u);
    assert(uploaded == 1u && sched.managed_cb_scoped_flushes == 1ull);
    assert(b_touched.dirty.count == 0u && b_untouched.dirty.count == 1u);

    /* A later same-queue draw, transfer or dispatch can consume this graphics upload. */
    assert(mv.last_barrier_dst_stage == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

    /* Non-indirect render segment narrows to VERTEX_INPUT|VERTEX_SHADER|FRAGMENT_SHADER. */
    VkPipelineStageFlags rstage = gm_sched_narrow_dst_stage(GM_SEG_WORK_RENDER_DRAW);
    assert((rstage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) == 0u);
    assert((rstage & VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT) == 0u);
    assert((rstage & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) != 0u);

    /* CB 2 sets needs_global_managed_drain -> fail-closed global drain flushes b_untouched
     * while remaining PM4-eligible (uses_indirect_argbuf_or_rt == false)! */
    gm_cb_state_t cb2;
    gm_cb_state_init(&cb2, 2ull, (VkCommandBuffer)(uintptr_t)0x7003u);
    cb2.segment_work_mask = GM_SEG_WORK_COMPUTE | GM_SEG_WORK_BLIT;
    gm_cb_mark_global_managed_drain(&cb2);
    assert(cb2.needs_global_managed_drain && !cb2.uses_indirect_argbuf_or_rt);
    uploaded = gm_cmd_sched_prepare_managed_uploads(&sched, &cb2, (VkCommandBuffer)(uintptr_t)0x7004u);
    assert(uploaded == 1u && sched.managed_global_flushes == 1ull);
    assert(b_untouched.dirty.count == 0u);

    /* ICB / argbuf / RT marker sets BOTH needs_global_managed_drain AND uses_indirect_argbuf_or_rt. */
    gm_cb_state_t cb_rt;
    gm_cb_state_init(&cb_rt, 3ull, (VkCommandBuffer)(uintptr_t)0x7005u);
    gm_cb_mark_indirect_argbuf_or_rt(&cb_rt);
    assert(cb_rt.needs_global_managed_drain && cb_rt.uses_indirect_argbuf_or_rt);
    gm_cb_state_destroy(&cb_rt);

    /* Linear & copy-back IOSurface writes BOTH set schedule_after_publish = true. */
    gm_cb_note_iosurface_write(&cb1, true);
    assert(cb1.schedule_after_publish);
    gm_cb_note_iosurface_write(&cb2, false);
    assert(cb2.schedule_after_publish);

    /* Read-only NoCopy writeback refusal fails CB and blocks submission. */
    assert(!gm_cb_check_writeback_writable(&cb1, true));
    assert(cb1.status == GM_CB_STATUS_ERROR);
    assert(gm_cmd_sched_submit(&sched, &cb1) == VK_ERROR_NOT_PERMITTED_KHR);

    gm_cb_state_destroy(&cb1);
    gm_cb_state_destroy(&cb2);
    gm_managed_buf_destroy(&mmgr, &b_touched, 0ull);
    gm_managed_buf_destroy(&mmgr, &b_untouched, 0ull);
    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_v021_sched_peek_oldest_and_over256_managed_drain(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 0ull);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    /* 1. Mixed gfx + compute CBs: peek_oldest returns exact timeline + queue flag. */
    gm_cb_state_t c0, c1;
    gm_cb_state_init(&c0, 10ull, (VkCommandBuffer)(uintptr_t)0x8001u);
    gm_cb_state_init(&c1, 11ull, (VkCommandBuffer)(uintptr_t)0x8002u);
    c0.uses_compute_queue = true;
    c1.uses_compute_queue = false;
    assert(gm_cmd_sched_submit(&sched, &c0) == VK_SUCCESS);
    assert(gm_cmd_sched_submit(&sched, &c1) == VK_SUCCESS);

    uint64_t oldest_sig = 0ull;
    bool oldest_comp = false;
    assert(gm_cmd_sched_peek_oldest(&sched, &oldest_sig, &oldest_comp));
    assert(oldest_sig == c0.signal_val && oldest_comp == true);
    /* Wrong queue flag does NOT pop head. */
    assert(!gm_cmd_sched_complete_if_head(&sched, oldest_sig, false));
    assert(gm_cmd_sched_complete_if_head(&sched, oldest_sig, true));
    /* Second CB is now head and drained cleanly via complete_up_to. */
    assert(gm_cmd_sched_peek_oldest(&sched, &oldest_sig, &oldest_comp));
    assert(oldest_sig == c1.signal_val && oldest_comp == false);
    assert(gm_cmd_sched_complete_up_to(&sched, &c1) == 1u);
    assert(!gm_cmd_sched_peek_oldest(&sched, &oldest_sig, &oldest_comp));
    gm_cb_state_destroy(&c0);
    gm_cb_state_destroy(&c1);

    /* 2. Indirect global managed upload drain handles >256 dirty buffers without truncation! */
    enum { NBUFS = 270 };
    gm_managed_buf_t *bufs = (gm_managed_buf_t *)calloc(NBUFS, sizeof(*bufs));
    assert(bufs != NULL);
    for (int i = 0; i < NBUFS; ++i) {
        assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &bufs[i]) == VK_SUCCESS);
        assert(gm_managed_promote_vram(&mmgr, &bufs[i], mv.mock_clock_ns) == VK_SUCCESS);
        assert(gm_managed_did_modify_range(&mmgr, &bufs[i], 0ull, 1024ull));
    }
    gm_cb_state_t cb_ind;
    gm_cb_state_init(&cb_ind, 99ull, (VkCommandBuffer)(uintptr_t)0x8099u);
    cb_ind.segment_work_mask = GM_SEG_WORK_COMPUTE;
    gm_cb_mark_global_managed_drain(&cb_ind);
    assert(cb_ind.needs_global_managed_drain && !cb_ind.uses_indirect_argbuf_or_rt);
    uint32_t nuploads = gm_cmd_sched_prepare_managed_uploads(&sched, &cb_ind, (VkCommandBuffer)(uintptr_t)0x809Au);
    assert(nuploads == (uint32_t)NBUFS);
    assert(atomic_load(&mmgr.any_dirty_count) == 0u);
    gm_cb_state_destroy(&cb_ind);
    for (int i = 0; i < NBUFS; ++i) gm_managed_buf_destroy(&mmgr, &bufs[i], 0ull);
    free(bufs);

    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static uint32_t g_tl_export_calls = 0u;
static int g_tl_export_rc = 0;
static int mock_export_timeline_syncobj_v1(VkDevice d, VkSemaphore sem, uint32_t *out_kh) {
    (void)d;
    g_tl_export_calls++;
    if (g_tl_export_rc != 0) {
        if (out_kh) *out_kh = 0u;
        return g_tl_export_rc;
    }
    if (out_kh) *out_kh = (uint32_t)(0x400u + g_tl_export_calls + ((uintptr_t)sem != 0u ? 0u : 0u));
    return 0;
}

static void test_timeline_syncobj_export_and_enosys_fallback(void) {
    /* 1. Export succeeds for gfx + compute timelines (exactly 2 handles per queue). */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        vk.radv_export_timeline_syncobj_v1 = mock_export_timeline_syncobj_v1;
        mock_vk_fill_platform(&mv, &plat);

        g_tl_export_calls = 0u;
        g_tl_export_rc = 0;
        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 0ull);
        gm_managed_mgr_t mmgr;
        gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
        gm_cmd_sched_t sched;
        assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

        assert(g_tl_export_calls == 3u);
        assert(mmgr.managed_tl_khandle == 0x401u);
        assert(sched.gfx_tl_khandle == 0x402u);
        assert(sched.compute_tl_khandle == 0x403u);
        assert(gm_cmd_sched_has_gpu_timeline_bridge(&sched));

        gm_cmd_sched_destroy(&sched);
        gm_managed_mgr_destroy(&mmgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 2. Export returns -ENOSYS -> cleanly falls back without breaking queue init or submits. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        vk.radv_export_timeline_syncobj_v1 = mock_export_timeline_syncobj_v1;
        mock_vk_fill_platform(&mv, &plat);

        g_tl_export_calls = 0u;
        g_tl_export_rc = -ENOSYS;
        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 0ull);
        gm_managed_mgr_t mmgr;
        gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
        gm_cmd_sched_t sched;
        assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

        assert(g_tl_export_calls == 3u);
        assert(mmgr.managed_tl_khandle == 0u);
        assert(sched.gfx_tl_khandle == 0u && sched.compute_tl_khandle == 0u);
        assert(!gm_cmd_sched_has_gpu_timeline_bridge(&sched));

        gm_cb_state_t cb;
        gm_cb_state_init(&cb, 50ull, (VkCommandBuffer)(uintptr_t)0x9001u);
        cb.wait_compute_val = 7ull;
        assert(gm_cmd_sched_submit(&sched, &cb) == VK_SUCCESS);
        assert(gm_cmd_sched_complete_next_fifo(&sched) == &cb);
        gm_cb_state_destroy(&cb);

        gm_cmd_sched_destroy(&sched);
        gm_managed_mgr_destroy(&mmgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }
}

static PFN_vkQueueSubmit g_real_mock_queue_submit = NULL;
static uint32_t g_last_submit_cmd_count = 0u;
static VkCommandBuffer g_last_submit_cmds[4];
static uint32_t g_last_submit_wait_count;
static VkSemaphore g_last_submit_wait;
static uint64_t g_last_submit_wait_value;
static VkSemaphore g_last_submit_waits[8];
static uint64_t g_last_submit_wait_vals[8];
static VkPipelineStageFlags g_last_submit_wait_stages[8];

static VKAPI_ATTR VkResult VKAPI_CALL mock_capture_queue_submit(
    VkQueue q, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    if (count > 0u && submits) {
        g_last_submit_wait_count = submits[0].waitSemaphoreCount;
        if (g_last_submit_wait_count) {
            const VkTimelineSemaphoreSubmitInfo *timeline = submits[0].pNext;
            g_last_submit_wait = submits[0].pWaitSemaphores[0];
            g_last_submit_wait_value = timeline->pWaitSemaphoreValues[0];
            uint32_t nw = g_last_submit_wait_count < 8u ? g_last_submit_wait_count : 8u;
            for (uint32_t i = 0u; i < nw; ++i) {
                g_last_submit_waits[i] = submits[0].pWaitSemaphores[i];
                g_last_submit_wait_vals[i] = timeline->pWaitSemaphoreValues[i];
                g_last_submit_wait_stages[i] = submits[0].pWaitDstStageMask[i];
            }
        }
        g_last_submit_cmd_count = submits[0].commandBufferCount;
        uint32_t n = g_last_submit_cmd_count < 4u ? g_last_submit_cmd_count : 4u;
        for (uint32_t i = 0u; i < n; ++i) g_last_submit_cmds[i] = submits[0].pCommandBuffers[i];
    }
    return g_real_mock_queue_submit ? g_real_mock_queue_submit(q, count, submits, fence) : VK_SUCCESS;
}

static void test_linear_init_preamble_and_compute_queue_stage_mask(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    g_real_mock_queue_submit = vk.queue_submit;
    vk.queue_submit = mock_capture_queue_submit;
    g_last_submit_cmd_count = 0u;
    memset(g_last_submit_cmds, 0, sizeof(g_last_submit_cmds));
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    /* Compute-queue managed upload barrier MUST NOT emit graphics stages even if work mask has graphics bits. */
    gm_managed_buf_t b;
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b, mv.mock_clock_ns) == VK_SUCCESS);
    assert(b.managed_dual);
    assert(gm_managed_did_modify_range(&mmgr, &b, 0ull, 4096ull));

    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 77ull, (VkCommandBuffer)(uintptr_t)0x9100u);
    cb.uses_compute_queue = true;
    cb.segment_work_mask = GM_SEG_WORK_COMPUTE | GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_BLIT;
    cb.linear_init_cmd = (VkCommandBuffer)(uintptr_t)0x9101u;
    assert(gm_cb_touch_managed(&cb, &b));

    uint32_t up = gm_cmd_sched_prepare_managed_uploads(&sched, &cb, (VkCommandBuffer)(uintptr_t)0x9102u);
    assert(up == 1u);
    const VkPipelineStageFlags gfx_mask =
        VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
        VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    assert((mv.last_barrier_dst_stage & gfx_mask) == 0u);
    assert(mv.last_barrier_dst_stage == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                        VK_PIPELINE_STAGE_TRANSFER_BIT |
                                        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT));

    /* Single vkQueueSubmit submits [managed_init_cmd, linear_init_cmd, vk_cmd] in exact order. */
    uint32_t submits_before = mv.submit_calls;
    assert(gm_cmd_sched_submit(&sched, &cb) == VK_SUCCESS);
    assert(mv.submit_calls == submits_before + 1u);
    assert(g_last_submit_cmd_count == 3u);
    assert(g_last_submit_cmds[0] == (VkCommandBuffer)(uintptr_t)0x9102u);
    assert(g_last_submit_cmds[1] == (VkCommandBuffer)(uintptr_t)0x9101u);
    assert(g_last_submit_cmds[2] == (VkCommandBuffer)(uintptr_t)0x9100u);

    /* A different Metal scheduler can share the uploading Vulkan queue. */
    gm_cmd_sched_t other;
    assert(gm_cmd_sched_init(&other, &dev, &mmgr, &pool, false) == VK_SUCCESS);
    assert(dev.compute_q != VK_NULL_HANDLE && dev.compute_q != dev.gfx_q);
    gm_cb_state_t same, cross;
    gm_cb_state_init(&same, 78ull, (VkCommandBuffer)(uintptr_t)0x9103u);
    same.uses_compute_queue = true;
    assert(gm_cb_touch_managed(&same, &b));
    assert(gm_cmd_sched_submit(&other, &same) == VK_SUCCESS);
    assert(g_last_submit_wait_count == 0u);

    gm_cb_state_init(&cross, 79ull, (VkCommandBuffer)(uintptr_t)0x9104u);
    assert(gm_cb_touch_managed(&cross, &b));
    assert(gm_cmd_sched_submit(&other, &cross) == VK_SUCCESS);
    assert(g_last_submit_wait_count == 1u);
    assert(g_last_submit_wait == mmgr.managed_timeline && g_last_submit_wait_value == 1u);
    assert(gm_cmd_sched_complete_next_fifo(&other) == &same);
    assert(gm_cmd_sched_complete_next_fifo(&other) == &cross);
    gm_cb_state_destroy(&same);
    gm_cb_state_destroy(&cross);
    gm_cmd_sched_destroy(&other);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &cb);

    gm_cb_state_destroy(&cb);
    gm_managed_buf_destroy(&mmgr, &b, 0ull);
    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_cross_queue_out_of_order_retire_no_uaf_and_serial_watermark(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    /* Submit GFX CB1 (serial 1) then Compute CB2 (serial 2). */
    gm_cb_state_t *cb1 = (gm_cb_state_t *)calloc(1u, sizeof(*cb1));
    gm_cb_state_t *cb2 = (gm_cb_state_t *)calloc(1u, sizeof(*cb2));
    gm_cb_state_init(cb1, 101ull, (VkCommandBuffer)(uintptr_t)0x9201u);
    gm_cb_state_init(cb2, 102ull, (VkCommandBuffer)(uintptr_t)0x9202u);
    cb1->uses_compute_queue = false;
    cb2->uses_compute_queue = true;
    assert(gm_cmd_sched_submit(&sched, cb1) == VK_SUCCESS);
    assert(gm_cmd_sched_submit(&sched, cb2) == VK_SUCCESS);
    assert(sched.fifo_count == 2u);

    /* CB2 finishes before CB1: complete_up_to(cb2) clears cb2 from fifo[] so freeing cb2
     * NEVER causes UAF, and completed_serial stays 0 while cb1 is still running! */
    assert(gm_cmd_sched_complete_up_to(&sched, cb2) == 1u);
    assert(cb2->retired && !cb1->retired);
    assert(atomic_load(&pool.completed_serial) == 0ull);
    gm_cb_state_destroy(cb2);
    free(cb2);

    /* Completing cb1 drains both cb1 and the already-retired cb2 slot, advancing completed_serial to 2. */
    assert(gm_cmd_sched_complete_up_to(&sched, cb1) == 1u);
    assert(sched.fifo_count == 0u && sched.cur_inflight == 0u);
    assert(atomic_load(&pool.completed_serial) == 2ull);
    gm_cb_state_destroy(cb1);
    free(cb1);

    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_empty_cb_skip_and_ext_timeline_waits(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    g_real_mock_queue_submit = vk.queue_submit;
    vk.queue_submit = mock_capture_queue_submit;
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    /* 1. Empty first CB on fresh queue skips vkQueueSubmit and retires cleanly with signal_val == 0. */
    gm_cb_state_t empty0;
    gm_cb_state_init(&empty0, 1ull, VK_NULL_HANDLE);
    assert(gm_cmd_sched_submit(&sched, &empty0) == VK_SUCCESS);
    assert(mv.submit_calls == 0u && empty0.signal_val == 0ull);
    assert(gm_cmd_sched_complete_up_to(&sched, &empty0) == 1u);
    assert(empty0.status == GM_CB_STATUS_COMPLETED);
    gm_cb_state_destroy(&empty0);

    /* 2. Compute CB followed by empty CB: empty CB performs 0 extra vkQueueSubmits, inherits
     *    compute_timeline @ 1, and both retire in strict FIFO order. */
    gm_cb_state_t comp1, empty2;
    gm_cb_state_init(&comp1, 2ull, (VkCommandBuffer)(uintptr_t)0xA001u);
    comp1.uses_compute_queue = true;
    assert(gm_cmd_sched_submit(&sched, &comp1) == VK_SUCCESS);
    assert(mv.submit_calls == 1u && comp1.signal_val == 1ull);

    gm_cb_state_init(&empty2, 3ull, VK_NULL_HANDLE);
    empty2.uses_compute_queue = false;
    empty2.wait_compute_val = 1ull;
    assert(gm_cmd_sched_submit(&sched, &empty2) == VK_SUCCESS);
    assert(mv.submit_calls == 1u);
    assert(empty2.uses_compute_queue && empty2.signal_val == 1ull);
    assert(atomic_load(&sched.compute_signal_seq) == 1ull);
    assert(atomic_load(&sched.gfx_signal_seq) == 0ull);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &comp1);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &empty2);
    gm_cb_state_destroy(&comp1);
    gm_cb_state_destroy(&empty2);

    /* 3. External timeline wait deduplication, 5-slot cap (3 internal + 5 external = 8),
     *    overflow refusal, and exact vkQueueSubmit wait semaphore propagation. */
    gm_cb_state_t ext_cb;
    gm_cb_state_init(&ext_cb, 4ull, (VkCommandBuffer)(uintptr_t)0xA004u);
    ext_cb.uses_compute_queue = false;
    ext_cb.wait_gfx_val = 1ull;
    ext_cb.wait_compute_val = 1ull;
    ext_cb.wait_managed_val = 2ull;

    VkSemaphore sems[6];
    for (uint32_t i = 0u; i < 6u; ++i) sems[i] = (VkSemaphore)(uintptr_t)(0xE100u + i);
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, sems[0], 10ull, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT));
    /* Deduplicates same semaphore, keeping max(value) and OR-ing stage flags. */
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, sems[0], 25ull, VK_PIPELINE_STAGE_TRANSFER_BIT));
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, sems[0], 15ull, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT));
    assert(ext_cb.ext_wait_count == 1u && ext_cb.ext_wait_vals[0] == 25ull);
    assert(ext_cb.ext_wait_stages[0] == (VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                         VK_PIPELINE_STAGE_TRANSFER_BIT |
                                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT));
    for (uint32_t i = 1u; i < GM_CB_MAX_EXT_WAITS; ++i) {
        assert(gm_cb_add_ext_timeline_wait(&ext_cb, sems[i], 100ull + i, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT));
    }
    assert(ext_cb.ext_wait_count == GM_CB_MAX_EXT_WAITS);
    /* 6th distinct semaphore fails closed so caller falls back to synchronous wait. */
    assert(!gm_cb_add_ext_timeline_wait(&ext_cb, sems[5], 999ull, VK_PIPELINE_STAGE_TRANSFER_BIT));

    g_last_submit_wait_count = 0u;
    assert(gm_cmd_sched_submit(&sched, &ext_cb) == VK_SUCCESS);
    assert(g_last_submit_wait_count == 8u);
    assert(g_last_submit_waits[0] == sched.gfx_timeline && g_last_submit_wait_vals[0] == 1ull);
    assert(g_last_submit_waits[1] == sched.compute_timeline && g_last_submit_wait_vals[1] == 1ull);
    assert(g_last_submit_waits[2] == mmgr.managed_timeline && g_last_submit_wait_vals[2] == 2ull);
    assert(g_last_submit_waits[3] == sems[0] && g_last_submit_wait_vals[3] == 25ull);
    assert(g_last_submit_waits[7] == sems[4] && g_last_submit_wait_vals[7] == 104ull);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &ext_cb);
    gm_cb_state_destroy(&ext_cb);

    /* 4. Empty CB with wait_managed_val > 0 must NOT skip submission (must wait on managed_timeline). */
    const uint32_t subs_before_mgd = mv.submit_calls;
    const uint64_t gfx_before_mgd = atomic_load(&sched.gfx_signal_seq);
    gm_cb_state_t empty_mgd;
    gm_cb_state_init(&empty_mgd, 5ull, VK_NULL_HANDLE);
    empty_mgd.uses_compute_queue = false;
    empty_mgd.wait_managed_val = 7ull;
    g_last_submit_wait_count = 0u;
    assert(gm_cmd_sched_submit(&sched, &empty_mgd) == VK_SUCCESS);
    assert(mv.submit_calls == subs_before_mgd + 1u);
    assert(empty_mgd.signal_val == gfx_before_mgd + 1ull);
    assert(atomic_load(&sched.gfx_signal_seq) == gfx_before_mgd + 1ull);
    assert(g_last_submit_wait_count == 1u);
    assert(g_last_submit_waits[0] == mmgr.managed_timeline && g_last_submit_wait_vals[0] == 7ull);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &empty_mgd);
    gm_cb_state_destroy(&empty_mgd);

    /* 5. Empty CB while async event_segments are in flight must NOT skip submission; once
     *    event_segments_in_flight drops back to 0, empty-CB skip resumes cleanly. */
    gm_cmd_sched_event_segments_begin(&sched);
    assert(atomic_load(&sched.event_segments_in_flight) == 1u);
    const uint32_t subs_before_ev = mv.submit_calls;
    const uint64_t gfx_before_ev = atomic_load(&sched.gfx_signal_seq);
    gm_cb_state_t empty_ev;
    gm_cb_state_init(&empty_ev, 6ull, VK_NULL_HANDLE);
    empty_ev.uses_compute_queue = false;
    assert(gm_cmd_sched_submit(&sched, &empty_ev) == VK_SUCCESS);
    assert(mv.submit_calls == subs_before_ev + 1u);
    assert(empty_ev.signal_val == gfx_before_ev + 1ull);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &empty_ev);
    gm_cb_state_destroy(&empty_ev);

    gm_cmd_sched_event_segments_end(&sched);
    assert(atomic_load(&sched.event_segments_in_flight) == 0u);
    const uint32_t subs_after_ev = mv.submit_calls;
    const uint64_t gfx_after_ev = atomic_load(&sched.gfx_signal_seq);
    gm_cb_state_t empty_skip_again;
    gm_cb_state_init(&empty_skip_again, 7ull, VK_NULL_HANDLE);
    empty_skip_again.uses_compute_queue = false;
    assert(gm_cmd_sched_submit(&sched, &empty_skip_again) == VK_SUCCESS);
    assert(mv.submit_calls == subs_after_ev);
    assert(empty_skip_again.signal_val == gfx_after_ev);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &empty_skip_again);
    gm_cb_state_destroy(&empty_skip_again);

    /* 6. Fresh CB starts strictly at GM_CB_STATUS_NOT_ENQUEUED (0); both direct commit and
     *    explicit ENQUEUED transitions succeed, and overlapping ext_wait semaphores coalesce. */
    gm_cb_state_t cb_direct;
    gm_cb_state_init(&cb_direct, 8ull, (VkCommandBuffer)(uintptr_t)0x9001u);
    assert(cb_direct.status == GM_CB_STATUS_NOT_ENQUEUED);
    assert(gm_cmd_sched_submit(&sched, &cb_direct) == VK_SUCCESS);
    assert(cb_direct.status == GM_CB_STATUS_SCHEDULED);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &cb_direct);
    assert(cb_direct.status == GM_CB_STATUS_COMPLETED);
    gm_cb_state_destroy(&cb_direct);

    gm_cb_state_t cb_dedup;
    gm_cb_state_init(&cb_dedup, 9ull, (VkCommandBuffer)(uintptr_t)0x9002u);
    assert(cb_dedup.status == GM_CB_STATUS_NOT_ENQUEUED);
    cb_dedup.status = GM_CB_STATUS_ENQUEUED;
    cb_dedup.uses_compute_queue = true;
    cb_dedup.wait_gfx_val = 2ull;
    assert(gm_cb_add_ext_timeline_wait(&cb_dedup, sched.gfx_timeline, 5ull,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(gm_cb_add_ext_timeline_wait(&cb_dedup, sems[0], 9ull,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    g_last_submit_wait_count = 0u;
    assert(gm_cmd_sched_submit(&sched, &cb_dedup) == VK_SUCCESS);
    assert(cb_dedup.status == GM_CB_STATUS_SCHEDULED);
    assert(g_last_submit_wait_count == 2u);
    assert(g_last_submit_waits[0] == sched.gfx_timeline && g_last_submit_wait_vals[0] == 5ull);
    assert(g_last_submit_waits[1] == sems[0] && g_last_submit_wait_vals[1] == 9ull);
    assert(gm_cmd_sched_complete_next_fifo(&sched) == &cb_dedup);
    assert(cb_dedup.status == GM_CB_STATUS_COMPLETED);
    gm_cb_state_destroy(&cb_dedup);

    /* Exercise portable WC store fence helper cleanly under ASan/UBSan. */
    gm_wc_sfence();

    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_event_seg_plan_ios_import_and_rpbuf_size(void) {
    /* Recycled per-pass render buffer stays well below macOS 32 KiB small_malloc ceiling. */
    assert(sizeof(gm_render_pass_buf_t) < 16384u);

    /* IOSurface zero-copy staging import range check: non-4KiB-multiple alloc_size
     * (e.g. Chromium/XMCL 800x600 or 1366x768) is valid because macOS maps whole pages. */
    uintptr_t aligned_base = (uintptr_t)0x100000u;
    uintptr_t unaligned_base = (uintptr_t)0x100040u;
    assert(gm_ios_staging_import_range_ok(aligned_base, 0u, 800u * 4u * 600u, 800u * 4u * 600u));
    assert(gm_ios_staging_import_range_ok(aligned_base, 0u, 1366u * 4u * 768u, 1366u * 4u * 768u));
    assert(gm_ios_staging_import_range_ok(aligned_base, 4096u, 8192u, 12288u));
    assert(gm_ios_staging_import_range_ok(aligned_base, 64u, 4096u, 8192u));
    /* Fail-closed rejections: zero/unaligned base, unaligned offset, zero size, OOB, overflow. */
    assert(!gm_ios_staging_import_range_ok(0u, 0u, 4096u, 4096u));
    assert(!gm_ios_staging_import_range_ok(unaligned_base, 0u, 4096u, 4096u));
    assert(!gm_ios_staging_import_range_ok(aligned_base, 3u, 4096u, 8192u));
    assert(!gm_ios_staging_import_range_ok(aligned_base, 0u, 0u, 4096u));
    assert(!gm_ios_staging_import_range_ok(aligned_base, 0u, 5000u, 4096u));
    assert(!gm_ios_staging_import_range_ok(aligned_base, 4096u, 8193u, 12288u));
    assert(!gm_ios_staging_import_range_ok(aligned_base, SIZE_MAX - 4095u, 8192u, SIZE_MAX));

    /* IOSurface upload seed-unchanged skip predicate. */
    assert(gm_ios_capture_can_skip_cpu_copy(true, false, 0u, 0u));
    assert(gm_ios_capture_can_skip_cpu_copy(false, true, 42u, 42u));
    assert(!gm_ios_capture_can_skip_cpu_copy(false, false, 42u, 42u));
    assert(!gm_ios_capture_can_skip_cpu_copy(false, true, 42u, 43u));
    assert(!gm_ios_capture_can_skip_cpu_copy(false, true, 0u, 0u));

    /* Event-segmented CB submit mode planner. */
    assert(gm_event_seg_plan_submit(
               /*timeline_capable=*/true, /*has_queue_timeline=*/true, /*has_vk_cmd=*/true,
               /*is_host_only=*/false, /*has_later_active_work=*/false,
               /*has_shared_signal=*/false, /*has_mid_ios_writeback=*/false,
               /*has_mid_ios_publish=*/false, /*can_gpu_chain_plain_signals=*/true) ==
           GM_EVSEG_SUBMIT_ASYNC_TAIL);
    assert(gm_event_seg_plan_submit(
               true, true, true, false, /*has_later_active_work=*/true,
               false, false, false, /*can_gpu_chain_plain_signals=*/true) ==
           GM_EVSEG_SUBMIT_GPU_CHAIN);
    /* Any host-sync requirement forces fail-closed synchronous wait. */
    assert(gm_event_seg_plan_submit(false, true, true, false, false, false, false, false, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, false, true, false, false, false, false, false, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, true, false, false, false, false, false, false, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, true, true, /*is_host_only=*/true, false, false, false, false, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, true, true, false, true, /*has_shared_signal=*/true, false, false, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, true, true, false, true, false, /*has_mid_ios_writeback=*/true, false, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, true, true, false, true, false, false, /*has_mid_ios_publish=*/true, true) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);
    assert(gm_event_seg_plan_submit(true, true, true, false, true, false, false, false, /*can_gpu_chain_plain_signals=*/false) ==
           GM_EVSEG_SUBMIT_SYNC_WAIT);

    /* Shared-event GPU chaining with IOAccel shared-VRAM surfaces (no mid-CB CPU publish)
     * stays on GPU_CHAIN / ASYNC_TAIL; disabling timeline import falls back to SYNC_WAIT. */
    assert(gm_event_seg_plan_submit(true, true, true, false, true,
                                    /*has_unchainable_shared=*/false, false,
                                    /*has_mid_non_ioaccel_publish=*/false,
                                    /*can_gpu_chain_signals=*/true) == GM_EVSEG_SUBMIT_GPU_CHAIN);
    assert(gm_event_seg_plan_submit(true, true, true, false, false,
                                    /*has_unchainable_shared=*/false, false, false,
                                    /*can_gpu_chain_signals=*/true) == GM_EVSEG_SUBMIT_ASYNC_TAIL);
    assert(gm_event_seg_plan_submit(true, true, true, false, true,
                                    /*has_unchainable_shared=*/true, false, false,
                                    /*can_gpu_chain_signals=*/false) == GM_EVSEG_SUBMIT_SYNC_WAIT);

    /* External wait deduplication and RDNA4N_TIMELINE_MAX_DEPS (8) headroom invariant. */
    gm_cb_state_t ext_cb;
    gm_cb_state_init(&ext_cb, 99ull, VK_NULL_HANDLE);
    VkSemaphore s1 = (VkSemaphore)(uintptr_t)0x101u;
    VkSemaphore s2 = (VkSemaphore)(uintptr_t)0x102u;
    VkSemaphore s3 = (VkSemaphore)(uintptr_t)0x103u;
    VkSemaphore s4 = (VkSemaphore)(uintptr_t)0x104u;
    VkSemaphore s5 = (VkSemaphore)(uintptr_t)0x105u;
    VkSemaphore s6 = (VkSemaphore)(uintptr_t)0x106u;
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, s1, 4ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, s1, 9ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(ext_cb.ext_wait_count == 1u && ext_cb.ext_wait_vals[0] == 9ull);
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, s2, 1ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, s3, 1ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, s4, 1ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(gm_cb_add_ext_timeline_wait(&ext_cb, s5, 1ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(ext_cb.ext_wait_count == GM_CB_MAX_EXT_WAITS);
    assert(GM_CB_MAX_EXT_WAITS + 3u <= RDNA4N_TIMELINE_MAX_DEPS);
    assert(!gm_cb_add_ext_timeline_wait(&ext_cb, s6, 1ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    gm_cb_state_destroy(&ext_cb);

    /* Standin host_import writebacks and non-ioaccel_vram publishes block ASYNC_TAIL
     * GPU-signaling of MTLSharedEvent; pure ioaccel_vram / non-IOSurface chains stay enabled. */
    assert(!gm_event_seg_can_gpu_signal_shared(GM_EVSEG_SUBMIT_ASYNC_TAIL, true, false));
    assert(!gm_event_seg_can_gpu_signal_shared(GM_EVSEG_SUBMIT_ASYNC_TAIL, false, true));
    assert(!gm_event_seg_can_gpu_signal_shared(GM_EVSEG_SUBMIT_ASYNC_TAIL, true, true));
    assert(gm_event_seg_can_gpu_signal_shared(GM_EVSEG_SUBMIT_ASYNC_TAIL, false, false));
    assert(gm_event_seg_can_gpu_signal_shared(GM_EVSEG_SUBMIT_GPU_CHAIN, false, false));
    assert(!gm_event_seg_can_gpu_signal_shared(GM_EVSEG_SUBMIT_SYNC_WAIT, false, false));

    /* Same-ring self-wait omission: GFX skips gfx_timeline and waits only on compute_timeline;
     * Compute skips compute_timeline and waits only on gfx_timeline (avoids dag_depth >= 8). */
    VkSemaphore gfx_sem = (VkSemaphore)(uintptr_t)0xA001u;
    VkSemaphore comp_sem = (VkSemaphore)(uintptr_t)0xA002u;
    VkSemaphore picked_sem = VK_NULL_HANDLE;
    uint64_t picked_val = 0ull;
    assert(!gm_cmd_sched_select_cross_ring_wait(false, 9ull, gfx_sem, 0ull, comp_sem, &picked_sem, &picked_val));
    assert(picked_sem == VK_NULL_HANDLE && picked_val == 0ull);
    assert(gm_cmd_sched_select_cross_ring_wait(false, 9ull, gfx_sem, 4ull, comp_sem, &picked_sem, &picked_val));
    assert(picked_sem == comp_sem && picked_val == 4ull);
    assert(!gm_cmd_sched_select_cross_ring_wait(true, 0ull, gfx_sem, 7ull, comp_sem, &picked_sem, &picked_val));
    assert(picked_sem == VK_NULL_HANDLE && picked_val == 0ull);
    assert(gm_cmd_sched_select_cross_ring_wait(true, 11ull, gfx_sem, 7ull, comp_sem, &picked_sem, &picked_val));
    assert(picked_sem == gfx_sem && picked_val == 11ull);

    /* Event CBs writing ioaccel_vram defer SCHEDULED + scheduledHandlers until PUBLISH_WRITE. */
    assert(gm_cb_event_defer_scheduled_for_ioaccel(false, true));
    assert(!gm_cb_event_defer_scheduled_for_ioaccel(false, false));
    assert(!gm_cb_event_defer_scheduled_for_ioaccel(true, true));

    /* Monotonic GPU signal freshness check prevents -EINVAL (-22) regressive signals. */
    assert(!gm_timeline_signal_is_fresh(0ull, 0ull, 0ull, 0ull));
    assert(!gm_timeline_signal_is_fresh(5ull, 5ull, 0ull, 0ull));
    assert(!gm_timeline_signal_is_fresh(5ull, 6ull, 0ull, 0ull));
    assert(!gm_timeline_signal_is_fresh(5ull, 0ull, 5ull, 0ull));
    assert(!gm_timeline_signal_is_fresh(5ull, 0ull, 0ull, 5ull));
    assert(!gm_timeline_signal_is_fresh(4ull, 0ull, 0ull, 7ull));
    assert(gm_timeline_signal_is_fresh(8ull, 5ull, 6ull, 7ull));

    /* Verify garnet_command_buffer.m preserves PUBLISH_WRITE before shared-signal submission,
     * cross-ring wait selection, post-wait resync on usedGpuWaits, and cached layout propagation. */
    FILE *fp = fopen("../garnet_command_buffer.m", "rb");
    if (!fp) fp = fopen("src/garnet-metal/garnet_command_buffer.m", "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long flen = ftell(fp);
    assert(flen > 0);
    rewind(fp);
    char *cbuf = (char *)malloc((size_t)flen + 1u);
    assert(cbuf != NULL);
    assert(fread(cbuf, 1u, (size_t)flen, fp) == (size_t)flen);
    cbuf[flen] = '\0';
    fclose(fp);

    assert(strstr(cbuf, "gm_event_seg_can_gpu_signal_shared") != NULL);
    assert(strstr(cbuf, "gm_cmd_sched_select_cross_ring_wait") != NULL);
    assert(strstr(cbuf, "gm_cb_event_defer_scheduled_for_ioaccel") != NULL);
    assert(strstr(cbuf, "rdna4_event_prepare_gpu_signal") != NULL);
    assert(strstr(cbuf, "[root setLayout:VK_IMAGE_LAYOUT_GENERAL];") != NULL);

    /* In ASYNC_TAIL: PUBLISH_WRITE strictly precedes rdna4MarkSharedSignalSubmitted. */
    const char *tail_blk = strstr(cbuf, "if (mode == GM_EVSEG_SUBMIT_ASYNC_TAIL)");
    assert(tail_blk != NULL);
    const char *tail_pub = strstr(tail_blk, "rdna4PublishIOAccelSharedWritesWithSyncobj");
    const char *tail_mark = strstr(tail_blk, "rdna4MarkSharedSignalSubmitted");
    const char *tail_sched = strstr(tail_blk, "rdna4FireDeferredEventScheduledHandlers");
    assert(tail_pub != NULL && tail_mark != NULL && tail_sched != NULL);
    assert(tail_pub < tail_mark && tail_mark < tail_sched);

    /* In GPU_CHAIN: PUBLISH_WRITE strictly precedes rdna4MarkSharedSignalSubmitted and propagate. */
    const char *chain_blk = strstr(cbuf, "if (mode == GM_EVSEG_SUBMIT_GPU_CHAIN)");
    assert(chain_blk != NULL);
    const char *chain_pub = strstr(chain_blk, "rdna4PublishMidChainIOAccelWritesWithSyncobj");
    const char *chain_mark = strstr(chain_blk, "rdna4MarkSharedSignalSubmitted");
    const char *chain_prop = strstr(chain_blk, "rdna4_event_propagate_gpu_signal_async");
    assert(chain_pub != NULL && chain_mark != NULL && chain_prop != NULL);
    assert(chain_pub < chain_mark && chain_mark < chain_prop);

    /* usedGpuWaits branch still runs rdna4ResyncIOAccelSharedTexturesAfterWait. */
    const char *gpu_wait_resync = strstr(cbuf, "if (usedGpuWaits) {");
    assert(gpu_wait_resync != NULL);
    const char *resync_call = strstr(gpu_wait_resync, "rdna4ResyncIOAccelSharedTexturesAfterWait");
    const char *fallback_blk = strstr(gpu_wait_resync, "if (!usedGpuWaits && seg->waits.count)");
    assert(resync_call != NULL && fallback_blk != NULL && resync_call < fallback_blk);

    free(cbuf);
}

static void test_targeted_indirect_compute_barrier_and_source_pins(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mv.enable_all_v14_features = true;
    mock_vk_bind_current(&mv);

    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 256ull,
        .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    };
    VkBuffer ind_buf = VK_NULL_HANDLE;
    assert(vk.create_buffer(dev.dev, &bci, NULL, &ind_buf) == VK_SUCCESS);
    assert(ind_buf != VK_NULL_HANDLE);
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xabcdu;

    /* 1. dirty=0 early-out emits no barrier. */
    gm_cb_emit_compute_barrier(&dev, cmd, 0u, false, true, ind_buf, 64ull, 12ull);
    assert(mv.barrier2_calls == 0u && mv.barrier_calls == 0u);

    /* 2. Targeted indirect compute dispatch keeps global VkMemoryBarrier2 strictly
     * COMPUTE_SHADER -> COMPUTE_SHADER and puts DRAW_INDIRECT on the 12-byte buffer slice. */
    gm_cb_emit_compute_barrier(&dev, cmd, GM_SEG_DIRTY_COMPUTE, false, true, ind_buf, 64ull, 12ull);
    assert(mv.barrier2_calls == 1u);
    assert(mv.last_barrier2_mem_count == 1u);
    assert(mv.last_barrier2_buf_count == 1u);
    assert(mv.last_barrier2_src_stage == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    assert(mv.last_barrier2_src_access == VK_ACCESS_2_SHADER_WRITE_BIT);
    assert(mv.last_barrier2_dst_stage == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    assert((mv.last_barrier2_dst_stage & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) == 0ull);
    assert(mv.last_barrier2_dst_access ==
           (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT));
    assert(mv.last_barrier2_buf == ind_buf);
    assert(mv.last_barrier2_buf_offset == 64ull);
    assert(mv.last_barrier2_buf_size == 12ull);
    assert(mv.last_barrier2_buf_src_stage == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    assert(mv.last_barrier2_buf_src_access == VK_ACCESS_2_SHADER_WRITE_BIT);
    assert(mv.last_barrier2_buf_dst_stage == VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
    assert(mv.last_barrier2_buf_dst_access == VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);

    /* 3. Missing indirect buffer falls back to global DRAW_INDIRECT cleanly. */
    gm_cb_emit_compute_barrier(&dev, cmd, GM_SEG_DIRTY_COMPUTE | GM_SEG_DIRTY_TRANSFER,
                               true, true, VK_NULL_HANDLE, 0ull, 0ull);
    assert(mv.barrier2_calls == 2u);
    assert(mv.last_barrier2_mem_count == 1u);
    assert(mv.last_barrier2_buf_count == 0u);
    assert((mv.last_barrier2_dst_stage & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) != 0ull);
    assert((mv.last_barrier2_dst_access & VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT) != 0ull);

    vk.destroy_buffer(dev.dev, ind_buf, NULL);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);

    /* 4. Source pin checks in garnet_compute_blit_encoder.m:
     * indirectBuf forwarded, tgCount:_slots.tg_count used (no tgCount:32u), logAddr guarded. */
    FILE *efp = fopen("../garnet_compute_blit_encoder.m", "rb");
    if (!efp) efp = fopen("src/garnet-metal/garnet_compute_blit_encoder.m", "rb");
    assert(efp != NULL);
    assert(fseek(efp, 0, SEEK_END) == 0);
    long elen = ftell(efp);
    assert(elen > 0);
    rewind(efp);
    char *ebuf = (char *)malloc((size_t)elen + 1u);
    assert(ebuf != NULL);
    assert(fread(ebuf, 1u, (size_t)elen, efp) == (size_t)elen);
    ebuf[elen] = '\0';
    fclose(efp);
    assert(strstr(ebuf, "indirectBuf:indBuf") != NULL);
    assert(strstr(ebuf, "indirectOff:indOff") != NULL);
    assert(strstr(ebuf, "tgCount:_slots.tg_count") != NULL);
    assert(strstr(ebuf, "tgCount:32u") == NULL);
    assert(strstr(ebuf, "plan->uses_shader_log ? gm_cb_log_buffer_addr(_cb) : 0ull") != NULL);
    free(ebuf);
}

static void test_commit_and_hold_and_wait_sched_pins(void) {
    /* Pure policy: safe batchable CB defers; any unsafe condition fails closed to immediate commit. */
    assert(gm_cb_commit_and_hold_can_defer(
        /*env_hold_allowed=*/true, /*has_queue=*/true, /*is_metal4=*/false, /*has_error=*/false,
        /*already_committed=*/false, /*already_held=*/false, /*has_present_drawables=*/false,
        /*has_event_segments=*/false, /*has_pending_signals=*/false, /*has_pending_waits=*/false,
        /*has_scheduled_handlers=*/false, /*has_completed_handlers=*/false, /*has_ios_writes=*/false));
    assert(!gm_cb_commit_and_hold_can_defer(false, true, false, false, false, false, false, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, false, false, false, false, false, false, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, true, false, false, false, false, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, true, false, false, false, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, true, false, false, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, true, false, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, true, false, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, false, true, false, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, false, false, true, false, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, false, false, false, true, false, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, false, false, false, false, true, false, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, false, false, false, false, false, true, false));
    assert(!gm_cb_commit_and_hold_can_defer(true, true, false, false, false, false, false, false, false, false, false, false, true));

    /* Querying status/timestamps on a held CB must trigger flush; timer bound <= 2 ms. */
    assert(gm_cb_commit_and_hold_should_flush_on_query(true));
    assert(!gm_cb_commit_and_hold_should_flush_on_query(false));
    assert(GM_HELD_CB_FLUSH_NS > 0ull && GM_HELD_CB_FLUSH_NS <= UINT64_C(2000000));

    /* Verify garnet_command_buffer.m & garnet_commands.m wire commitAndHold flushes
     * (including status/GPUEndTime polling + bounded timer) and waitUntilScheduled
     * scheduledHandler/event-segment/status-transition guards. */
    FILE *fp = fopen("../garnet_command_buffer.m", "rb");
    if (!fp) fp = fopen("src/garnet-metal/garnet_command_buffer.m", "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long flen = ftell(fp);
    assert(flen > 0);
    rewind(fp);
    char *cbuf = (char *)malloc((size_t)flen + 1u);
    assert(cbuf != NULL);
    assert(fread(cbuf, 1u, (size_t)flen, fp) == (size_t)flen);
    cbuf[flen] = '\0';
    fclose(fp);
    assert(strstr(cbuf, "gm_cb_wait_scheduled_needs_completion_ex") != NULL);
    assert(strstr(cbuf, "GARNET_SYNC_WAIT_SCHEDULED") != NULL);
    assert(strstr(cbuf, "GARNET_NO_COMMIT_AND_HOLD") != NULL);
    assert(strstr(cbuf, "gm_cb_commit_and_hold_can_defer") != NULL);
    assert(strstr(cbuf, "gm_cb_commit_and_hold_should_flush_on_query") != NULL);
    assert(strstr(cbuf, "gm_cb_flush_if_held") != NULL);
    assert(strstr(cbuf, "rdna4FlushHeldAndCommit:") != NULL);
    assert(strstr(cbuf, "rdna4HoldCommandBuffer:") != NULL);
    assert(strstr(cbuf, "[root rdna4IsIOS]") != NULL);
    const char *enq_fn = strstr(cbuf, "- (void)enqueue {");
    assert(enq_fn != NULL);
    const char *enq_flush = strstr(enq_fn, "[_q rdna4FlushHeldCommandBuffers];");
    const char *enq_lock = strstr(enq_fn, "pthread_mutex_lock(&_q->_commitMu);");
    assert(enq_flush != NULL && enq_lock != NULL && enq_flush < enq_lock);
    const char *wait_sched = strstr(cbuf, "- (void)waitUntilScheduled {");
    assert(wait_sched != NULL);
    const char *wait_comp = strstr(wait_sched, "- (void)waitUntilCompleted {");
    assert(wait_comp != NULL && wait_comp > wait_sched);
    size_t ws_len = (size_t)(wait_comp - wait_sched);
    char *ws_slice = (char *)malloc(ws_len + 1u);
    assert(ws_slice != NULL);
    memcpy(ws_slice, wait_sched, ws_len);
    ws_slice[ws_len] = '\0';
    assert(strstr(ws_slice, "GM_CB_STATUS_SCHEDULED") != NULL);
    assert(strstr(ws_slice, "hasEventSegments") != NULL);
    assert(strstr(ws_slice, "gm_cb_has_unsubmitted_event_segments") != NULL);
    assert(strstr(ws_slice, "hasSchedHandlers") != NULL);
    assert(strstr(ws_slice, "schedulingHere") != NULL);
    assert(strstr(ws_slice, "dispatch_semaphore_wait(schedSem") != NULL);
    free(ws_slice);
    free(cbuf);

    FILE *qfp = fopen("../garnet_commands.m", "rb");
    if (!qfp) qfp = fopen("src/garnet-metal/garnet_commands.m", "rb");
    assert(qfp != NULL);
    assert(fseek(qfp, 0, SEEK_END) == 0);
    long qlen = ftell(qfp);
    assert(qlen > 0);
    rewind(qfp);
    char *qbuf = (char *)malloc((size_t)qlen + 1u);
    assert(qbuf != NULL);
    assert(fread(qbuf, 1u, (size_t)qlen, qfp) == (size_t)qlen);
    qbuf[qlen] = '\0';
    fclose(qfp);
    assert(strstr(qbuf, "rdna4FlushHeldCommandBuffers") != NULL);
    assert(strstr(qbuf, "rdna4FlushHeldAndCommit:") != NULL);
    assert(strstr(qbuf, "rdna4FlushFromHold") != NULL);
    assert(strstr(qbuf, "GM_HELD_CB_FLUSH_NS") != NULL);
    assert(strstr(qbuf, "_heldFlushTimerPending") != NULL);
    assert(strstr(qbuf, "dispatch_after(") != NULL);
    free(qbuf);
}

static void test_present_drawable_iosurface_handoff_plan(void) {
    /* Writeback CB without prior handoff publishes a new handoff group. */
    gm_cb_iosurface_handoff_plan_t p1 = gm_cb_plan_iosurface_handoff(true, 0u, false);
    assert(!p1.wait_prior_handoff && p1.publish_new_handoff && p1.require_async_retire);

    /* Writeback CB with prior handoff chains onto prior AND publishes a new handoff group. */
    gm_cb_iosurface_handoff_plan_t p2 = gm_cb_plan_iosurface_handoff(true, 0u, true);
    assert(p2.wait_prior_handoff && p2.publish_new_handoff && p2.require_async_retire);

    /* Empty presentDrawable CB following a pending writeback MUST wait on prior handoff
     * without overwriting the queue's writeback handoff slot. */
    gm_cb_iosurface_handoff_plan_t p3 = gm_cb_plan_iosurface_handoff(false, 1u, true);
    assert(p3.wait_prior_handoff && !p3.publish_new_handoff && p3.require_async_retire);

    /* presentDrawable CB with no prior writeback does not require handoff chaining. */
    gm_cb_iosurface_handoff_plan_t p4 = gm_cb_plan_iosurface_handoff(false, 1u, false);
    assert(!p4.wait_prior_handoff && !p4.publish_new_handoff && !p4.require_async_retire);

    /* Non-writeback, non-presenting CB does not spuriously block on a prior writeback. */
    gm_cb_iosurface_handoff_plan_t p5 = gm_cb_plan_iosurface_handoff(false, 0u, true);
    assert(!p5.wait_prior_handoff && !p5.publish_new_handoff && !p5.require_async_retire);
}

static void test_issue18_ios_timeout_quarantine_policy_and_source_pins(void) {
    /* Healthy GPU confirmed by RO seqno page must NOT brick the whole process's Metal device. */
    assert(!gm_cb_should_quarantine_device_on_ios_timeout(false, true, false));
    /* Real GPU hang or missing seqno page (fail-closed) or prior quarantine MUST quarantine. */
    assert(gm_cb_should_quarantine_device_on_ios_timeout(false, true, true));
    assert(gm_cb_should_quarantine_device_on_ios_timeout(false, false, false));
    assert(gm_cb_should_quarantine_device_on_ios_timeout(false, false, true));
    assert(gm_cb_should_quarantine_device_on_ios_timeout(true, true, false));

    /* Verify garnet_command_buffer.m wires per-CB unresolved retention + counter fast-path skip. */
    FILE *fp = fopen("../garnet_command_buffer.m", "rb");
    if (!fp) fp = fopen("src/garnet-metal/garnet_command_buffer.m", "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long flen = ftell(fp);
    assert(flen > 0);
    rewind(fp);
    char *cbuf = (char *)malloc((size_t)flen + 1u);
    assert(cbuf != NULL);
    assert(fread(cbuf, 1u, (size_t)flen, fp) == (size_t)flen);
    cbuf[flen] = '\0';
    fclose(fp);
    assert(strstr(cbuf, "gm_cb_should_quarantine_device_on_ios_timeout(") != NULL);
    assert(strstr(cbuf, "gm_cb_handle_unresolved_ios_timeout(") != NULL);
    assert(strstr(cbuf, "gm_cb_retain_unresolved(") != NULL);
    const char *ext_wait = strstr(cbuf, "- (void)rdna4AddExternalTimelineWait:");
    assert(ext_wait != NULL);
    assert(strstr(ext_wait, "get_semaphore_counter_value(") != NULL);
    free(cbuf);
}

static void test_managed_upload_rollback_on_helper_end_failure(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mmgr;
    gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
    gm_cmd_sched_t sched;
    assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

    gm_managed_buf_t b1, b2;
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b1) == VK_SUCCESS);
    assert(gm_managed_buf_create(&mmgr, 128ull << 10, false, NULL, &b2) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b1, mv.mock_clock_ns) == VK_SUCCESS);
    assert(gm_managed_promote_vram(&mmgr, &b2, mv.mock_clock_ns) == VK_SUCCESS);

    /* 1. Prepare + rollback restores drained dirty ranges, any_dirty_count, and clears managed_init_cmd. */
    assert(gm_managed_did_modify_range(&mmgr, &b1, 0ull, 4096ull));
    assert(gm_managed_did_modify_range(&mmgr, &b2, 8192ull, 4096ull));
    assert(atomic_load(&mmgr.any_dirty_count) == 2u);

    gm_cb_state_t cb1;
    gm_cb_state_init(&cb1, 101ull, (VkCommandBuffer)(uintptr_t)0xA101u);
    gm_cb_mark_global_managed_drain(&cb1);

    gm_managed_upload_rollback_t rb;
    gm_managed_upload_rollback_init(&rb);
    uint32_t nup = gm_cmd_sched_prepare_managed_uploads_rb(
        &sched, &cb1, (VkCommandBuffer)(uintptr_t)0xA102u, &rb);
    assert(nup == 2u);
    assert(cb1.managed_init_cmd == (VkCommandBuffer)(uintptr_t)0xA102u);
    assert(atomic_load(&mmgr.any_dirty_count) == 0u);
    assert(b1.dirty.count == 0u && b2.dirty.count == 0u);

    /* Simulate a concurrent host modification to b1 and destruction of b2 before rollback. */
    assert(gm_managed_did_modify_range(&mmgr, &b1, 16384ull, 4096ull));
    assert(atomic_load(&mmgr.any_dirty_count) == 1u);
    gm_managed_buf_destroy(&mmgr, &b2, 0ull);

    uint32_t restored = gm_cmd_sched_rollback_managed_uploads(&sched, &cb1, &rb);
    assert(restored == 1u); /* b1 restored; destroyed b2 skipped without UAF */
    assert(cb1.managed_init_cmd == VK_NULL_HANDLE);
    assert(atomic_load(&mmgr.any_dirty_count) == 1u);
    assert(b1.dirty.count == 2u); /* [0, 4096) restored + [16384, 20480) preserved */

    /* Next CB must observe and upload BOTH ranges on b1. */
    gm_cb_state_t cb2;
    gm_cb_state_init(&cb2, 102ull, (VkCommandBuffer)(uintptr_t)0xA103u);
    assert(gm_cb_touch_managed(&cb2, &b1));
    gm_managed_upload_rollback_init(&rb);
    nup = gm_cmd_sched_prepare_managed_uploads_rb(
        &sched, &cb2, (VkCommandBuffer)(uintptr_t)0xA104u, &rb);
    assert(nup == 2u && atomic_load(&mmgr.any_dirty_count) == 0u);

    /* 2. OOM fallback on rollback marks every live dual-copy buffer full-range dirty. */
    rb.oom = true;
    restored = gm_cmd_sched_rollback_managed_uploads(&sched, &cb2, &rb);
    assert(restored == 1u);
    assert(atomic_load(&mmgr.any_dirty_count) == 1u);
    assert(b1.dirty.count == 1u);
    const garnet_managed_range_t *r0 = garnet_managed_dirty_data(&b1.dirty);
    assert(r0 && r0[0].offset == 0ull && r0[0].length == b1.length);

    /* 3. Heap-spilled rollback (> GM_MANAGED_RB_INLINE_CAP ranges) restores cleanly without leaks. */
    gm_managed_upload_rollback_init(&rb);
    /* Drain initial full range first. */
    nup = gm_cmd_sched_prepare_managed_uploads_rb(&sched, &cb2, (VkCommandBuffer)(uintptr_t)0xA105u, &rb);
    assert(nup == 1u);
    gm_managed_upload_rollback_destroy(&rb);
    for (uint32_t i = 0u; i < 40u; ++i) {
        assert(gm_managed_did_modify_range(&mmgr, &b1, (uint64_t)i * 2048ull, 512ull));
    }
    gm_managed_upload_rollback_init(&rb);
    nup = gm_cmd_sched_prepare_managed_uploads_rb(&sched, &cb2, (VkCommandBuffer)(uintptr_t)0xA106u, &rb);
    assert(nup >= 1u && atomic_load(&mmgr.any_dirty_count) == 0u);
    restored = gm_cmd_sched_rollback_managed_uploads(&sched, &cb2, &rb);
    assert(restored == nup && atomic_load(&mmgr.any_dirty_count) == 1u);

    gm_cb_state_destroy(&cb1);
    gm_cb_state_destroy(&cb2);
    gm_managed_buf_destroy(&mmgr, &b1, 0ull);
    gm_cmd_sched_destroy(&sched);
    gm_managed_mgr_destroy(&mmgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_standin_iosurface_plane_alias_key_and_dedupe(void) {
    /* IOSurface plane alias keys: zero ios_id collapses to 0; high-bit ios_id keeps
     * full 32-bit width without clobbering distinct planes. */
    assert(gm_ios_plane_alias_key(0u, 0u) == 0ull);
    assert(gm_ios_plane_alias_key(0u, 3u) == 0ull);
    assert(gm_ios_plane_alias_key(1u, 0u) == 0x0000000100000000ull);
    assert(gm_ios_plane_alias_key(1u, 2u) == 0x0000000100000002ull);
    assert(gm_ios_plane_alias_key(0x80000000u, 0u) == 0x8000000000000000ull);
    assert(gm_ios_plane_alias_key(0x80000000u, 0xFFFFFFFFu) == 0x80000000FFFFFFFFull);
    assert(gm_ios_plane_alias_key(0xFFFFFFFFu, 0xFFFFFFFFu) == UINT64_MAX);
    assert(gm_ios_plane_alias_key(1u, 0u) != gm_ios_plane_alias_key(1u, 1u));
    assert(gm_ios_plane_alias_key(1u, 0u) != gm_ios_plane_alias_key(2u, 0u));

    /* Standin alias compatibility: matching distinct wrappers over same (ios, plane). */
    int ta = 1, tb = 2;
    const uint32_t fmt = GM_PF_RGBA8Unorm;
    assert(gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    /* Self-alias, null, distinct plane, mismatched geometry/format fail closed. */
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, NULL, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 1u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1280u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, GM_PF_BGRA8Unorm));
    /* ioaccel_vram, Class 2 _vsOwned, _iosLinear, missing IOSurface/VkImage rejected. */
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, true, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, true, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, true, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        false, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, true, false, false, false, 1920u, 1080u, fmt));
    assert(!gm_ios_standin_alias_copy_compatible(
        true, 42u, 0u, &ta, true, false, false, false, 1920u, 1080u, fmt,
        true, 42u, 0u, &tb, false, false, false, false, 1920u, 1080u, fmt));

    /* Writeback dedupe: last writer per plane kept; distinct planes of same IOSurface kept. */
    const uint64_t k_ios42_p0 = gm_ios_plane_alias_key(42u, 0u);
    const uint64_t k_ios42_p1 = gm_ios_plane_alias_key(42u, 1u);
    const uint64_t k_ios99_p0 = gm_ios_plane_alias_key(99u, 0u);
    /* Sequence A(p0) -> B(p0) -> C(p1): A skipped, B and C kept. */
    const uint64_t seq1[3] = { k_ios42_p0, k_ios42_p0, k_ios42_p1 };
    assert(!gm_ios_writeback_dedupe_last_wins(seq1, 3u, 0u));
    assert(gm_ios_writeback_dedupe_last_wins(seq1, 3u, 1u));
    assert(gm_ios_writeback_dedupe_last_wins(seq1, 3u, 2u));
    /* Sequence A(p0) -> B(p0) -> A(p0) -> C(other): only final A kept. */
    const uint64_t seq2[4] = { k_ios42_p0, k_ios42_p0, k_ios42_p0, k_ios99_p0 };
    assert(!gm_ios_writeback_dedupe_last_wins(seq2, 4u, 0u));
    assert(!gm_ios_writeback_dedupe_last_wins(seq2, 4u, 1u));
    assert(gm_ios_writeback_dedupe_last_wins(seq2, 4u, 2u));
    assert(gm_ios_writeback_dedupe_last_wins(seq2, 4u, 3u));
    /* Same IOSurface different planes both kept; zero key never wins/never skipped. */
    const uint64_t seq3[4] = { k_ios42_p0, k_ios42_p1, 0ull, k_ios42_p1 };
    assert(gm_ios_writeback_dedupe_last_wins(seq3, 4u, 0u));
    assert(!gm_ios_writeback_dedupe_last_wins(seq3, 4u, 1u));
    assert(!gm_ios_writeback_dedupe_last_wins(seq3, 4u, 2u));
    assert(gm_ios_writeback_dedupe_last_wins(seq3, 4u, 3u));
    assert(!gm_ios_writeback_dedupe_last_wins(NULL, 3u, 0u));
    assert(!gm_ios_writeback_dedupe_last_wins(seq1, 3u, 3u));

    /* Cross-unit source wiring: CB lazily allocates writer maps only when a standin IOSurface
     * is written, notes writers in rdna4IOWritten:, and clears alias state on pool teardown. */
    FILE *cbFp = fopen("../garnet_command_buffer.m", "rb");
    if (!cbFp) cbFp = fopen("src/garnet-metal/garnet_command_buffer.m", "rb");
    assert(cbFp != NULL);
    assert(fseek(cbFp, 0, SEEK_END) == 0);
    long cbLen = ftell(cbFp);
    assert(cbLen > 0);
    rewind(cbFp);
    char *cbBuf = (char *)malloc((size_t)cbLen + 1u);
    assert(cbBuf != NULL);
    assert(fread(cbBuf, 1u, (size_t)cbLen, cbFp) == (size_t)cbLen);
    cbBuf[cbLen] = '\0';
    fclose(cbFp);
    assert(strstr(cbBuf, "[self rdna4NoteIOSPlaneWriter:root]") != NULL);
    assert(strstr(cbBuf, "gm_ios_writeback_dedupe_last_wins(") != NULL);
    assert(strstr(cbBuf, "rdna4IOSPlaneWriterFor:") != NULL);
    assert(strstr(cbBuf, "_iosPlaneWriters = nil;") != NULL);
    free(cbBuf);

    FILE *texFp = fopen("../garnet_textures.m", "rb");
    if (!texFp) texFp = fopen("src/garnet-metal/garnet_textures.m", "rb");
    assert(texFp != NULL);
    assert(fseek(texFp, 0, SEEK_END) == 0);
    long texLen = ftell(texFp);
    assert(texLen > 0);
    rewind(texFp);
    char *texBuf = (char *)malloc((size_t)texLen + 1u);
    assert(texBuf != NULL);
    assert(fread(texBuf, 1u, (size_t)texLen, texFp) == (size_t)texLen);
    texBuf[texLen] = '\0';
    fclose(texFp);
    assert(strstr(texBuf, "[cb rdna4IOSPlaneWriterFor:root]") != NULL);
    assert(strstr(texBuf, "gm_ios_standin_alias_copy_compatible(") != NULL);
    assert(strstr(texBuf, "gm_ios_emit_standin_alias_copy(") != NULL);
    assert(strstr(texBuf, "vk.cmd_copy_image(") != NULL || strstr(texBuf, "cmd_copy_image(") != NULL);
    free(texBuf);
}

static VkResult g_forced_submit_result;

static VKAPI_ATTR VkResult VKAPI_CALL mock_forced_queue_submit(
    VkQueue q, uint32_t count, const VkSubmitInfo *submits, VkFence fence) {
    if (g_forced_submit_result != VK_SUCCESS) return g_forced_submit_result;
    return g_real_mock_queue_submit(q, count, submits, fence);
}

/* A failed vkQueueSubmit must not leave a timeline value that nothing will signal. */
static void test_failed_submit_leaves_no_unsignaled_timeline_value(void) {
    static const VkResult results[] = {
        VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
        VK_ERROR_DEVICE_LOST, VK_ERROR_UNKNOWN,
    };
    for (unsigned i = 0u; i < sizeof(results) / sizeof(results[0]); ++i) {
        const bool unchanged = i < 2u;
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        g_real_mock_queue_submit = vk.queue_submit;
        vk.queue_submit = mock_forced_queue_submit;
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        gm_memory_pool_t pool;
        gm_memory_pool_init(&pool, &dev, 32ull << 20);
        gm_managed_mgr_t mmgr;
        gm_managed_mgr_init(&mmgr, &dev, &pool, 8ull << 30);
        gm_cmd_sched_t sched;
        assert(gm_cmd_sched_init(&sched, &dev, &mmgr, &pool, false) == VK_SUCCESS);

        gm_cb_state_t failed, next;
        gm_cb_state_init(&failed, 1u, (VkCommandBuffer)(uintptr_t)0x1000u);
        gm_cb_state_init(&next, 2u, (VkCommandBuffer)(uintptr_t)0x2000u);

        g_forced_submit_result = results[i];
        assert(gm_cmd_sched_submit(&sched, &failed) == results[i]);
        assert(failed.status == GM_CB_STATUS_ERROR);
        assert(failed.signal_val == 0ull);
        assert(failed.submit_indeterminate == !unchanged);
        assert(gm_vk_is_quarantined(&dev) == !unchanged);

        g_forced_submit_result = VK_SUCCESS;
        if (unchanged) {
            assert(atomic_load(&sched.gfx_signal_seq) == 0ull);
            assert(gm_cmd_sched_submit(&sched, &next) == VK_SUCCESS);
            assert(next.signal_val == 1ull);
            assert(gm_cmd_sched_complete_up_to(&sched, &next) == 1u);
        } else {
            /* Rejected before reaching the queue, so its own state is known. */
            assert(gm_cmd_sched_submit(&sched, &next) == results[i]);
            assert(next.signal_val == 0ull);
            assert(!next.submit_indeterminate);
        }

        gm_cb_state_destroy(&failed);
        gm_cb_state_destroy(&next);
        gm_cmd_sched_destroy(&sched);
        gm_managed_mgr_destroy(&mmgr);
        gm_memory_pool_destroy(&pool);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }
}

/* The upload path of a queue that submits for itself (Metal 4). */
static void test_external_managed_upload(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    gm_memory_pool_t pool;
    gm_memory_pool_init(&pool, &dev, 32ull << 20);
    gm_managed_mgr_t mgr;
    gm_managed_mgr_init(&mgr, &dev, &pool, 8ull << 30);
    gm_managed_buf_t buf;
    assert(gm_managed_buf_create(&mgr, 1ull << 20, false, NULL, &buf) == VK_SUCCESS);
    assert(buf.managed_dual);
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0x1000u;
    const uint32_t copies = mv.copy_buf_calls;
    gm_managed_external_upload_t up;
    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t value = 0ull;

    assert(gm_managed_did_modify_range(&mgr, &buf, 0ull, 4096ull));
    assert(gm_managed_external_upload_begin(&up, &dev, &mgr, &pool, cmd, true) == 1u);
    assert(mv.copy_buf_calls == copies + 1u);
    assert(up.signal_val == 1ull && up.serial != 0ull);
    assert(atomic_load(&buf.last_use_serial) == up.serial);
    assert(pthread_mutex_trylock(&mgr.submit_mu) != 0);
    /* A failed submission leaves the ranges dirty and publishes nothing. */
    gm_managed_external_upload_end(&up, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    assert(buf.dirty.count == 1u && atomic_load(&mgr.any_dirty_count) == 1u);
    assert(atomic_load(&mgr.managed_upload) == 0ull && atomic_load(&mgr.prep_active) == 0u);
    assert(!gm_managed_prior_upload_wait(&dev, &mgr, false, &sem, &value));

    assert(gm_managed_external_upload_begin(&up, &dev, &mgr, &pool, cmd, true) == 1u);
    gm_managed_external_upload_end(&up, VK_SUCCESS);
    assert(buf.dirty.count == 0u && atomic_load(&mgr.any_dirty_count) == 0u);
    /* Only the other queue has to wait, and only until the value is reached. */
    assert(!gm_managed_prior_upload_wait(&dev, &mgr, true, &sem, &value));
    assert(gm_managed_prior_upload_wait(&dev, &mgr, false, &sem, &value));
    assert(sem == mgr.managed_timeline && value == 1ull);
    gm_memory_pool_complete_serial(&pool, up.serial);

    assert(gm_managed_external_upload_begin(&up, &dev, &mgr, &pool, cmd, false) == 0u);
    assert(up.serial == 0ull && up.signal_val == 0ull);
    gm_managed_external_upload_end(&up, VK_SUCCESS);

    gm_managed_buf_destroy(&mgr, &buf, 0ull);
    gm_managed_mgr_destroy(&mgr);
    gm_memory_pool_destroy(&pool);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_external_managed_upload();
    test_failed_submit_leaves_no_unsignaled_timeline_value();
    test_pipelining_fifo_and_superseded_dispcopy();
    test_cb_scoped_managed_filter_and_gfx12_dst_stage();
    test_v021_sched_peek_oldest_and_over256_managed_drain();
    test_timeline_syncobj_export_and_enosys_fallback();
    test_linear_init_preamble_and_compute_queue_stage_mask();
    test_cross_queue_out_of_order_retire_no_uaf_and_serial_watermark();
    test_empty_cb_skip_and_ext_timeline_waits();
    test_event_seg_plan_ios_import_and_rpbuf_size();
    test_targeted_indirect_compute_barrier_and_source_pins();
    test_commit_and_hold_and_wait_sched_pins();
    test_present_drawable_iosurface_handoff_plan();
    test_issue18_ios_timeout_quarantine_policy_and_source_pins();
    test_managed_upload_rollback_on_helper_end_failure();
    test_standin_iosurface_plane_alias_key_and_dedupe();
    {
        /* WindowServer must bypass the coalesced shared timeline waiter; non-WS uses it when ready. */
        assert(garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 0, 1ull, 0) == 1);
        assert(garnet_qp_can_use_timeline_waiter(1, 1, 1, 1, 0, 1ull, 0) == 0);
        assert(garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 0, 1ull, 1) == 0);
        assert(garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 1, 1ull, 0) == 0);
        assert(garnet_qp_can_use_timeline_waiter(1, 1, 1, 0, 0, 0ull, 0) == 0);
        assert(garnet_qp_can_use_timeline_waiter(0, 1, 1, 0, 0, 1ull, 0) == 0);
        assert(garnet_qp_can_use_timeline_waiter(1, 0, 1, 0, 0, 1ull, 0) == 0);
        assert(garnet_qp_can_use_timeline_waiter(1, 1, 0, 0, 0, 1ull, 0) == 0);

        /* Timeline entry disposition: completed entries always succeed; timeout fails >= head; hard errors drain all. */
        assert(garnet_qp_tl_entry_action(0, 0, 5ull, 5ull, 5ull) == 1);
        assert(garnet_qp_tl_entry_action(0, 0, 5ull, 4ull, 5ull) == 0);
        assert(garnet_qp_tl_entry_action(-2, 1, 5ull, 3ull, 3ull) == 1);
        assert(garnet_qp_tl_entry_action(-2, 1, 5ull, 3ull, 4ull) == 0);
        assert(garnet_qp_tl_entry_action(-2, 1, 5ull, 3ull, 5ull) == 2);
        assert(garnet_qp_tl_entry_action(-2, 1, 5ull, 3ull, 6ull) == 2);
        assert(garnet_qp_tl_entry_action(-4, 0, 5ull, 3ull, 4ull) == 2);
    }
    puts("PASS test-core-command-sched");
    return 0;
}
