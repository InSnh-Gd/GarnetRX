/*
 * gm_command_sched.c - Implementation of 4-deep bounded multi-CB pipelining,
 * superseded dispCopyVk elision, strict FIFO completion, timeline semaphores,
 * CB-scoped Managed dirty filtering, upload barriers, and cblog.
 */
#include "gm_command_sched.h"

#include <unistd.h>

void gm_cb_state_init(gm_cb_state_t *cb, uint64_t cb_id, VkCommandBuffer vk_cmd) {
    if (!cb) return;
    memset(cb, 0, sizeof(*cb));
    cb->cb_id = cb_id;
    cb->vk_cmd = vk_cmd;
    atomic_init(&cb->status, GM_CB_STATUS_NOT_ENQUEUED);
}

static void gm_cb_release_encode_refs(gm_cb_state_t *cb) {
    if (!cb || !cb->touched_encode_held) return;
    cb->touched_encode_held = false;
    gm_managed_buf_t **arr = cb->touched_heap ? cb->touched_heap : cb->touched_inline;
    for (uint32_t i = 0u; i < cb->touched_count; ++i) {
        gm_managed_buf_t *b = arr[i];
        if (!b) continue;
        uint32_t prev = atomic_fetch_sub_explicit(&b->encode_refs, 1u, memory_order_acq_rel);
        if (prev <= 1u) {
            if (prev == 0u) atomic_store_explicit(&b->encode_refs, 0u, memory_order_release);
            b->in_encode_segment = false;
        }
    }
}

void gm_cb_state_destroy(gm_cb_state_t *cb) {
    if (!cb) return;
    gm_cb_release_encode_refs(cb);
    free(cb->touched_heap);
    memset(cb, 0, sizeof(*cb));
}

void gm_cb_fail(gm_cb_state_t *cb, int err_code) {
    if (!cb) return;
    cb->status = GM_CB_STATUS_ERROR;
    if (cb->error_code == 0) cb->error_code = err_code ? err_code : -EACCES;
}

bool gm_cb_touch_managed(gm_cb_state_t *cb, gm_managed_buf_t *buf) {
    if (!cb || !buf) return false;
    gm_managed_buf_t **arr = cb->touched_heap ? cb->touched_heap : cb->touched_inline;
    for (uint32_t i = 0u; i < cb->touched_count; ++i) {
        if (arr[i] == buf) return true;
    }
    if (!cb->touched_heap && cb->touched_count < GM_CB_MAX_TOUCHED_INLINE) {
        cb->touched_inline[cb->touched_count++] = buf;
        atomic_fetch_add_explicit(&buf->encode_refs, 1u, memory_order_acq_rel);
        buf->in_encode_segment = true;
        cb->touched_encode_held = true;
        return true;
    }
    if (!cb->touched_heap) {
        uint32_t cap = GM_CB_MAX_TOUCHED_INLINE * 2u;
        gm_managed_buf_t **h = (gm_managed_buf_t **)malloc(cap * sizeof(*h));
        if (!h) {
            /* Fail closed to global drain if we cannot track touched buffers (still PM4-eligible). */
            cb->needs_global_managed_drain = true;
            return false;
        }
        memcpy(h, cb->touched_inline, cb->touched_count * sizeof(*h));
        cb->touched_heap = h;
        cb->touched_heap_cap = cap;
    } else if (cb->touched_count == cb->touched_heap_cap) {
        uint32_t cap = cb->touched_heap_cap * 2u;
        gm_managed_buf_t **h = (gm_managed_buf_t **)realloc(cb->touched_heap, cap * sizeof(*h));
        if (!h) {
            cb->needs_global_managed_drain = true;
            return false;
        }
        cb->touched_heap = h;
        cb->touched_heap_cap = cap;
    }
    cb->touched_heap[cb->touched_count++] = buf;
    atomic_fetch_add_explicit(&buf->encode_refs, 1u, memory_order_acq_rel);
    buf->in_encode_segment = true;
    cb->touched_encode_held = true;
    return true;
}

void gm_cb_mark_global_managed_drain(gm_cb_state_t *cb) {
    if (cb) cb->needs_global_managed_drain = true;
}

void gm_cb_mark_indirect_argbuf_or_rt(gm_cb_state_t *cb) {
    if (cb) {
        cb->needs_global_managed_drain = true;
        cb->uses_indirect_argbuf_or_rt = true;
    }
}

void gm_cb_note_managed_consumer_stages(gm_cb_state_t *cb, VkPipelineStageFlags stages) {
    if (cb) cb->managed_dst_stages |= stages;
}

