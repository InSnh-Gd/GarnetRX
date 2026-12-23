/*
 * gm_command_sched.h - command buffer scheduler: bounded multi-CB
 * pipelining (16-deep compute/app, 4-deep WindowServer, 1-deep serial kill-switch),
 * superseded dispCopyVk elision, strict FIFO completion, timeline semaphores,
 * CB-scoped Managed dirty upload filtering (+ fail-closed indirect fallback), narrowed
 * GFX12 barrier dstStage, NoCopy read-only writeback refusal, deferred IOSurface
 * publication, and per-CB telemetry ring.
 */
#ifndef GARNET_METAL_CORE_GM_COMMAND_SCHED_H
#define GARNET_METAL_CORE_GM_COMMAND_SCHED_H

#include "gm_managed_lifecycle.h"
#include "gm_binding_encode.h"
#include "../garnet_queue_pipe.h"
#include "../garnet_fencewait.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_CB_MAX_TOUCHED_INLINE 32u
#define GM_CB_MAX_EXT_WAITS      5u /* 3 internal (gfx+compute+managed) + 5 external = 8 == RDNA4N_TIMELINE_MAX_DEPS */
#define GM_CBLOG_RING_CAP        64u
#define GM_QPIPE_MAX_DEPTH       16u
#define GM_SERIAL_QUEUE_KILL     "/private/tmp/garnet-serial-queue"

/* Segment workload flags used to narrow GFX12 barrier dstStageMask. */
enum {
    GM_SEG_WORK_COMPUTE         = (1u << 0),
    GM_SEG_WORK_BLIT            = (1u << 1),
    GM_SEG_WORK_RENDER_DRAW     = (1u << 2),
    GM_SEG_WORK_RENDER_INDIRECT = (1u << 3),
    GM_SEG_WORK_RENDER_INDEX    = (1u << 4),
    GM_SEG_WORK_RT              = (1u << 5),
};

/* Pending inter-encoder hazard dirty bits (matching GARNET_SEG_DIRTY_*). */
enum {
    GM_SEG_DIRTY_COMPUTE  = (1u << 0),
    GM_SEG_DIRTY_GRAPHICS = (1u << 1),
    GM_SEG_DIRTY_TRANSFER = (1u << 2),
    GM_SEG_DIRTY_RT       = (1u << 3),
    GM_SEG_DIRTY_FULL     = (1u << 4),
};

/* Command buffer execution status (matching MTLCommandBufferStatus). */
typedef enum {
    GM_CB_STATUS_NOT_ENQUEUED = 0,
    GM_CB_STATUS_ENQUEUED     = 1,
    GM_CB_STATUS_COMMITTED    = 2,
    GM_CB_STATUS_SCHEDULED    = 3,
    GM_CB_STATUS_COMPLETED    = 4,
    GM_CB_STATUS_ERROR        = 5,
} gm_cb_status_t;

/* Per-interval CB telemetry ring entry (replaces legacy garnet_cblog.h). */
typedef struct {
    uint64_t interval_ns;
    uint32_t submitted;
    uint32_t completed;
    uint32_t writebacks;
    uint32_t presents;
    uint32_t skipped_copies;
} gm_cblog_sample_t;

typedef struct {
    gm_cblog_sample_t ring[GM_CBLOG_RING_CAP];
    uint32_t          head;
    uint32_t          count;
    gm_cblog_sample_t cur;
} gm_cblog_t;

