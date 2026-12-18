/*
 * gm_sdma_blit.c - async SDMA 7.0 native blit/copy planner, multi-chunk
 * segmenter, and Vulkan transfer queue submission helper.
 */
#include "gm_sdma_blit.h"

static bool gm_sdma_ranges_overlap(uint64_t a_off, uint64_t b_off, uint64_t size) {
    /* Caller has already verified a_off + size and b_off + size do not overflow. */
    return !(a_off + size <= b_off || b_off + size <= a_off);
}

static uint64_t gm_sdma_effective_chunk_bytes(const gm_sdma_blit_caps_t *caps) {
    uint64_t c = (caps && caps->max_chunk_bytes > 0ull)
                     ? caps->max_chunk_bytes
                     : GM_SDMA_BLIT_CHUNK_MAX_BYTES;
    if (c < GM_SDMA_BLIT_CHUNK_MIN_BYTES) c = GM_SDMA_BLIT_CHUNK_MIN_BYTES;
    /* Keep chunk size a multiple of 4 bytes so every segment stays dword-aligned. */
    c &= ~(GM_SDMA_BLIT_ALIGN_BYTES - 1ull);
    if (c < GM_SDMA_BLIT_CHUNK_MIN_BYTES) c = GM_SDMA_BLIT_CHUNK_MIN_BYTES;
    return c;
}

gm_sdma_blit_caps_t gm_sdma_blit_caps_from_device(const gm_vk_device_t *vkd,
                                                  uint32_t sdma_ring_flags,
                                                  bool disabled_by_env) {
    gm_sdma_blit_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    caps.sdma_ring_flags = sdma_ring_flags;
    caps.has_vk_transfer_queue = (vkd && vkd->ok && vkd->async_transfer_on &&
                                  vkd->transfer_q != VK_NULL_HANDLE &&
                                  vkd->transfer_qfi != vkd->gfx_qfi);
    caps.disabled_by_env = disabled_by_env;
    caps.async_min_bytes = GM_SDMA_BLIT_ASYNC_MIN_BYTES;
    caps.max_chunk_bytes = GM_SDMA_BLIT_CHUNK_MAX_BYTES;
    return caps;
}