VkPipelineStageFlags gm_managed_upload_dst_stage(bool uses_compute_queue,
                                                 VkPipelineStageFlags recorded_stages,
                                                 bool fail_closed_global) {
    if (uses_compute_queue) {
        return VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
               VK_PIPELINE_STAGE_TRANSFER_BIT |
               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    if (fail_closed_global || recorded_stages == 0u) {
        return VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    return recorded_stages;
}

bool gm_cb_add_ext_timeline_wait(gm_cb_state_t *cb, VkSemaphore sem, uint64_t val,
                                 VkPipelineStageFlags stage) {
    if (!cb || sem == VK_NULL_HANDLE || val == 0ull) return true;
    VkPipelineStageFlags eff_stage = stage ? stage : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    for (uint32_t i = 0u; i < cb->ext_wait_count; ++i) {
        if (cb->ext_wait_sems[i] == sem) {
            if (val > cb->ext_wait_vals[i]) cb->ext_wait_vals[i] = val;
            cb->ext_wait_stages[i] |= eff_stage;
            return true;
        }
    }
    if (cb->ext_wait_count >= GM_CB_MAX_EXT_WAITS) return false;
    cb->ext_wait_sems[cb->ext_wait_count] = sem;
    cb->ext_wait_vals[cb->ext_wait_count] = val;
    cb->ext_wait_stages[cb->ext_wait_count] = eff_stage;
    cb->ext_wait_count++;
    return true;
}

bool gm_cmd_sched_has_gpu_timeline_bridge(const gm_cmd_sched_t *s) {
    return s != NULL &&
           s->gfx_timeline != VK_NULL_HANDLE &&
           s->compute_timeline != VK_NULL_HANDLE &&
           s->gfx_tl_khandle != 0u &&
           s->compute_tl_khandle != 0u;
}

void gm_cb_note_iosurface_write(gm_cb_state_t *cb, bool is_linear) {
    (void)is_linear;
    /* Both linear-backed and copy-back-backed IOSurface writes defer scheduled publication. */
    if (cb) cb->schedule_after_publish = true;
}

bool gm_cb_check_writeback_writable(gm_cb_state_t *cb, bool is_host_readonly) {
    if (is_host_readonly) {
        gm_cb_fail(cb, -EACCES);
        return false;
    }
    return true;
}

VkPipelineStageFlags gm_sched_narrow_dst_stage(uint32_t segment_work_mask) {
    VkPipelineStageFlags dst = 0u;
    if (segment_work_mask & GM_SEG_WORK_COMPUTE)
        dst |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (segment_work_mask & GM_SEG_WORK_BLIT)
        dst |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (segment_work_mask & GM_SEG_WORK_RENDER_DRAW) {
        dst |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    if (segment_work_mask & GM_SEG_WORK_RENDER_INDEX)
        dst |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (segment_work_mask & GM_SEG_WORK_RENDER_INDIRECT)
        dst |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    if (segment_work_mask & GM_SEG_WORK_RT)
        dst |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
               VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    if (dst == 0u)
        dst = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    return dst;
}

void gm_cb_emit_compute_barrier(const gm_vk_device_t *vkd,
                                VkCommandBuffer cmd,
                                uint32_t dirty,
                                bool is_compute_queue,
                                bool indirect,
                                VkBuffer ind_buf,
                                uint64_t ind_offset,
                                uint64_t ind_size) {
    if (!vkd || !vkd->ok || cmd == VK_NULL_HANDLE || !dirty) return;
    const bool targeted_indirect = (indirect && ind_buf != VK_NULL_HANDLE && ind_size > 0ull);
    if (vkd->feats.synchronization2 && vkd->vk.cmd_pipeline_barrier2) {
        VkPipelineStageFlags2 src_stage = 0ull;
        VkAccessFlags2 src_access = 0ull;
        if (dirty & GM_SEG_DIRTY_FULL) {
            src_stage = is_compute_queue
                ? (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT)
                : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            src_access = VK_ACCESS_2_MEMORY_WRITE_BIT;
        } else {
            if (dirty & GM_SEG_DIRTY_COMPUTE) {
                src_stage |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                src_access |= VK_ACCESS_2_SHADER_WRITE_BIT;
            }
            if (dirty & GM_SEG_DIRTY_TRANSFER) {
                src_stage |= VK_PIPELINE_STAGE_2_TRANSFER_BIT;
                src_access |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
            }
            if (!is_compute_queue && (dirty & GM_SEG_DIRTY_GRAPHICS)) {
                src_stage |= VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
                src_access |= VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            }
            if (!is_compute_queue && (dirty & GM_SEG_DIRTY_RT)) {
                src_stage |= VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR |
                             VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                src_access |= VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
            }
            if (src_stage == 0ull) {
                src_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                src_access = VK_ACCESS_2_MEMORY_WRITE_BIT;
            }
        }
        VkPipelineStageFlags2 dst_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        VkAccessFlags2 dst_access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                                    VK_ACCESS_2_UNIFORM_READ_BIT;
        if (indirect && !targeted_indirect) {
            dst_stage |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
            dst_access |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        }
        VkMemoryBarrier2 mb2 = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
        };
        VkBufferMemoryBarrier2 bmb2 = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = ind_buf,
            .offset = ind_offset,
            .size = ind_size,
        };
        VkDependencyInfo dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb2,
            .bufferMemoryBarrierCount = targeted_indirect ? 1u : 0u,
            .pBufferMemoryBarriers = targeted_indirect ? &bmb2 : NULL,
        };
        vkd->vk.cmd_pipeline_barrier2(cmd, &dep);
        return;
    }

    if (!vkd->vk.cmd_pipeline_barrier) return;
    VkPipelineStageFlags src_stage = 0u;
    VkAccessFlags src_access = 0u;
    if (dirty & GM_SEG_DIRTY_FULL) {
        src_stage = is_compute_queue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        src_access = VK_ACCESS_MEMORY_WRITE_BIT;
    } else {
        if (dirty & GM_SEG_DIRTY_COMPUTE) {
            src_stage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            src_access |= VK_ACCESS_SHADER_WRITE_BIT;
        }
        if (dirty & GM_SEG_DIRTY_TRANSFER) {
            src_stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
            src_access |= VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        if (!is_compute_queue && (dirty & GM_SEG_DIRTY_GRAPHICS)) {
            src_stage |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
            src_access |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        if (!is_compute_queue && (dirty & GM_SEG_DIRTY_RT)) {
            src_stage |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
            src_access |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        }
        if (src_stage == 0u) {
            src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            src_access = VK_ACCESS_MEMORY_WRITE_BIT;
        }
    }
    VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkAccessFlags dst_access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                               VK_ACCESS_UNIFORM_READ_BIT;
    if (indirect && !targeted_indirect) {
        dst_stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        dst_access |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
    }
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
    };
    vkd->vk.cmd_pipeline_barrier(cmd, src_stage, dst_stage, 0u, 1u, &mb, 0u, NULL, 0u, NULL);
    if (targeted_indirect) {
        VkBufferMemoryBarrier bmb = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = src_access,
            .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = ind_buf,
            .offset = ind_offset,
            .size = ind_size,
        };
        vkd->vk.cmd_pipeline_barrier(cmd, src_stage, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                                     0u, 0u, NULL, 1u, &bmb, 0u, NULL);
    }
}

static VkSemaphore gm_create_timeline_sem(gm_vk_device_t *vkd) {
    if (!vkd || !vkd->vk.create_semaphore) return VK_NULL_HANDLE;
    VkSemaphoreTypeCreateInfo tci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0ull,
    };
    VkSemaphoreCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = vkd->feats.timeline_semaphore ? &tci : NULL,
    };
    VkSemaphore sem = VK_NULL_HANDLE;
    if (vkd->vk.create_semaphore(vkd->dev, &sci, NULL, &sem) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return sem;
}