/* Per-CB C11 state. */
typedef struct gm_cb_state {
    uint64_t           cb_id;
    uint64_t           submit_serial;
    _Atomic gm_cb_status_t status;
    int                error_code;
    bool               uses_compute_queue;
    bool               retired;
    bool               needs_global_managed_drain; /* Managed overflow / residency / heap / BDA -> global drain, PM4-eligible */
    bool               uses_indirect_argbuf_or_rt; /* ICB / argbuf / RT VFT / IFT -> global drain AND PM4-ineligible */
    VkPipelineStageFlags managed_dst_stages;       /* Active GFX consumer stages for barrier narrowing */
    bool               schedule_after_publish;     /* True for BOTH linear & copy-back IOSurface writes */
    bool               has_disp_copy;
    bool               disp_copy_superseded;
    uint32_t           disp_sid;
    uint64_t           disp_commit_order;
    uint32_t           segment_work_mask;

    VkCommandBuffer    vk_cmd;
    VkCommandBuffer    managed_init_cmd;
    VkCommandBuffer    disp_copy_cmd;

    /* Per-CB touched dual-copy Managed buffers (inline array + heap overflow). */
    gm_managed_buf_t  *touched_inline[GM_CB_MAX_TOUCHED_INLINE];
    gm_managed_buf_t **touched_heap;
    uint32_t           touched_count;
    uint32_t           touched_heap_cap;
    bool               touched_encode_held;

    /* Timeline semaphore wait/signal values. */
    uint64_t           wait_gfx_val;
    uint64_t           wait_compute_val;
    uint64_t           wait_managed_val;
    uint64_t           signal_val;
    /* vkQueueSubmit failed without guaranteeing that nothing reached the queue. */
    bool               submit_indeterminate;

    /* External GPU timeline waits (e.g., cross-session shadow fences, async-zero timeline). */
    VkSemaphore          ext_wait_sems[GM_CB_MAX_EXT_WAITS];
    uint64_t             ext_wait_vals[GM_CB_MAX_EXT_WAITS];
    VkPipelineStageFlags ext_wait_stages[GM_CB_MAX_EXT_WAITS];
    uint32_t             ext_wait_count;

    /* Optional linear-image PREINITIALIZED -> GENERAL preamble submitted with managed_init_cmd + vk_cmd. */
    VkCommandBuffer    linear_init_cmd;
} gm_cb_state_t;

/* Queue scheduler state (bounded pipelining + timeline semaphores). */
typedef struct {
    gm_vk_device_t    *vkd;
    gm_managed_mgr_t  *managed_mgr;
    gm_memory_pool_t  *pool;
    gm_mutex_t         sched_mu;           /* Rank 4: guards fifo/fifo_head/fifo_count/reserved/cblog */

    uint32_t           max_inflight;       /* 16 compute/app, 4 WindowServer, 1 when serial kill-switch active */
    uint32_t           cur_inflight;
    uint32_t           reserved_inflight;
    uint64_t           next_cb_id;

    VkSemaphore        gfx_timeline;
    VkSemaphore        compute_timeline;
    VkSemaphore        managed_timeline;
    uint32_t           gfx_tl_khandle;     /* Kernel timeline syncobj handle (0 if unavailable) */
    uint32_t           compute_tl_khandle; /* Kernel timeline syncobj handle (0 if unavailable) */
    _Atomic uint64_t   gfx_signal_seq;
    _Atomic uint64_t   compute_signal_seq;
    _Atomic uint64_t   managed_upload;
    _Atomic uint32_t   event_segments_in_flight;

    /* Strict FIFO completion queue. */
    gm_cb_state_t     *fifo[GM_QPIPE_MAX_DEPTH];
    bool               fifo_retired[GM_QPIPE_MAX_DEPTH];
    uint32_t           fifo_head;
    uint32_t           fifo_count;

    /* Counters for verification & telemetry. */
    uint64_t           disp_copies_elided;
    uint64_t           managed_cb_scoped_flushes;
    uint64_t           managed_global_flushes;
    uint64_t           managed_ranges_uploaded;
    VkPipelineStageFlags last_barrier_dst_stage;

    gm_cblog_t         cblog;
} gm_cmd_sched_t;

/* Per-CB lifecycle. */
void gm_cb_state_init(gm_cb_state_t *cb, uint64_t cb_id, VkCommandBuffer vk_cmd);
void gm_cb_state_destroy(gm_cb_state_t *cb);
void gm_cb_fail(gm_cb_state_t *cb, int err_code);
bool gm_cb_touch_managed(gm_cb_state_t *cb, gm_managed_buf_t *buf);
void gm_cb_mark_global_managed_drain(gm_cb_state_t *cb);
void gm_cb_mark_indirect_argbuf_or_rt(gm_cb_state_t *cb);
void gm_cb_note_managed_consumer_stages(gm_cb_state_t *cb, VkPipelineStageFlags stages);
VkPipelineStageFlags gm_managed_upload_dst_stage(bool uses_compute_queue,
                                                 VkPipelineStageFlags recorded_stages,
                                                 bool fail_closed_global);
bool gm_cb_add_ext_timeline_wait(gm_cb_state_t *cb, VkSemaphore sem, uint64_t val,
                                 VkPipelineStageFlags stage);
bool gm_cmd_sched_has_gpu_timeline_bridge(const gm_cmd_sched_t *s);