gm_sdma_copy_plan_t gm_sdma_blit_plan_copy(const gm_sdma_blit_caps_t *caps,
                                           const gm_sdma_copy_req_t *req) {
    gm_sdma_copy_plan_t plan;
    memset(&plan, 0, sizeof(plan));

    if (!req) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_INVALID_ARGS;
        plan.err_code = -EINVAL;
        return plan;
    }
    if (req->dst_read_only) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_DST_READ_ONLY;
        plan.err_code = -EACCES;
        return plan;
    }
    if (req->src == VK_NULL_HANDLE || req->dst == VK_NULL_HANDLE || req->copy_size == 0ull) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_INVALID_ARGS;
        plan.err_code = -EINVAL;
        return plan;
    }
    if (req->src_off > req->src_len || req->copy_size > req->src_len - req->src_off ||
        req->dst_off > req->dst_len || req->copy_size > req->dst_len - req->dst_off) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
        plan.err_code = -ERANGE;
        return plan;
    }

    const uint64_t chunk_bytes = gm_sdma_effective_chunk_bytes(caps);
    const uint64_t min_bytes = (caps && caps->async_min_bytes > 0ull)
                                   ? caps->async_min_bytes
                                   : GM_SDMA_BLIT_ASYNC_MIN_BYTES;

    /* Overlapping self-copy cannot be split across independent SDMA packets. */
    if (req->src == req->dst && gm_sdma_ranges_overlap(req->src_off, req->dst_off, req->copy_size)) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_OVERLAP;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    /* Host-only non-GPU buffers stay on the inline fallback path. */
    if (req->src_host_only || req->dst_host_only) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_HOST_ONLY;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    /* SDMA 7.0 linear copies require 4-byte dword alignment on offsets and size. */
    if ((req->src_off & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
        (req->dst_off & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
        (req->copy_size & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_UNALIGNED;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    const bool async_enabled = caps && !caps->disabled_by_env &&
        (((caps->sdma_ring_flags & GARNET_SDMA_RING_F_KERNEL_ASYNC) != 0u) ||
         caps->has_vk_transfer_queue);
    if (!async_enabled) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_NO_ASYNC_ENGINE;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    if (req->copy_size < min_bytes) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_BELOW_THRESHOLD;
        plan.chunk_bytes = req->copy_size;
        plan.segment_count = 1ull;
        return plan;
    }

    plan.route = GM_SDMA_ROUTE_ASYNC_SDMA;
    plan.reason = GM_SDMA_REASON_OK;
    plan.err_code = 0;
    plan.chunk_bytes = chunk_bytes;
    plan.segment_count = (req->copy_size / chunk_bytes) +
                         ((req->copy_size % chunk_bytes) != 0ull ? 1ull : 0ull);
    return plan;
}

bool gm_sdma_blit_record_copy(gm_vk_device_t *vkd,
                              gm_cb_state_t *cb,
                              VkCommandBuffer cmd,
                              const gm_sdma_blit_caps_t *caps,
                              const gm_sdma_copy_req_t *req,
                              gm_sdma_async_chunk_fn async_fn,
                              void *async_ctx,
                              gm_sdma_blit_stats_t *stats_out,
                              gm_sdma_copy_plan_t *plan_out) {
    gm_sdma_copy_plan_t plan = gm_sdma_blit_plan_copy(caps, req);
    if (plan_out) *plan_out = plan;

    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) {
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }

    if (plan.route == GM_SDMA_ROUTE_REJECT) {
        if (plan.err_code == -EACCES || plan.err_code == -ERANGE) {
            gm_cb_fail(cb, plan.err_code);
        }
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }

    if (plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK) {
        bool ok = gm_blit_record_copy_buffer(vkd, cb, cmd,
                                             req->src, req->src_off, req->src_len,
                                             req->dst, req->dst_off, req->dst_len,
                                             req->dst_read_only, req->copy_size);
        if (stats_out) {
            if (ok) {
                stats_out->fallback_copies++;
                stats_out->fallback_bytes += req->copy_size;
            } else {
                stats_out->rejected_copies++;
            }
        }
        return ok;
    }

    /* GM_SDMA_ROUTE_ASYNC_SDMA: emit exact <= chunk_bytes segments with zero 1 MiB cap. */
    uint64_t done = 0ull;
    uint64_t seg_idx = 0ull;

    if (async_fn) {
        while (done < req->copy_size) {
            uint64_t rem = req->copy_size - done;
            uint64_t seg_sz = (rem > plan.chunk_bytes) ? plan.chunk_bytes : rem;
            int rc = async_fn(async_ctx,
                              req->src, req->src_off + done,
                              req->dst, req->dst_off + done,
                              seg_sz, seg_idx, plan.segment_count);
            if (rc != 0) {
                /* Safe fallback for any remaining bytes if async ring submission declines. */
                bool fb_ok = gm_blit_record_copy_buffer(vkd, cb, cmd,
                                                        req->src, req->src_off + done, req->src_len,
                                                        req->dst, req->dst_off + done, req->dst_len,
                                                        req->dst_read_only, rem);
                if (stats_out) {
                    if (done > 0ull) {
                        stats_out->async_bytes += done;
                        stats_out->async_segments += seg_idx;
                    }
                    if (fb_ok) {
                        stats_out->fallback_copies++;
                        stats_out->fallback_bytes += rem;
                    } else {
                        stats_out->rejected_copies++;
                    }
                }
                return fb_ok;
            }
            done += seg_sz;
            seg_idx++;
        }
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    } else {
        VkBufferCopy batch[GM_SDMA_BLIT_REGION_BATCH];
        while (done < req->copy_size) {
            uint32_t n = 0u;
            while (done < req->copy_size && n < GM_SDMA_BLIT_REGION_BATCH) {
                uint64_t rem = req->copy_size - done;
                uint64_t seg_sz = (rem > plan.chunk_bytes) ? plan.chunk_bytes : rem;
                batch[n++] = (VkBufferCopy){
                    .srcOffset = req->src_off + done,
                    .dstOffset = req->dst_off + done,
                    .size      = seg_sz,
                };
                done += seg_sz;
                seg_idx++;
            }
            if (n > 0u && vkd->vk.cmd_copy_buffer) {
                vkd->vk.cmd_copy_buffer(cmd, req->src, req->dst, n, batch);
            }
        }
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    }

    if (stats_out) {
        stats_out->async_copies++;
        stats_out->async_bytes += req->copy_size;
        stats_out->async_segments += seg_idx;
    }
    return true;
}

VkResult gm_sdma_blit_submit_transfer(gm_vk_device_t *vkd,
                                      VkCommandBuffer transfer_cmd,
                                      VkSemaphore wait_sem, uint64_t wait_val,
                                      VkSemaphore signal_sem, uint64_t signal_val,
                                      VkFence fence) {
    if (!vkd || !vkd->ok || transfer_cmd == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (gm_vk_is_quarantined(vkd))
        return gm_vk_fault_code(vkd);
    if (!vkd->vk.queue_submit)
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool use_xfer = vkd->async_transfer_on && vkd->transfer_q != VK_NULL_HANDLE;
    VkQueue q = use_xfer ? vkd->transfer_q : vkd->gfx_q;
    gm_mutex_t *mu = use_xfer ? &vkd->transfer_q_mu : &vkd->queue_mu;
    if (q == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType                     = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount   = (wait_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pWaitSemaphoreValues      = (wait_sem != VK_NULL_HANDLE) ? &wait_val : NULL,
        .signalSemaphoreValueCount = (signal_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pSignalSemaphoreValues    = (signal_sem != VK_NULL_HANDLE) ? &signal_val : NULL,
    };
    const bool use_timeline = (wait_sem != VK_NULL_HANDLE && wait_val > 0ull) ||
                              (signal_sem != VK_NULL_HANDLE && signal_val > 0ull);
    if (use_timeline && !vkd->feats.timeline_semaphore)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    VkSubmitInfo si = {
        .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext                = use_timeline ? &tsi : NULL,
        .waitSemaphoreCount   = (wait_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pWaitSemaphores      = (wait_sem != VK_NULL_HANDLE) ? &wait_sem : NULL,
        .pWaitDstStageMask    = (wait_sem != VK_NULL_HANDLE) ? &wait_stage : NULL,
        .commandBufferCount   = 1u,
        .pCommandBuffers      = &transfer_cmd,
        .signalSemaphoreCount = (signal_sem != VK_NULL_HANDLE) ? 1u : 0u,
        .pSignalSemaphores    = (signal_sem != VK_NULL_HANDLE) ? &signal_sem : NULL,
    };

    gm_mutex_lock(mu);
    VkResult r = vkd->vk.queue_submit(q, 1u, &si, fence);
    gm_mutex_unlock(mu);

    if (r == VK_ERROR_DEVICE_LOST) {
        gm_vk_quarantine(vkd, r);
    }
    return r;
}

/* ---- Async Buffer <-> Texture Transfer Routing & Timeline Handoff ---- */

bool gm_sdma_vk_fmt_is_depth_stencil(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_S8_UINT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
        return true;
    default:
        return false;
    }
}

static inline bool gm_sdma_req_is_depth_stencil(const gm_sdma_buf_tex_req_t *req) {
    if (!req) return false;
    return req->is_depth_stencil ||
           ((req->aspect_mask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0u) ||
           gm_sdma_vk_fmt_is_depth_stencil(req->img_vk_fmt);
}

static inline uint32_t gm_sdma_buf_tex_effective_bpp(const gm_sdma_buf_tex_req_t *req) {
    if (!req || req->bpp == 0u) return 0u;
    const VkImageAspectFlags aspect = req->aspect_mask ? req->aspect_mask : VK_IMAGE_ASPECT_COLOR_BIT;
    VkFormat vk_fmt = req->img_vk_fmt;
    if (vk_fmt == VK_FORMAT_UNDEFINED && req->is_depth_stencil && req->bpp == 8u &&
        aspect == VK_IMAGE_ASPECT_DEPTH_BIT) {
        vk_fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    }
    return gm_tex_copy_bpp(vk_fmt, req->bpp, aspect);
}

static void gm_sdma_fill_buf_img_region(const gm_sdma_buf_tex_req_t *req,
                                        uint64_t buf_off,
                                        int32_t oy,
                                        int32_t oz,
                                        uint32_t h,
                                        uint32_t d,
                                        VkBufferImageCopy *out) {
    const uint32_t bd = req->block_dim ? req->block_dim : 1u;
    const uint32_t eff_bpp = gm_sdma_buf_tex_effective_bpp(req);
    const uint32_t bpp = eff_bpp ? eff_bpp : 4u;
    const uint64_t row_blocks = ((uint64_t)(req->width ? req->width : 1u) + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    const uint64_t eff_row_bytes = req->bytes_per_row ? req->bytes_per_row : (row_blocks * (uint64_t)bpp);
    const bool multi_depth = req->is_3d && d > 1u;
    *out = (VkBufferImageCopy){
        .bufferOffset = (VkDeviceSize)buf_off,
        .bufferRowLength = req->bytes_per_row ? (uint32_t)((req->bytes_per_row / bpp) * bd) : 0u,
        .bufferImageHeight = (multi_depth && eff_row_bytes && req->bytes_per_image)
                                 ? (uint32_t)((req->bytes_per_image / eff_row_bytes) * bd)
                                 : 0u,
        .imageSubresource = {
            .aspectMask = req->aspect_mask ? req->aspect_mask : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = req->mip_level,
            .baseArrayLayer = req->array_slice,
            .layerCount = 1u,
        },
        .imageOffset = { req->origin_x, oy, oz },
        .imageExtent = { req->width ? req->width : 1u, h ? h : 1u, d ? d : 1u },
    };
}

gm_sdma_buf_tex_plan_t gm_sdma_blit_plan_buf_tex(const gm_sdma_blit_caps_t *caps,
                                                 const gm_sdma_buf_tex_req_t *req) {
    gm_sdma_buf_tex_plan_t plan;
    memset(&plan, 0, sizeof(plan));

    if (!req) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_INVALID_ARGS;
        plan.err_code = -EINVAL;
        return plan;
    }
    if (req->dst_read_only) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_DST_READ_ONLY;
        plan.err_code = -EACCES;
        return plan;
    }
    const uint32_t eff_bpp = gm_sdma_buf_tex_effective_bpp(req);
    if (req->buf == VK_NULL_HANDLE || req->img == VK_NULL_HANDLE ||
        req->width == 0u || req->height == 0u || req->depth == 0u || eff_bpp == 0u ||
        (req->depth > 1u && !req->is_3d)) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_INVALID_ARGS;
        plan.err_code = -EINVAL;
        return plan;
    }

    if ((int64_t)req->origin_y > (int64_t)INT32_MAX - (int64_t)req->height ||
        (int64_t)req->origin_z > (int64_t)INT32_MAX - (int64_t)req->depth) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
        plan.err_code = -ERANGE;
        return plan;
    }

    const uint32_t bd = req->block_dim ? req->block_dim : 1u;
    const uint64_t row_blocks = ((uint64_t)req->width + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    const uint64_t col_blocks = ((uint64_t)req->height + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    if (row_blocks == 0ull || col_blocks == 0ull ||
        row_blocks > UINT64_MAX / (uint64_t)eff_bpp) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
        plan.err_code = -ERANGE;
        return plan;
    }
    const uint64_t min_row_bytes = row_blocks * (uint64_t)eff_bpp;
    const uint64_t row_bytes = req->bytes_per_row ? req->bytes_per_row : min_row_bytes;
    if (req->bytes_per_row != 0ull) {
        const uint64_t row_texels = req->bytes_per_row / (uint64_t)eff_bpp;
        if ((req->bytes_per_row % (uint64_t)eff_bpp) != 0ull ||
            row_texels > (uint64_t)UINT32_MAX / (uint64_t)bd) {
            plan.route = GM_SDMA_ROUTE_REJECT;
            plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
            plan.err_code = -ERANGE;
            return plan;
        }
    }
    const uint64_t prior_rows = col_blocks - 1ull;
    if (row_bytes < min_row_bytes ||
        (prior_rows > 0ull && prior_rows > (UINT64_MAX - min_row_bytes) / row_bytes)) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
        plan.err_code = -ERANGE;
        return plan;
    }
    /* Per Metal/Vulkan specs, the last row accesses only min_row_bytes (no trailing row padding). */
    const uint64_t tight_slice_bytes = prior_rows * row_bytes + min_row_bytes;
    uint64_t slice_bytes = tight_slice_bytes;
    if (req->depth > 1u) {
        if (req->bytes_per_image > 0ull) {
            const uint64_t img_rows = req->bytes_per_image / row_bytes;
            if ((req->bytes_per_image % row_bytes) != 0ull ||
                img_rows > (uint64_t)UINT32_MAX / (uint64_t)bd) {
                plan.route = GM_SDMA_ROUTE_REJECT;
                plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
                plan.err_code = -ERANGE;
                return plan;
            }
            slice_bytes = req->bytes_per_image;
        } else {
            if (col_blocks > UINT64_MAX / row_bytes) {
                plan.route = GM_SDMA_ROUTE_REJECT;
                plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
                plan.err_code = -ERANGE;
                return plan;
            }
            slice_bytes = col_blocks * row_bytes;
        }
        if (slice_bytes < tight_slice_bytes) {
            plan.route = GM_SDMA_ROUTE_REJECT;
            plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
            plan.err_code = -ERANGE;
            return plan;
        }
    }
    uint64_t min_required_bytes = tight_slice_bytes;
    if (req->depth > 1u) {
        const uint64_t prior_slices = (uint64_t)(req->depth - 1u);
        if (prior_slices > (UINT64_MAX - tight_slice_bytes) / slice_bytes) {
            plan.route = GM_SDMA_ROUTE_REJECT;
            plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
            plan.err_code = -ERANGE;
            return plan;
        }
        min_required_bytes = prior_slices * slice_bytes + tight_slice_bytes;
    }
    if (req->buf_off > req->buf_len || min_required_bytes > req->buf_len - req->buf_off) {
        plan.route = GM_SDMA_ROUTE_REJECT;
        plan.reason = GM_SDMA_REASON_OUT_OF_BOUNDS;
        plan.err_code = -ERANGE;
        return plan;
    }

    const uint64_t total_bytes = min_required_bytes;
    const bool is_ds = gm_sdma_req_is_depth_stencil(req);

    plan.total_bytes = total_bytes;
    plan.row_stride_bytes = row_bytes;
    plan.slice_stride_bytes = slice_bytes;
    plan.rows_per_chunk = req->height;
    plan.segment_count = 1ull;
    /* VUID-vkCmdCopy{BufferToImage,ImageToBuffer}-bufferOffset-07978: depth/stencil copies require
     * a 4-byte aligned total Vulkan bufferOffset regardless of host-only or inline routing. */
    plan.needs_ds_align_staging = is_ds && ((req->buf_off & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull);

    if (req->host_only) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_HOST_ONLY;
        plan.needs_timeline_handoff = false;
        return plan;
    }
    /* Iron rule: DCC-compressed and depth/stencil surfaces NEVER route through SDMA/CP DMA copy;
     * fail closed back to the inline Vulkan/DB copy path on the main CB. */
    if (is_ds || req->sample_count > 1u) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_UNSUPPORTED_IMG;
        plan.needs_timeline_handoff = false;
        return plan;
    }
    if ((req->buf_off & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
        (row_bytes & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
        (req->depth > 1u && (slice_bytes & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull)) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_UNALIGNED;
        return plan;
    }

    const bool async_enabled = caps && !caps->disabled_by_env &&
        (((caps->sdma_ring_flags & GARNET_SDMA_RING_F_KERNEL_ASYNC) != 0u) ||
         caps->has_vk_transfer_queue);
    if (!async_enabled) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_NO_ASYNC_ENGINE;
        return plan;
    }

    const uint64_t min_bytes = (caps && caps->async_min_bytes > 0ull)
        ? caps->async_min_bytes
        : GM_SDMA_BLIT_ASYNC_MIN_BYTES;
    if (total_bytes < min_bytes) {
        plan.route = GM_SDMA_ROUTE_INLINE_FALLBACK;
        plan.reason = GM_SDMA_REASON_BELOW_THRESHOLD;
        return plan;
    }

    const uint64_t chunk_bytes = gm_sdma_effective_chunk_bytes(caps);
    plan.route = GM_SDMA_ROUTE_ASYNC_SDMA;
    plan.reason = GM_SDMA_REASON_OK;
    plan.needs_timeline_handoff = true;
    if (req->depth > 1u) {
        /* 3D textures segment cleanly along whole depth slices. */
        plan.rows_per_chunk = req->height;
        plan.segment_count = (uint64_t)req->depth;
    } else {
        uint64_t blk_rows = chunk_bytes / row_bytes;
        if (blk_rows == 0ull) blk_rows = 1ull;
        uint64_t px_rows = blk_rows * (uint64_t)bd;
        if (px_rows > (uint64_t)req->height) px_rows = (uint64_t)req->height;
        plan.rows_per_chunk = (uint32_t)px_rows;
        plan.segment_count = ((uint64_t)req->height + px_rows - 1ull) / px_rows;
    }
    return plan;
}

static void gm_sdma_emit_vk_buf_tex(gm_vk_device_t *vkd,
                                    VkCommandBuffer cmd,
                                    const gm_sdma_buf_tex_req_t *req,
                                    uint32_t count,
                                    const VkBufferImageCopy *regions) {
    if (!vkd || count == 0u || !regions) return;
    if (req->dir == GM_SDMA_DIR_BUF_TO_TEX) {
        if (vkd->vk.cmd_copy_buffer_to_image) {
            vkd->vk.cmd_copy_buffer_to_image(cmd, req->buf, req->img, req->img_layout, count, regions);
        }
    } else {
        if (vkd->vk.cmd_copy_image_to_buffer) {
            vkd->vk.cmd_copy_image_to_buffer(cmd, req->img, req->img_layout, req->buf, count, regions);
        }
    }
}

bool gm_sdma_blit_record_buf_tex(gm_vk_device_t *vkd,
                                 gm_cb_state_t *cb,
                                 VkCommandBuffer cmd,
                                 const gm_sdma_blit_caps_t *caps,
                                 const gm_sdma_buf_tex_req_t *req,
                                 gm_sdma_async_buf_tex_fn async_fn,
                                 void *async_ctx,
                                 gm_sdma_blit_stats_t *stats_out,
                                 gm_sdma_buf_tex_plan_t *plan_out) {
    gm_sdma_buf_tex_plan_t plan = gm_sdma_blit_plan_buf_tex(caps, req);
    if (plan_out) *plan_out = plan;

    if (!vkd || !cb || cb->status == GM_CB_STATUS_ERROR || cmd == VK_NULL_HANDLE) {
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }
    if (plan.route == GM_SDMA_ROUTE_REJECT) {
        if (plan.err_code == -EACCES || plan.err_code == -ERANGE) {
            gm_cb_fail(cb, plan.err_code);
        }
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }

    if (plan.route == GM_SDMA_ROUTE_INLINE_FALLBACK) {
        if (plan.needs_ds_align_staging) {
            if (!vkd->vk.cmd_copy_buffer || !vkd->vk.cmd_pipeline_barrier ||
                (req->dir == GM_SDMA_DIR_BUF_TO_TEX && !vkd->vk.cmd_copy_buffer_to_image) ||
                (req->dir == GM_SDMA_DIR_TEX_TO_BUF && !vkd->vk.cmd_copy_image_to_buffer)) {
                gm_cb_fail(cb, -EINVAL);
                if (stats_out) stats_out->rejected_copies++;
                return false;
            }
            gm_sdma_scratch_slice_t sc;
            memset(&sc, 0, sizeof(sc));
            if (!req->scratch_alloc ||
                !req->scratch_alloc(req->scratch_ctx, plan.total_bytes, &sc) ||
                sc.buf == VK_NULL_HANDLE ||
                (sc.offset & (GM_SDMA_BLIT_ALIGN_BYTES - 1ull)) != 0ull ||
                sc.size < plan.total_bytes) {
                gm_cb_fail(cb, -ENOMEM);
                if (stats_out) stats_out->rejected_copies++;
                return false;
            }
            VkBufferImageCopy bic;
            gm_sdma_fill_buf_img_region(req, sc.offset, req->origin_y, req->origin_z,
                                        req->height, req->depth, &bic);
            VkMemoryBarrier mb = {
                .sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            };
            if (req->dir == GM_SDMA_DIR_BUF_TO_TEX) {
                VkBufferCopy bc = {
                    .srcOffset = req->buf_off,
                    .dstOffset = sc.offset,
                    .size      = plan.total_bytes,
                };
                vkd->vk.cmd_copy_buffer(cmd, req->buf, sc.buf, 1u, &bc);
                vkd->vk.cmd_pipeline_barrier(cmd,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             0u, 1u, &mb, 0u, NULL, 0u, NULL);
                vkd->vk.cmd_copy_buffer_to_image(cmd, sc.buf, req->img, req->img_layout, 1u, &bic);
            } else {
                vkd->vk.cmd_copy_image_to_buffer(cmd, req->img, req->img_layout, sc.buf, 1u, &bic);
                vkd->vk.cmd_pipeline_barrier(cmd,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             0u, 1u, &mb, 0u, NULL, 0u, NULL);
                const uint32_t eff_bpp = gm_sdma_buf_tex_effective_bpp(req);
                const uint32_t bd = req->block_dim ? req->block_dim : 1u;
                const uint64_t row_blocks = ((uint64_t)req->width + (uint64_t)(bd - 1u)) / (uint64_t)bd;
                const uint64_t col_blocks = ((uint64_t)req->height + (uint64_t)(bd - 1u)) / (uint64_t)bd;
                const uint64_t min_row_bytes = row_blocks * (uint64_t)eff_bpp;
                const uint64_t tight_slice_bytes = (col_blocks - 1ull) * plan.row_stride_bytes + min_row_bytes;
                if (plan.row_stride_bytes == min_row_bytes &&
                    (req->depth <= 1u || plan.slice_stride_bytes == tight_slice_bytes)) {
                    VkBufferCopy bc = {
                        .srcOffset = sc.offset,
                        .dstOffset = req->buf_off,
                        .size      = plan.total_bytes,
                    };
                    vkd->vk.cmd_copy_buffer(cmd, sc.buf, req->buf, 1u, &bc);
                } else {
                    /* Preserve caller's inter-row/inter-slice padding bytes instead of
                     * copying uninitialized scratch padding into the destination buffer. */
                    VkBufferCopy batch[GM_SDMA_BLIT_REGION_BATCH];
                    uint32_t bn = 0u;
                    for (uint32_t z = 0u; z < req->depth; ++z) {
                        const uint64_t z_off = (uint64_t)z * plan.slice_stride_bytes;
                        if (plan.row_stride_bytes == min_row_bytes) {
                            batch[bn++] = (VkBufferCopy){
                                .srcOffset = sc.offset + z_off,
                                .dstOffset = req->buf_off + z_off,
                                .size      = tight_slice_bytes,
                            };
                            if (bn == GM_SDMA_BLIT_REGION_BATCH) {
                                vkd->vk.cmd_copy_buffer(cmd, sc.buf, req->buf, bn, batch);
                                bn = 0u;
                            }
                        } else {
                            for (uint64_t y = 0u; y < col_blocks; ++y) {
                                const uint64_t off = z_off + y * plan.row_stride_bytes;
                                batch[bn++] = (VkBufferCopy){
                                    .srcOffset = sc.offset + off,
                                    .dstOffset = req->buf_off + off,
                                    .size      = min_row_bytes,
                                };
                                if (bn == GM_SDMA_BLIT_REGION_BATCH) {
                                    vkd->vk.cmd_copy_buffer(cmd, sc.buf, req->buf, bn, batch);
                                    bn = 0u;
                                }
                            }
                        }
                    }
                    if (bn > 0u) {
                        vkd->vk.cmd_copy_buffer(cmd, sc.buf, req->buf, bn, batch);
                    }
                }
            }
            cb->segment_work_mask |= GM_SEG_WORK_BLIT;
            if (stats_out) {
                stats_out->fallback_copies++;
                stats_out->fallback_bytes += plan.total_bytes;
            }
            return true;
        }
        VkBufferImageCopy bic;
        gm_sdma_fill_buf_img_region(req, req->buf_off, req->origin_y, req->origin_z,
                                    req->height, req->depth, &bic);
        gm_sdma_emit_vk_buf_tex(vkd, cmd, req, 1u, &bic);
        cb->segment_work_mask |= GM_SEG_WORK_BLIT;
        if (stats_out) {
            stats_out->fallback_copies++;
            stats_out->fallback_bytes += plan.total_bytes;
        }
        return true;
    }

    /* GM_SDMA_ROUTE_ASYNC_SDMA: defense-in-depth iron-rule guard against DCC depth/stencil DMA. */
    if (gm_sdma_req_is_depth_stencil(req)) {
        if (stats_out) stats_out->rejected_copies++;
        return false;
    }
    /* Emit segmented 2D row-bands or 3D slices. */
    const uint32_t bd = req->block_dim ? req->block_dim : 1u;
    VkBufferImageCopy batch[GM_SDMA_BLIT_REGION_BATCH];
    uint32_t batch_n = 0u;
    uint64_t seg_idx = 0u;

    if (req->depth > 1u) {
        for (uint32_t z = 0u; z < req->depth; ++z) {
            VkBufferImageCopy bic;
            const uint64_t off = req->buf_off + (uint64_t)z * plan.slice_stride_bytes;
            gm_sdma_fill_buf_img_region(req, off, req->origin_y, req->origin_z + (int32_t)z,
                                        req->height, 1u, &bic);
            if (async_fn) {
                if (async_fn(async_ctx, req, &bic, seg_idx, plan.segment_count) != 0) {
                    /* Safe inline fallback for remaining slices. */
                    VkBufferImageCopy rem;
                    gm_sdma_fill_buf_img_region(req, off, req->origin_y, req->origin_z + (int32_t)z,
                                                req->height, req->depth - z, &rem);
                    gm_sdma_emit_vk_buf_tex(vkd, cmd, req, 1u, &rem);
                    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
                    if (stats_out) {
                        const uint64_t done_bytes = (uint64_t)z * plan.slice_stride_bytes;
                        stats_out->async_bytes += done_bytes;
                        stats_out->async_segments += seg_idx;
                        stats_out->fallback_copies++;
                        stats_out->fallback_bytes += (plan.total_bytes - done_bytes);
                    }
                    return true;
                }
            } else {
                batch[batch_n++] = bic;
                if (batch_n == GM_SDMA_BLIT_REGION_BATCH) {
                    gm_sdma_emit_vk_buf_tex(vkd, cmd, req, batch_n, batch);
                    batch_n = 0u;
                }
            }
            seg_idx++;
        }
    } else {
        uint32_t y = 0u;
        while (y < req->height) {
            const uint32_t rem_h = req->height - y;
            const uint32_t chunk_h = (rem_h > plan.rows_per_chunk) ? plan.rows_per_chunk : rem_h;
            const uint64_t off = req->buf_off + ((uint64_t)y / (uint64_t)bd) * plan.row_stride_bytes;
            VkBufferImageCopy bic;
            gm_sdma_fill_buf_img_region(req, off, req->origin_y + (int32_t)y, req->origin_z,
                                        chunk_h, 1u, &bic);
            if (async_fn) {
                if (async_fn(async_ctx, req, &bic, seg_idx, plan.segment_count) != 0) {
                    VkBufferImageCopy rem;
                    gm_sdma_fill_buf_img_region(req, off, req->origin_y + (int32_t)y, req->origin_z,
                                                rem_h, 1u, &rem);
                    gm_sdma_emit_vk_buf_tex(vkd, cmd, req, 1u, &rem);
                    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
                    if (stats_out) {
                        const uint64_t done_bytes = ((uint64_t)y / (uint64_t)bd) * plan.row_stride_bytes;
                        stats_out->async_bytes += done_bytes;
                        stats_out->async_segments += seg_idx;
                        stats_out->fallback_copies++;
                        stats_out->fallback_bytes += (plan.total_bytes - done_bytes);
                    }
                    return true;
                }
            } else {
                batch[batch_n++] = bic;
                if (batch_n == GM_SDMA_BLIT_REGION_BATCH) {
                    gm_sdma_emit_vk_buf_tex(vkd, cmd, req, batch_n, batch);
                    batch_n = 0u;
                }
            }
            y += chunk_h;
            seg_idx++;
        }
    }
    if (batch_n > 0u) {
        gm_sdma_emit_vk_buf_tex(vkd, cmd, req, batch_n, batch);
    }

    cb->segment_work_mask |= GM_SEG_WORK_BLIT;
    if (stats_out) {
        stats_out->async_copies++;
        stats_out->async_bytes += plan.total_bytes;
        stats_out->async_segments += seg_idx;
    }
    return true;
}

VkResult gm_sdma_blit_submit_buf_tex_handoff(gm_vk_device_t *vkd,
                                             VkCommandBuffer transfer_cmd,
                                             VkSemaphore timeline_sem,
                                             uint64_t wait_val,
                                             uint64_t signal_val,
                                             VkFence fence) {
    if (!vkd || !vkd->ok || transfer_cmd == VK_NULL_HANDLE)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (timeline_sem == VK_NULL_HANDLE || signal_val == 0ull || signal_val <= wait_val)
        return VK_ERROR_INITIALIZATION_FAILED;
    return gm_sdma_blit_submit_transfer(vkd, transfer_cmd,
                                        wait_val > 0ull ? timeline_sem : VK_NULL_HANDLE,
                                        wait_val,
                                        timeline_sem, signal_val,
                                        fence);
}