VkResult gm_cmd_sched_init(gm_cmd_sched_t *s, gm_vk_device_t *vkd,
                           gm_managed_mgr_t *mmgr, gm_memory_pool_t *pool,
                           bool force_serial_queue) {
    if (!s || !vkd) return VK_ERROR_INITIALIZATION_FAILED;
    memset(s, 0, sizeof(*s));
    s->vkd = vkd;
    s->managed_mgr = mmgr;
    s->pool = pool;
    gm_mutex_init(&s->sched_mu, GM_LOCK_RANK_CACHE, "sched_mu");
    bool serial_kill = force_serial_queue || (access(GM_SERIAL_QUEUE_KILL, F_OK) == 0);
    uint32_t depth = garnet_qp_choose_max_inflight(serial_kill ? 1 : 0, vkd->is_ws ? 1 : 0);
    if (depth < 1u) depth = 1u;
    if (depth > GM_QPIPE_MAX_DEPTH) depth = GM_QPIPE_MAX_DEPTH;
    s->max_inflight = depth;
    s->next_cb_id = 1ull;
    atomic_init(&s->gfx_signal_seq, 0ull);
    atomic_init(&s->compute_signal_seq, 0ull);
    atomic_init(&s->managed_upload, 0ull);
    atomic_init(&s->event_segments_in_flight, 0u);

    s->gfx_timeline     = gm_create_timeline_sem(vkd);
    s->compute_timeline = gm_create_timeline_sem(vkd);
    s->managed_timeline = gm_create_timeline_sem(vkd);
    if (vkd->feats.timeline_semaphore && vkd->vk.radv_export_timeline_syncobj_v1) {
        uint32_t kh = 0u;
        if (s->gfx_timeline != VK_NULL_HANDLE &&
            vkd->vk.radv_export_timeline_syncobj_v1(vkd->dev, s->gfx_timeline, &kh) == 0 &&
            kh != 0u) {
            s->gfx_tl_khandle = kh;
        }
        kh = 0u;
        if (s->compute_timeline != VK_NULL_HANDLE &&
            vkd->vk.radv_export_timeline_syncobj_v1(vkd->dev, s->compute_timeline, &kh) == 0 &&
            kh != 0u) {
            s->compute_tl_khandle = kh;
        }
    }
    gm_cblog_init(&s->cblog);
    return VK_SUCCESS;
}

void gm_cmd_sched_destroy(gm_cmd_sched_t *s) {
    if (!s) return;
    if (s->vkd && s->vkd->vk.destroy_semaphore) {
        if (s->gfx_timeline != VK_NULL_HANDLE)
            s->vkd->vk.destroy_semaphore(s->vkd->dev, s->gfx_timeline, NULL);
        if (s->compute_timeline != VK_NULL_HANDLE)
            s->vkd->vk.destroy_semaphore(s->vkd->dev, s->compute_timeline, NULL);
        if (s->managed_timeline != VK_NULL_HANDLE)
            s->vkd->vk.destroy_semaphore(s->vkd->dev, s->managed_timeline, NULL);
    }
    gm_mutex_destroy(&s->sched_mu);
    memset(s, 0, sizeof(*s));
}

static uint32_t gm_cmd_sched_elide_superseded_disp_locked(gm_cmd_sched_t *s, uint32_t sid,
                                                          uint64_t newer_order) {
    uint32_t elided = 0u;
    for (uint32_t i = 0u; i < s->fifo_count; ++i) {
        uint32_t idx = (s->fifo_head + i) % GM_QPIPE_MAX_DEPTH;
        gm_cb_state_t *cb = s->fifo[idx];
        if (cb && cb->has_disp_copy && !cb->disp_copy_superseded &&
            cb->disp_sid == sid && cb->disp_commit_order < newer_order) {
            cb->disp_copy_superseded = true;
            s->disp_copies_elided++;
            s->cblog.cur.skipped_copies++;
            elided++;
        }
    }
    return elided;
}

static void gm_managed_rb_push(gm_managed_upload_rollback_t *rb,
                               uint64_t buf_id,
                               garnet_managed_range_t range) {
    if (!rb || rb->oom || range.length == 0ull) return;
    if (!rb->heap_entries && rb->count < GM_MANAGED_RB_INLINE_CAP) {
        rb->inline_entries[rb->count++] = (gm_managed_rollback_entry_t){
            .buf_id = buf_id,
            .range = range,
        };
        return;
    }
    if (!rb->heap_entries) {
        uint32_t new_cap = GM_MANAGED_RB_INLINE_CAP * 2u;
        gm_managed_rollback_entry_t *arr = (gm_managed_rollback_entry_t *)malloc(
            (size_t)new_cap * sizeof(*arr));
        if (!arr) {
            rb->oom = true;
            return;
        }
        memcpy(arr, rb->inline_entries, (size_t)rb->count * sizeof(*arr));
        rb->heap_entries = arr;
        rb->cap = new_cap;
    } else if (rb->count >= rb->cap) {
        if (rb->cap > (UINT32_MAX / 2u)) {
            rb->oom = true;
            return;
        }
        uint32_t new_cap = rb->cap * 2u;
        gm_managed_rollback_entry_t *arr = (gm_managed_rollback_entry_t *)realloc(
            rb->heap_entries, (size_t)new_cap * sizeof(*arr));
        if (!arr) {
            rb->oom = true;
            return;
        }
        rb->heap_entries = arr;
        rb->cap = new_cap;
    }
    rb->heap_entries[rb->count++] = (gm_managed_rollback_entry_t){
        .buf_id = buf_id,
        .range = range,
    };
}