static inline void gm_cmd_sched_event_segments_begin(gm_cmd_sched_t *s) {
    if (s) atomic_fetch_add_explicit(&s->event_segments_in_flight, 1u, memory_order_acq_rel);
}
static inline void gm_cmd_sched_event_segments_end(gm_cmd_sched_t *s) {
    if (s) atomic_fetch_sub_explicit(&s->event_segments_in_flight, 1u, memory_order_acq_rel);
}

typedef enum {
    GM_EVSEG_SUBMIT_SYNC_WAIT  = 0, /* Submit + vkWaitForFences (host listener/action follows) */
    GM_EVSEG_SUBMIT_GPU_CHAIN  = 1, /* Submit via timeline semaphore; more GPU segments follow */
    GM_EVSEG_SUBMIT_ASYNC_TAIL = 2, /* Final GPU segment: timeline submit, release order, async retire */
} gm_event_seg_submit_mode_t;

/* Chooses how an event-segmented CB submits a GPU segment so plain GPU-only MTLEvent
 * chains and terminal segments never stall CPU threads on per-segment vkWaitForFences
 * or block subsequent waitUntilScheduled callers behind GPU execution. */
static inline gm_event_seg_submit_mode_t gm_event_seg_plan_submit(
    bool timeline_capable,
    bool has_queue_timeline,
    bool has_vk_cmd,
    bool is_host_only,
    bool has_later_active_work,
    bool has_shared_signal,
    bool has_mid_ios_writeback,
    bool has_mid_ios_publish,
    bool can_gpu_chain_plain_signals) {
    if (is_host_only || !has_vk_cmd) return GM_EVSEG_SUBMIT_SYNC_WAIT;
    if (!timeline_capable || !has_queue_timeline) return GM_EVSEG_SUBMIT_SYNC_WAIT;
    if (!has_later_active_work) return GM_EVSEG_SUBMIT_ASYNC_TAIL;
    if (!has_shared_signal && !has_mid_ios_writeback && !has_mid_ios_publish &&
        can_gpu_chain_plain_signals) {
        return GM_EVSEG_SUBMIT_GPU_CHAIN;
    }
    return GM_EVSEG_SUBMIT_SYNC_WAIT;
}

/* Shared events must NOT be GPU-signaled when the CB/segment still requires a
 * post-EOP CPU IOSurface writeback publish (standin host_import or non-ioaccel_vram
 * surface), otherwise consumers wake and read stale IOSurface pixels/seeds before
 * rdna4RetireCompleted completes gm_cb_publish_iosurface_staging. */
static inline bool gm_event_seg_can_gpu_signal_shared(
    gm_event_seg_submit_mode_t mode,
    bool has_ios_writeback,
    bool has_non_ioaccel_ios_publish) {
    if (mode != GM_EVSEG_SUBMIT_ASYNC_TAIL && mode != GM_EVSEG_SUBMIT_GPU_CHAIN) {
        return false;
    }
    return !has_ios_writeback && !has_non_ioaccel_ios_publish;
}

/* Select ONLY the cross-ring queue timeline wait for an event-segment or single-CB
 * submit. Same-ring KCQ submits are already FIFO-ordered by the hardware ring;
 * adding a redundant same-ring self-wait inflates kernel timeline dag_depth >= 8
 * and forces synchronous deferral under queue locks. */
static inline bool gm_cmd_sched_select_cross_ring_wait(
    bool use_compute,
    uint64_t gfx_seq,
    VkSemaphore gfx_sem,
    uint64_t comp_seq,
    VkSemaphore comp_sem,
    VkSemaphore *out_sem,
    uint64_t *out_val) {
    if (out_sem) *out_sem = VK_NULL_HANDLE;
    if (out_val) *out_val = 0ull;
    if (use_compute) {
        if (gfx_seq > 0ull && gfx_sem != VK_NULL_HANDLE) {
            if (out_sem) *out_sem = gfx_sem;
            if (out_val) *out_val = gfx_seq;
            return true;
        }
        return false;
    }
    if (comp_seq > 0ull && comp_sem != VK_NULL_HANDLE) {
        if (out_sem) *out_sem = comp_sem;
        if (out_val) *out_val = comp_seq;
        return true;
    }
    return false;
}

/* Event CBs writing ioaccel_vram textures defer SCHEDULED + scheduledHandlers until
 * the async event executor actually submits and calls PUBLISH_WRITE so CALayer
 * commits cannot race WindowServer SYNC_SEED ahead of publish. */
static inline bool gm_cb_event_defer_scheduled_for_ioaccel(
    bool schedule_after_publish,
    bool has_ioaccel_writes) {
    return !schedule_after_publish && has_ioaccel_writes;
}

/* Only attach a GPU timeline signal when target is strictly above every already
 * observed CPU, kernel-timeline, and submitted in-flight GPU value. Prevents
 * kernel submitTimeline kIOReturnBadArgument (-22 / -EINVAL) on regressive
 * signals and prevents out-of-order RELEASE_MEM64 from moving WB slots backward. */
static inline bool gm_timeline_signal_is_fresh(
    uint64_t target_val,
    uint64_t cpu_val,
    uint64_t kernel_tl_val,
    uint64_t submitted_gpu_val) {
    if (target_val == 0ull) return false;
    if (target_val <= cpu_val) return false;
    if (target_val <= kernel_tl_val) return false;
    if (target_val <= submitted_gpu_val) return false;
    return true;
}

/* IOSurface plane alias key: ((uint64_t)ios_id << 32) | plane, or 0 when ios_id == 0. */
static inline uint64_t gm_ios_plane_alias_key(uint32_t ios_id, uint32_t plane) {
    if (ios_id == 0u) return 0ull;
    return ((uint64_t)ios_id << 32) | (uint64_t)plane;
}

/* Pure alias-compatibility check for two standin texture wrappers over the same
 * (ios_id, plane): distinct instances, matching geometry/format, both valid VkImages,
 * and neither on ioaccel_vram, Class 2 _vsOwned, or linear host_import. */
static inline bool gm_ios_standin_alias_copy_compatible(
    bool a_has_ios, uint32_t a_ios_id, uint32_t a_plane,
    const void *a_tex, bool a_has_img, bool a_ioaccel_vram, bool a_vs_owned, bool a_ios_linear,
    uint64_t a_w, uint64_t a_h, uint32_t a_mtl_fmt,
    bool b_has_ios, uint32_t b_ios_id, uint32_t b_plane,
    const void *b_tex, bool b_has_img, bool b_ioaccel_vram, bool b_vs_owned, bool b_ios_linear,
    uint64_t b_w, uint64_t b_h, uint32_t b_mtl_fmt) {
    if (!a_tex || !b_tex || a_tex == b_tex) return false;
    if (a_ioaccel_vram || b_ioaccel_vram) return false;
    if (a_vs_owned || b_vs_owned) return false;
    if (a_ios_linear || b_ios_linear) return false;
    if (!a_has_ios || !b_has_ios) return false;
    if (a_ios_id == 0u || b_ios_id == 0u) return false;
    if (gm_ios_plane_alias_key(a_ios_id, a_plane) != gm_ios_plane_alias_key(b_ios_id, b_plane)) return false;
    if (!a_has_img || !b_has_img) return false;
    if (a_w != b_w || a_h != b_h) return false;
    if (a_mtl_fmt != b_mtl_fmt) return false;
    return true;
}

/* Returns true when idx is the last occurrence of a non-zero (ios_id, plane) key so
 * earlier redundant writebacks for that plane in the same command buffer are skipped. */
static inline bool gm_ios_writeback_dedupe_last_wins(const uint64_t *keys, size_t count, size_t idx) {
    if (!keys || idx >= count) return false;
    const uint64_t k = keys[idx];
    if (k == 0ull) return false;
    for (size_t j = idx + 1u; j < count; ++j) {
        if (keys[j] == k) return false;
    }
    return true;
}

/* IOSurface write registration: sets schedule_after_publish = true for BOTH linear & copy-back. */
void gm_cb_note_iosurface_write(gm_cb_state_t *cb, bool is_linear);

/* IOSurface writeback refusal check for read-only NoCopy buffers/textures. */
bool gm_cb_check_writeback_writable(gm_cb_state_t *cb, bool is_host_readonly);

/* GFX12 barrier dstStageMask narrowing (never ALL_COMMANDS_BIT for compute/blit or non-indirect render). */
VkPipelineStageFlags gm_sched_narrow_dst_stage(uint32_t segment_work_mask);

/* Targeted compute barrier emitter: keeps global VkMemoryBarrier2 strictly
 * COMPUTE_SHADER -> COMPUTE_SHADER when indirect buffer is known, and isolates
 * SHADER_WRITE -> INDIRECT_COMMAND_READ to VkBufferMemoryBarrier2 on (ind_buf, ind_offset, ind_size). */