static uint32_t gm_emit_buf_dirty_copies_locked(gm_cmd_sched_t *s, gm_managed_buf_t *b,
                                                VkCommandBuffer upload_cmd,
                                                bool is_compute_queue,
                                                bool *emitted_pre_barrier,
                                                gm_managed_upload_rollback_t *rb) {
    if (!s || !s->managed_mgr || !b || !b->managed_dual) return 0u;
    uint32_t total = 0u;
    while (b->dirty.count > 0u) {
        garnet_managed_range_t ranges[GARNET_MANAGED_MAX_RANGES];
        uint32_t n = gm_managed_drain_buf_dirty_locked(s->managed_mgr, b, ranges, GARNET_MANAGED_MAX_RANGES);
        if (n == 0u) break;
        if (rb) {
            for (uint32_t i = 0u; i < n; ++i) {
                gm_managed_rb_push(rb, b->id, ranges[i]);
            }
        }
        if (upload_cmd != VK_NULL_HANDLE && s->vkd && s->vkd->vk.cmd_copy_buffer) {
            if (emitted_pre_barrier && !*emitted_pre_barrier && s->vkd->vk.cmd_pipeline_barrier) {
                /* Pre-transfer WAR/WAW barrier so prior in-flight GPU reads/writes finish before
                 * shadow->vram copy overwrites VRAM. */
                VkMemoryBarrier pre = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                };
                VkPipelineStageFlags pre_src = is_compute_queue
                    ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                    : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                s->vkd->vk.cmd_pipeline_barrier(upload_cmd, pre_src,
                                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                0u, 1u, &pre, 0u, NULL, 0u, NULL);
                *emitted_pre_barrier = true;
            }
            VkBufferCopy copies[GARNET_MANAGED_MAX_RANGES];
            for (uint32_t i = 0u; i < n; ++i) {
                copies[i] = (VkBufferCopy){
                    .srcOffset = ranges[i].offset,
                    .dstOffset = ranges[i].offset,
                    .size      = ranges[i].length,
                };
            }
            s->vkd->vk.cmd_copy_buffer(upload_cmd, b->shadow_buf, b->vram_buf, n, copies);
        }
        s->managed_ranges_uploaded += n;
        total += n;
    }
    return total;
}

static uint32_t gm_emit_buf_dirty_copies(gm_cmd_sched_t *s, gm_managed_buf_t *b,
                                         VkCommandBuffer upload_cmd,
                                         bool is_compute_queue,
                                         bool *emitted_pre_barrier,
                                         gm_managed_upload_rollback_t *rb) {
    if (!s || !s->managed_mgr || !b || !b->managed_dual) return 0u;
    gm_mutex_lock(&s->managed_mgr->mu);
    uint32_t n = gm_emit_buf_dirty_copies_locked(s, b, upload_cmd, is_compute_queue, emitted_pre_barrier, rb);
    gm_mutex_unlock(&s->managed_mgr->mu);
    return n;
}

uint32_t gm_cmd_sched_prepare_managed_uploads_rb(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                                 VkCommandBuffer upload_cmd,
                                                 gm_managed_upload_rollback_t *rb) {
    if (!s || !s->managed_mgr || !cb) return 0u;
    if (atomic_load_explicit(&s->managed_mgr->any_dirty_count, memory_order_acquire) == 0u)
        return 0u;

    uint32_t total_ranges = 0u;
    bool emitted_pre = false;
    if (cb->needs_global_managed_drain || cb->uses_indirect_argbuf_or_rt) {
        /* Fail closed: iterate the ENTIRE managed list under managed_mgr->mu (no 256 cap, no UAF). */
        s->managed_global_flushes++;
        gm_mutex_lock(&s->managed_mgr->mu);
        for (gm_managed_buf_t *b = s->managed_mgr->head; b; b = b->next) {
            if (b->managed_dual && b->dirty.count > 0u)
                total_ranges += gm_emit_buf_dirty_copies_locked(
                    s, b, upload_cmd, cb->uses_compute_queue, &emitted_pre, rb);
        }
        gm_mutex_unlock(&s->managed_mgr->mu);
    } else {
        /* CB-scoped dirty upload filtering: only buffers touched by this CB. */
        s->managed_cb_scoped_flushes++;
        gm_managed_buf_t **arr = cb->touched_heap ? cb->touched_heap : cb->touched_inline;
        for (uint32_t i = 0u; i < cb->touched_count; ++i) {
            total_ranges += gm_emit_buf_dirty_copies(
                s, arr[i], upload_cmd, cb->uses_compute_queue, &emitted_pre, rb);
        }
    }

    if (total_ranges > 0u) {
        /* Narrow GFX-queue barrier dstStage to the CB's recorded consumer stages when
         * CB-scoped; fail closed to ALL_COMMANDS_BIT when global/indirect or unset. */
        VkPipelineStageFlags dst_stage = gm_managed_upload_dst_stage(
            cb->uses_compute_queue, cb->managed_dst_stages,
            cb->needs_global_managed_drain || cb->uses_indirect_argbuf_or_rt);
        s->last_barrier_dst_stage = dst_stage;
        if (upload_cmd != VK_NULL_HANDLE && s->vkd && s->vkd->vk.cmd_pipeline_barrier) {
            VkMemoryBarrier mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            s->vkd->vk.cmd_pipeline_barrier(upload_cmd,
                                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                                            dst_stage,
                                            0u, 1u, &mb, 0u, NULL, 0u, NULL);
        }
        cb->managed_init_cmd = upload_cmd;
    }
    return total_ranges;
}

uint32_t gm_cmd_sched_prepare_managed_uploads(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                              VkCommandBuffer upload_cmd) {
    return gm_cmd_sched_prepare_managed_uploads_rb(s, cb, upload_cmd, NULL);
}

uint32_t gm_cmd_sched_rollback_managed_uploads(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                               gm_managed_upload_rollback_t *rb) {
    if (cb) cb->managed_init_cmd = VK_NULL_HANDLE;
    if (!s || !s->managed_mgr || !rb) {
        if (rb) gm_managed_upload_rollback_destroy(rb);
        return 0u;
    }
    if (!rb->oom && rb->count == 0u) {
        gm_managed_upload_rollback_destroy(rb);
        return 0u;
    }

    gm_managed_mgr_t *mgr = s->managed_mgr;
    uint32_t restored = 0u;
    gm_mutex_lock(&mgr->mu);
    if (rb->oom) {
        for (gm_managed_buf_t *b = mgr->head; b; b = b->next) {
            if (!b->managed_dual || b->destroying || b->length == 0ull) continue;
            const bool was_empty = (b->dirty.count == 0u);
            if (garnet_managed_dirty_add(&b->dirty, b->length, 0ull, b->length) &&
                was_empty && b->dirty.count > 0u) {
                atomic_fetch_add_explicit(&mgr->any_dirty_count, 1u, memory_order_acq_rel);
            }
            restored++;
        }
    } else {
        const gm_managed_rollback_entry_t *arr =
            rb->heap_entries ? rb->heap_entries : rb->inline_entries;
        uint64_t cached_id = 0ull;
        gm_managed_buf_t *cached_buf = NULL;
        for (uint32_t i = 0u; i < rb->count; ++i) {
            const uint64_t id = arr[i].buf_id;
            if (id == 0ull) continue;
            gm_managed_buf_t *b = NULL;
            if (cached_buf && cached_id == id) {
                b = cached_buf;
            } else {
                for (gm_managed_buf_t *cur = mgr->head; cur; cur = cur->next) {
                    if (cur->id == id) {
                        b = cur;
                        break;
                    }
                }
                cached_id = id;
                cached_buf = b;
            }
            if (!b || !b->managed_dual || b->destroying || b->length == 0ull) continue;
            const bool was_empty = (b->dirty.count == 0u);
            if (garnet_managed_dirty_add(&b->dirty, b->length,
                                         arr[i].range.offset, arr[i].range.length) &&
                was_empty && b->dirty.count > 0u) {
                atomic_fetch_add_explicit(&mgr->any_dirty_count, 1u, memory_order_acq_rel);
            }
            restored++;
        }
    }
    gm_mutex_unlock(&mgr->mu);
    gm_managed_upload_rollback_destroy(rb);
    return restored;
}

uint32_t gm_managed_external_upload_begin(gm_managed_external_upload_t *u, gm_vk_device_t *vkd,
                                          gm_managed_mgr_t *mgr, gm_memory_pool_t *pool,
                                          VkCommandBuffer upload_cmd, bool compute_queue) {
    memset(u, 0, sizeof(*u));
    u->mgr = mgr;
    u->pool = pool;
    u->compute_queue = compute_queue;
    gm_managed_upload_rollback_init(&u->rb);
    atomic_fetch_add_explicit(&mgr->prep_active, 1u, memory_order_acq_rel);
    pthread_mutex_lock(&mgr->submit_mu);

    gm_cmd_sched_t sched = { .vkd = vkd, .managed_mgr = mgr };
    gm_cb_state_t cb;
    gm_cb_state_init(&cb, 0ull, VK_NULL_HANDLE);
    cb.uses_compute_queue = compute_queue;
    cb.needs_global_managed_drain = true;
    const uint32_t ranges = gm_cmd_sched_prepare_managed_uploads_rb(&sched, &cb, upload_cmd, &u->rb);
    gm_cb_state_destroy(&cb);
    if (ranges == 0u) return 0u;

    u->serial = gm_memory_pool_next_serial(pool);
    gm_mutex_lock(&mgr->mu);
    for (gm_managed_buf_t *b = mgr->head; b; b = b->next) {
        if (b->managed_dual)
            atomic_store_explicit(&b->last_use_serial, u->serial, memory_order_release);
    }
    gm_mutex_unlock(&mgr->mu);
    if (mgr->managed_timeline != VK_NULL_HANDLE) {
        u->signal_sem = mgr->managed_timeline;
        u->signal_val = (atomic_load_explicit(&mgr->managed_upload, memory_order_acquire) >> 1u) + 1ull;
    }
    return ranges;
}

void gm_managed_external_upload_end(gm_managed_external_upload_t *u, VkResult submit_result) {
    if (submit_result == VK_SUCCESS) {
        if (u->signal_val != 0ull) {
            atomic_store_explicit(&u->mgr->managed_upload,
                                  (u->signal_val << 1u) | (uint64_t)u->compute_queue,
                                  memory_order_release);
        }
        gm_managed_upload_rollback_destroy(&u->rb);
    } else {
        gm_cmd_sched_t sched = { .managed_mgr = u->mgr };
        (void)gm_cmd_sched_rollback_managed_uploads(&sched, NULL, &u->rb);
        gm_memory_pool_complete_serial(u->pool, u->serial);
        u->serial = 0ull;
    }
    pthread_mutex_unlock(&u->mgr->submit_mu);
    atomic_fetch_sub_explicit(&u->mgr->prep_active, 1u, memory_order_acq_rel);
}

bool gm_managed_prior_upload_wait(gm_vk_device_t *vkd, gm_managed_mgr_t *mgr, bool compute_queue,
                                  VkSemaphore *sem, uint64_t *value) {
    const uint64_t upload = atomic_load_explicit(&mgr->managed_upload, memory_order_acquire);
    const uint64_t pending = upload >> 1u;
    if (pending == 0ull || mgr->managed_timeline == VK_NULL_HANDLE ||
        ((upload & 1u) != 0u) == compute_queue ||
        pending <= atomic_load_explicit(&mgr->managed_completed_seq, memory_order_acquire))
        return false;
    uint64_t reached = 0ull;
    if (vkd->vk.get_semaphore_counter_value &&
        vkd->vk.get_semaphore_counter_value(vkd->dev, mgr->managed_timeline, &reached) == VK_SUCCESS &&
        reached >= pending)
        return false;
    *sem = mgr->managed_timeline;
    *value = pending;
    return true;
}