void gm_cb_emit_compute_barrier(const gm_vk_device_t *vkd,
                                VkCommandBuffer cmd,
                                uint32_t dirty,
                                bool is_compute_queue,
                                bool indirect,
                                VkBuffer ind_buf,
                                uint64_t ind_offset,
                                uint64_t ind_size);

/* Queue scheduler lifecycle & submission. */
VkResult gm_cmd_sched_init(gm_cmd_sched_t *s, gm_vk_device_t *vkd,
                           gm_managed_mgr_t *mmgr, gm_memory_pool_t *pool,
                           bool force_serial_queue);
void     gm_cmd_sched_destroy(gm_cmd_sched_t *s);

/* Bounded rollback log for drained Managed dirty ranges when an auxiliary upload
 * command buffer fails vkEndCommandBuffer or pre-submit validation. Uses buffer IDs
 * rather than raw pointers so buffers destroyed concurrently are skipped safely. */
#define GM_MANAGED_RB_INLINE_CAP 32u

typedef struct {
    uint64_t               buf_id;
    garnet_managed_range_t range;
} gm_managed_rollback_entry_t;

typedef struct {
    gm_managed_rollback_entry_t  inline_entries[GM_MANAGED_RB_INLINE_CAP];
    gm_managed_rollback_entry_t *heap_entries;
    uint32_t                     count;
    uint32_t                     cap;
    bool                         oom;
} gm_managed_upload_rollback_t;

static inline void gm_managed_upload_rollback_init(gm_managed_upload_rollback_t *rb) {
    if (!rb) return;
    rb->heap_entries = NULL;
    rb->count = 0u;
    rb->cap = GM_MANAGED_RB_INLINE_CAP;
    rb->oom = false;
}

static inline void gm_managed_upload_rollback_destroy(gm_managed_upload_rollback_t *rb) {
    if (!rb) return;
    free(rb->heap_entries);
    rb->heap_entries = NULL;
    rb->count = 0u;
    rb->cap = 0u;
    rb->oom = false;
}

/* Prepare Managed dirty uploads and make them visible to later work on the same queue. */
uint32_t gm_cmd_sched_prepare_managed_uploads(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                              VkCommandBuffer upload_cmd);

/* Prepare Managed dirty uploads while recording a rollback log (optional rb). */
uint32_t gm_cmd_sched_prepare_managed_uploads_rb(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                                 VkCommandBuffer upload_cmd,
                                                 gm_managed_upload_rollback_t *rb);

/* Restore previously drained dirty ranges if upload_cmd will not be submitted.
 * Destroys rb after restoration and clears cb->managed_init_cmd when cb != NULL. */
uint32_t gm_cmd_sched_rollback_managed_uploads(gm_cmd_sched_t *s, gm_cb_state_t *cb,
                                               gm_managed_upload_rollback_t *rb);

/* Managed uploads for a queue that builds its own VkSubmitInfo and cannot tell which buffers its
 * work reads (the Metal 4 queue takes addresses from argument tables): every dirty buffer is
 * uploaded. */
typedef struct {
    gm_managed_mgr_t             *mgr;
    gm_memory_pool_t             *pool;
    gm_managed_upload_rollback_t  rb;
    /* Holds demotion off the uploaded buffers: complete it once the GPU has finished. */
    uint64_t                      serial;
    VkSemaphore                   signal_sem;  /* The submission must signal this when set. */
    uint64_t                      signal_val;
    bool                          compute_queue;
} gm_managed_external_upload_t;

/* Records into upload_cmd and returns the range count. Holds mgr->submit_mu until _end, so no
 * other submitter can see the buffers as clean before the upload is on a queue. */
uint32_t gm_managed_external_upload_begin(gm_managed_external_upload_t *u, gm_vk_device_t *vkd,
                                          gm_managed_mgr_t *mgr, gm_memory_pool_t *pool,
                                          VkCommandBuffer upload_cmd, bool compute_queue);
/* submit_result is that of the submission carrying upload_cmd, or the error that prevented it:
 * success publishes the upload timeline, anything else marks the ranges dirty again. */
void gm_managed_external_upload_end(gm_managed_external_upload_t *u, VkResult submit_result);
/* The pending upload on the other queue that work on this queue has to wait for, if any. */
bool gm_managed_prior_upload_wait(gm_vk_device_t *vkd, gm_managed_mgr_t *mgr, bool compute_queue,
                                  VkSemaphore *sem, uint64_t *value);