VkResult gm_cmd_sched_submit(gm_cmd_sched_t *s, gm_cb_state_t *cb) {
    if (!s || !s->vkd || !cb) return VK_ERROR_INITIALIZATION_FAILED;
    if (gm_vk_is_quarantined(s->vkd)) {
        gm_cb_fail(cb, -EIO);
        return gm_vk_fault_code(s->vkd);
    }
    if (cb->status == GM_CB_STATUS_ERROR)
        return VK_ERROR_NOT_PERMITTED_KHR;

    /* Atomically reserve a FIFO slot under sched_mu before acquiring queue mutex (Rank 2)
     * so concurrent gfx + compute submissions never TOCTOU-overflow GM_QPIPE_MAX_DEPTH. */
    gm_mutex_lock(&s->sched_mu);
    if (s->fifo_count + s->reserved_inflight >= s->max_inflight) {
        gm_mutex_unlock(&s->sched_mu);
        return VK_NOT_READY;
    }
    s->reserved_inflight++;
    gm_mutex_unlock(&s->sched_mu);

    gm_mutex_t *qmu = cb->uses_compute_queue ? &s->vkd->compute_q_mu : &s->vkd->queue_mu;
    VkQueue q = cb->uses_compute_queue ? s->vkd->compute_q : s->vkd->gfx_q;

    gm_mutex_lock(qmu);
    if (cb->has_disp_copy && !cb->disp_copy_superseded) {
        gm_mutex_lock(&s->sched_mu);
        (void)gm_cmd_sched_elide_superseded_disp_locked(s, cb->disp_sid, cb->disp_commit_order);
        gm_mutex_unlock(&s->sched_mu);
    }

    VkCommandBuffer cmds[4];
    uint32_t ncmds = 0u;
    if (cb->managed_init_cmd != VK_NULL_HANDLE) cmds[ncmds++] = cb->managed_init_cmd;
    if (cb->linear_init_cmd != VK_NULL_HANDLE) cmds[ncmds++] = cb->linear_init_cmd;
    if (cb->vk_cmd != VK_NULL_HANDLE) cmds[ncmds++] = cb->vk_cmd;
    if (cb->has_disp_copy && !cb->disp_copy_superseded && cb->disp_copy_cmd != VK_NULL_HANDLE)
        cmds[ncmds++] = cb->disp_copy_cmd;

    /* Empty command buffers with no external/managed waits and no in-flight async
     * event-segment CBs do not submit a 0-CB wait/signal ioctl; they inherit the
     * active queue's current timeline point and preserve FIFO order. */
    if (ncmds == 0u && cb->ext_wait_count == 0u && cb->wait_managed_val == 0ull &&
        atomic_load_explicit(&s->event_segments_in_flight, memory_order_acquire) == 0u) {
        uint64_t comp_cur = atomic_load_explicit(&s->compute_signal_seq, memory_order_acquire);
        uint64_t gfx_cur  = atomic_load_explicit(&s->gfx_signal_seq, memory_order_acquire);
        if (cb->uses_compute_queue) {
            cb->signal_val = comp_cur ? comp_cur : cb->wait_compute_val;
            if (cb->signal_val == 0ull && (gfx_cur || cb->wait_gfx_val)) {
                cb->uses_compute_queue = false;
                cb->signal_val = gfx_cur ? gfx_cur : cb->wait_gfx_val;
            }
        } else {
            cb->signal_val = gfx_cur ? gfx_cur : cb->wait_gfx_val;
            if (cb->signal_val == 0ull && (comp_cur || cb->wait_compute_val)) {
                cb->uses_compute_queue = true;
                cb->signal_val = comp_cur ? comp_cur : cb->wait_compute_val;
            }
        }
        cb->submit_serial = s->pool ? gm_memory_pool_next_serial(s->pool) : cb->signal_val;
        gm_cb_release_encode_refs(cb);
        gm_mutex_lock(&s->sched_mu);
        if (s->reserved_inflight > 0u) s->reserved_inflight--;
        uint32_t tail_idx = (s->fifo_head + s->fifo_count) % GM_QPIPE_MAX_DEPTH;
        cb->retired = false;
        s->fifo[tail_idx] = cb;
        s->fifo_retired[tail_idx] = false;
        s->fifo_count++;
        s->cur_inflight = s->fifo_count;
        cb->status = GM_CB_STATUS_SCHEDULED;
        s->cblog.cur.submitted++;
        gm_mutex_unlock(&s->sched_mu);
        gm_mutex_unlock(qmu);
        return VK_SUCCESS;
    }

    uint64_t sig_val = cb->uses_compute_queue
        ? (atomic_fetch_add_explicit(&s->compute_signal_seq, 1ull, memory_order_acq_rel) + 1ull)
        : (atomic_fetch_add_explicit(&s->gfx_signal_seq, 1ull, memory_order_acq_rel) + 1ull);
    cb->signal_val = sig_val;
    cb->submit_serial = s->pool ? gm_memory_pool_next_serial(s->pool) : sig_val;

    /* Stamp managed buffers touched by this CB with submit_serial so demotion skips in-flight,
     * then release encode-segment holds now that encoding for this CB is sealed. */
    gm_managed_buf_t **arr = cb->touched_heap ? cb->touched_heap : cb->touched_inline;
    for (uint32_t i = 0u; i < cb->touched_count; ++i) {
        if (arr[i])
            atomic_store_explicit(&arr[i]->last_use_serial, cb->submit_serial, memory_order_release);
    }
    gm_cb_release_encode_refs(cb);

    const bool use_global_mgd = (s->managed_mgr != NULL && s->managed_mgr->managed_timeline != VK_NULL_HANDLE);
    VkSemaphore mgd_sem = use_global_mgd ? s->managed_mgr->managed_timeline : s->managed_timeline;
    _Atomic uint64_t *managed_upload = use_global_mgd ? &s->managed_mgr->managed_upload : &s->managed_upload;
    const uint64_t prior_upload = atomic_load_explicit(managed_upload, memory_order_acquire);
    const uint64_t cur_mgd = prior_upload >> 1u;
    const VkQueue upload_q = (prior_upload & 1u) ? s->vkd->compute_q : s->vkd->gfx_q;

    /* Cross-queue / cross-MTLCommandQueue Managed upload coherency: sample prior global
     * Managed upload timeline before signaling this CB's own upload. */
    if (mgd_sem != VK_NULL_HANDLE && q != upload_q &&
        (cb->managed_init_cmd != VK_NULL_HANDLE || cb->touched_count > 0u ||
         cb->needs_global_managed_drain || cb->uses_indirect_argbuf_or_rt)) {
        if (cur_mgd > 0ull) {
            uint64_t done_mgd = use_global_mgd
                ? atomic_load_explicit(&s->managed_mgr->managed_completed_seq, memory_order_acquire)
                : 0ull;
            if (cur_mgd > done_mgd && s->vkd->vk.get_semaphore_counter_value) {
                uint64_t hw_val = 0ull;
                if (s->vkd->vk.get_semaphore_counter_value(s->vkd->dev, mgd_sem, &hw_val) == VK_SUCCESS &&
                    hw_val > done_mgd) {
                    done_mgd = hw_val;
                    if (use_global_mgd) {
                        uint64_t prev = atomic_load_explicit(&s->managed_mgr->managed_completed_seq,
                                                             memory_order_relaxed);
                        while (hw_val > prev &&
                               !atomic_compare_exchange_weak_explicit(
                                   &s->managed_mgr->managed_completed_seq, &prev, hw_val,
                                   memory_order_release, memory_order_relaxed)) {}
                    }
                }
            }
            if (cur_mgd > done_mgd && cur_mgd > cb->wait_managed_val) {
                cb->wait_managed_val = cur_mgd;
            }
        }
    }

    VkSemaphore wait_sems[8];
    uint64_t wait_vals[8];
    VkPipelineStageFlags wait_stages[8];
    uint32_t nwaits = 0u;
    if (cb->wait_gfx_val > 0ull && s->gfx_timeline != VK_NULL_HANDLE) {
        wait_sems[nwaits] = s->gfx_timeline;
        wait_vals[nwaits] = cb->wait_gfx_val;
        wait_stages[nwaits] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        nwaits++;
    }
    if (cb->wait_compute_val > 0ull && s->compute_timeline != VK_NULL_HANDLE) {
        wait_sems[nwaits] = s->compute_timeline;
        wait_vals[nwaits] = cb->wait_compute_val;
        wait_stages[nwaits] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        nwaits++;
    }
    if (cb->wait_managed_val > 0ull && mgd_sem != VK_NULL_HANDLE) {
        wait_sems[nwaits] = mgd_sem;
        wait_vals[nwaits] = cb->wait_managed_val;
        wait_stages[nwaits] = cb->uses_compute_queue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        nwaits++;
    }
    for (uint32_t i = 0u; i < cb->ext_wait_count && nwaits < 8u; ++i) {
        if (cb->ext_wait_sems[i] == VK_NULL_HANDLE || cb->ext_wait_vals[i] == 0ull) continue;
        VkPipelineStageFlags st = cb->ext_wait_stages[i]
            ? cb->ext_wait_stages[i]
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        if (cb->uses_compute_queue) {
            st &= ~(VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
            if (st == 0u) st = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        bool merged = false;
        for (uint32_t j = 0u; j < nwaits; ++j) {
            if (wait_sems[j] == cb->ext_wait_sems[i]) {
                if (cb->ext_wait_vals[i] > wait_vals[j]) wait_vals[j] = cb->ext_wait_vals[i];
                wait_stages[j] |= st;
                merged = true;
                break;
            }
        }
        if (merged) continue;
        wait_sems[nwaits] = cb->ext_wait_sems[i];
        wait_vals[nwaits] = cb->ext_wait_vals[i];
        wait_stages[nwaits] = st;
        nwaits++;
    }

    VkSemaphore sig_sems[2];
    uint64_t sig_vals[2];
    uint32_t nsigs = 0u;
    VkSemaphore main_sem = cb->uses_compute_queue ? s->compute_timeline : s->gfx_timeline;
    if (main_sem != VK_NULL_HANDLE) {
        sig_sems[nsigs] = main_sem;
        sig_vals[nsigs] = sig_val;
        nsigs++;
    }
    uint64_t mseq = 0ull;
    if (cb->managed_init_cmd != VK_NULL_HANDLE && mgd_sem != VK_NULL_HANDLE) {
        // Managed preparation serializes upload submissions across both Vulkan queues.
        mseq = cur_mgd + 1ull;
        sig_sems[nsigs] = mgd_sem;
        sig_vals[nsigs] = mseq;
        nsigs++;
    }

    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = nwaits,
        .pWaitSemaphoreValues = nwaits ? wait_vals : NULL,
        .signalSemaphoreValueCount = nsigs,
        .pSignalSemaphoreValues = nsigs ? sig_vals : NULL,
    };
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = (s->vkd->feats.timeline_semaphore && (nwaits || nsigs)) ? &tsi : NULL,
        .waitSemaphoreCount = nwaits,
        .pWaitSemaphores = nwaits ? wait_sems : NULL,
        .pWaitDstStageMask = nwaits ? wait_stages : NULL,
        .commandBufferCount = ncmds,
        .pCommandBuffers = ncmds ? cmds : NULL,
        .signalSemaphoreCount = nsigs,
        .pSignalSemaphores = nsigs ? sig_sems : NULL,
    };

    VkResult r = VK_SUCCESS;
    if (s->vkd->bar.full_bar || s->vkd->bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF)
        gm_wc_sfence();
    if (s->vkd->vk.queue_submit)
        r = s->vkd->vk.queue_submit(q, 1u, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) {
        /* Only the out-of-memory results guarantee that the queue is untouched. */
        const bool unchanged = r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY;
        cb->submit_indeterminate = !unchanged;
        /* Nothing will signal sig_val: do not let this CB or a later one wait for it. */
        cb->signal_val = 0ull;
        if (unchanged) {
            uint64_t taken = sig_val;
            (void)atomic_compare_exchange_strong_explicit(
                cb->uses_compute_queue ? &s->compute_signal_seq : &s->gfx_signal_seq,
                &taken, sig_val - 1ull, memory_order_acq_rel, memory_order_relaxed);
        }
        // A failed upload has already drained its dirty ranges.
        if (!unchanged || cb->managed_init_cmd != VK_NULL_HANDLE)
            gm_vk_quarantine(s->vkd, r);
        gm_cb_fail(cb, -EIO);
        gm_mutex_lock(&s->sched_mu);
        if (s->reserved_inflight > 0u) s->reserved_inflight--;
        gm_mutex_unlock(&s->sched_mu);
        gm_mutex_unlock(qmu);
        if (s->pool && cb->submit_serial) gm_memory_pool_complete_serial(s->pool, cb->submit_serial);
        return r;
    }
    if (mseq) {
        atomic_store_explicit(managed_upload, (mseq << 1u) | (uint64_t)cb->uses_compute_queue,
                              memory_order_release);
    }

    gm_mutex_lock(&s->sched_mu);
    if (s->reserved_inflight > 0u) s->reserved_inflight--;
    uint32_t tail_idx = (s->fifo_head + s->fifo_count) % GM_QPIPE_MAX_DEPTH;
    cb->retired = false;
    s->fifo[tail_idx] = cb;
    s->fifo_retired[tail_idx] = false;
    s->fifo_count++;
    s->cur_inflight = s->fifo_count;
    cb->status = GM_CB_STATUS_SCHEDULED;
    s->cblog.cur.submitted++;
    gm_mutex_unlock(&s->sched_mu);
    gm_mutex_unlock(qmu);
    return VK_SUCCESS;
}

static void gm_cmd_sched_drain_retired_head_locked(gm_cmd_sched_t *s) {
    while (s->fifo_count > 0u && s->fifo_retired[s->fifo_head]) {
        s->fifo[s->fifo_head] = NULL;
        s->fifo_retired[s->fifo_head] = false;
        s->fifo_head = (s->fifo_head + 1u) % GM_QPIPE_MAX_DEPTH;
        s->fifo_count--;
    }
    s->cur_inflight = s->fifo_count;
}

static gm_cb_state_t *gm_cmd_sched_pop_head_locked(gm_cmd_sched_t *s, uint64_t *out_serial) {
    if (out_serial) *out_serial = 0ull;
    gm_cmd_sched_drain_retired_head_locked(s);
    if (s->fifo_count == 0u) return NULL;
    gm_cb_state_t *cb = s->fifo[s->fifo_head];
    s->fifo[s->fifo_head] = NULL;
    s->fifo_retired[s->fifo_head] = false;
    s->fifo_head = (s->fifo_head + 1u) % GM_QPIPE_MAX_DEPTH;
    s->fifo_count--;
    gm_cmd_sched_drain_retired_head_locked(s);
    if (cb) {
        cb->retired = true;
        if (cb->status != GM_CB_STATUS_ERROR) cb->status = GM_CB_STATUS_COMPLETED;
        if (out_serial) *out_serial = cb->submit_serial;
        s->cblog.cur.completed++;
    }
    return cb;
}