/* Submit CB into 4-deep bounded FIFO pipeline; fails closed if device quarantined or CB failed. */
VkResult gm_cmd_sched_submit(gm_cmd_sched_t *s, gm_cb_state_t *cb);

/* Complete oldest CB in strict FIFO order. */
gm_cb_state_t *gm_cmd_sched_complete_next_fifo(gm_cmd_sched_t *s);

/* Thread-safe FIFO inspection & targeted completion (under sched_mu). */
bool gm_cmd_sched_peek_oldest(gm_cmd_sched_t *s, uint64_t *out_signal_val,
                              bool *out_uses_compute_queue);
gm_cb_state_t *gm_cmd_sched_complete_if_head(gm_cmd_sched_t *s, uint64_t signal_val,
                                             bool uses_compute_queue);
uint32_t gm_cmd_sched_complete_up_to(gm_cmd_sched_t *s, const gm_cb_state_t *target);

#define GM_HELD_CB_FLUSH_NS UINT64_C(1000000) /* 1 ms bounded commitAndHold flush timer */

/* Pure policy deciding whether -[RDNA4CommandBuffer commitAndHold] may hold/batch
 * submission until a subsequent non-held commit, wait, present, queue sync, status
 * query, or bounded 1 ms timer. Fails closed to immediate commit whenever handlers,
 * events, drawables, IOSurface writes, Metal 4, encoding errors, or
 * GARNET_NO_COMMIT_AND_HOLD=1 are present. */
static inline bool gm_cb_commit_and_hold_can_defer(bool env_hold_allowed,
                                                   bool has_queue,
                                                   bool is_metal4,
                                                   bool has_error,
                                                   bool already_committed,
                                                   bool already_held,
                                                   bool has_present_drawables,
                                                   bool has_event_segments,
                                                   bool has_pending_signals,
                                                   bool has_pending_waits,
                                                   bool has_scheduled_handlers,
                                                   bool has_completed_handlers,
                                                   bool has_ios_writes) {
    if (!env_hold_allowed || !has_queue || is_metal4 || has_error) return false;
    if (already_committed || already_held) return false;
    if (has_present_drawables || has_event_segments ||
        has_pending_signals || has_pending_waits) {
        return false;
    }
    if (has_scheduled_handlers || has_completed_handlers || has_ios_writes) return false;
    return true;
}

/* Returns true when querying status/timestamps/error on a commitAndHold CB must
 * flush the queue's held batch so polling callers always observe forward progress. */
static inline bool gm_cb_commit_and_hold_should_flush_on_query(bool held_on_queue) {
    return held_on_queue;
}

typedef struct {
    bool wait_prior_handoff;
    bool publish_new_handoff;
    bool require_async_retire;
} gm_cb_iosurface_handoff_plan_t;

/* Plan IOSurface handoff chaining under _commitMu. Writeback CBs publish a new
 * handoff group; non-writeback CBs presenting drawables still wait on any pending
 * prior handoff so an empty presentDrawable CB cannot present before publish. */
static inline gm_cb_iosurface_handoff_plan_t gm_cb_plan_iosurface_handoff(
    bool has_ios_writebacks,
    size_t present_drawable_count,
    bool has_prior_handoff) {
    gm_cb_iosurface_handoff_plan_t plan = { false, false, false };
    if (has_ios_writebacks) {
        plan.wait_prior_handoff = has_prior_handoff;
        plan.publish_new_handoff = true;
        plan.require_async_retire = true;
        return plan;
    }
    if (present_drawable_count > 0u && has_prior_handoff) {
        plan.wait_prior_handoff = true;
        plan.publish_new_handoff = false;
        plan.require_async_retire = true;
        return plan;
    }
    return plan;
}

/* Decide whether a timed-out IOSurface transfer CB must quarantine the entire
 * process's Metal device (permanently failing all future submits & BO reclaim)
 * vs retaining only the unresolved CB to prevent DMA UAF. Fails closed when the
 * kernel RO seqno page is unavailable or reports a real GPU hang. */
static inline bool gm_cb_should_quarantine_device_on_ios_timeout(bool already_quarantined,
                                                                 bool seqno_page_attached,
                                                                 bool seqno_hung) {
    if (already_quarantined) return true;
    if (!seqno_page_attached) return true;
    return seqno_hung;
}

/* Telemetry ring helpers. */
void gm_cblog_init(gm_cblog_t *log);
void gm_cblog_flush_interval(gm_cblog_t *log, uint64_t now_ns);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_COMMAND_SCHED_H */