gm_cb_state_t *gm_cmd_sched_complete_next_fifo(gm_cmd_sched_t *s) {
    if (!s) return NULL;
    uint64_t ser = 0ull;
    gm_mutex_lock(&s->sched_mu);
    gm_cb_state_t *cb = gm_cmd_sched_pop_head_locked(s, &ser);
    gm_mutex_unlock(&s->sched_mu);
    if (cb && s->pool && ser) gm_memory_pool_complete_serial(s->pool, ser);
    return cb;
}

bool gm_cmd_sched_peek_oldest(gm_cmd_sched_t *s, uint64_t *out_signal_val,
                              bool *out_uses_compute_queue) {
    if (!s) return false;
    gm_mutex_lock(&s->sched_mu);
    gm_cmd_sched_drain_retired_head_locked(s);
    if (s->fifo_count == 0u || !s->fifo[s->fifo_head]) {
        gm_mutex_unlock(&s->sched_mu);
        return false;
    }
    gm_cb_state_t *oldest = s->fifo[s->fifo_head];
    if (out_signal_val) *out_signal_val = oldest->signal_val;
    if (out_uses_compute_queue) *out_uses_compute_queue = oldest->uses_compute_queue;
    gm_mutex_unlock(&s->sched_mu);
    return true;
}

gm_cb_state_t *gm_cmd_sched_complete_if_head(gm_cmd_sched_t *s, uint64_t signal_val,
                                             bool uses_compute_queue) {
    if (!s) return NULL;
    uint64_t ser = 0ull;
    gm_cb_state_t *cb = NULL;
    gm_mutex_lock(&s->sched_mu);
    gm_cmd_sched_drain_retired_head_locked(s);
    if (s->fifo_count > 0u && s->fifo[s->fifo_head]) {
        gm_cb_state_t *head = s->fifo[s->fifo_head];
        if (head->signal_val == signal_val && head->uses_compute_queue == uses_compute_queue) {
            cb = gm_cmd_sched_pop_head_locked(s, &ser);
        }
    }
    gm_mutex_unlock(&s->sched_mu);
    if (cb && s->pool && ser) gm_memory_pool_complete_serial(s->pool, ser);
    return cb;
}

uint32_t gm_cmd_sched_complete_up_to(gm_cmd_sched_t *s, const gm_cb_state_t *target) {
    if (!s || !target) return 0u;
    uint64_t done_sers[GM_QPIPE_MAX_DEPTH];
    uint32_t ndone = 0u;
    uint32_t retired_cnt = 0u;
    gm_mutex_lock(&s->sched_mu);
    gm_cmd_sched_drain_retired_head_locked(s);
    uint32_t target_pos = UINT32_MAX;
    for (uint32_t i = 0u; i < s->fifo_count; ++i) {
        uint32_t idx = (s->fifo_head + i) % GM_QPIPE_MAX_DEPTH;
        if (!s->fifo_retired[idx] && s->fifo[idx] == target) {
            target_pos = i;
            break;
        }
    }
    if (target_pos != UINT32_MAX) {
        /* Retire target and any earlier same-queue CBs with signal_val <= target->signal_val,
         * clearing their FIFO slots immediately so freed gm_cb_state_t* never linger in fifo[]. */
        for (uint32_t i = 0u; i <= target_pos; ++i) {
            uint32_t idx = (s->fifo_head + i) % GM_QPIPE_MAX_DEPTH;
            if (s->fifo_retired[idx] || !s->fifo[idx]) continue;
            gm_cb_state_t *entry = s->fifo[idx];
            if (entry == target ||
                (entry->uses_compute_queue == target->uses_compute_queue &&
                 entry->signal_val <= target->signal_val)) {
                entry->retired = true;
                if (entry->status != GM_CB_STATUS_ERROR) entry->status = GM_CB_STATUS_COMPLETED;
                if (entry->submit_serial && ndone < GM_QPIPE_MAX_DEPTH)
                    done_sers[ndone++] = entry->submit_serial;
                s->fifo[idx] = NULL;
                s->fifo_retired[idx] = true;
                s->cblog.cur.completed++;
                retired_cnt++;
            }
        }
        gm_cmd_sched_drain_retired_head_locked(s);
    }
    gm_mutex_unlock(&s->sched_mu);
    if (s->pool) {
        for (uint32_t i = 0u; i < ndone; ++i)
            gm_memory_pool_complete_serial(s->pool, done_sers[i]);
    }
    return retired_cnt;
}

void gm_cblog_init(gm_cblog_t *log) {
    if (log) memset(log, 0, sizeof(*log));
}

void gm_cblog_flush_interval(gm_cblog_t *log, uint64_t now_ns) {
    if (!log) return;
    log->cur.interval_ns = now_ns;
    log->ring[log->head] = log->cur;
    log->head = (log->head + 1u) % GM_CBLOG_RING_CAP;
    if (log->count < GM_CBLOG_RING_CAP) log->count++;
    memset(&log->cur, 0, sizeof(log->cur));
}
