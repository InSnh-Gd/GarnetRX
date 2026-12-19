/*
 * gm_sdma_blit.h - async SDMA 7.0 native blit/copy planner, multi-chunk
 * segmenter, and Vulkan transfer queue submission helper.
 *
 * Routes >= 1 MiB (and > 16 MiB segmented) aligned, non-overlapping buffer copies
 * through async SDMA / Vulkan transfer queues when GARNET_SDMA_RING_F_KERNEL_ASYNC
 * or a dedicated transfer queue is active, while validating bounds/alignment and
 * falling back cleanly for small, unaligned, overlapping, or host-only edges.
 */
#ifndef GARNET_METAL_CORE_GM_SDMA_BLIT_H
#define GARNET_METAL_CORE_GM_SDMA_BLIT_H

#include "gm_render_compute_encode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Matches kernel ABI RDNA4N_SDMA_RING_F_* flags in GarnetNativeABI.h. */
#ifndef GARNET_SDMA_RING_F_DIRECT_USER
#define GARNET_SDMA_RING_F_DIRECT_USER   (1u << 0)
#endif
#ifndef GARNET_SDMA_RING_F_KERNEL_ASYNC
#define GARNET_SDMA_RING_F_KERNEL_ASYNC  (1u << 1)
#endif

#define GM_SDMA_BLIT_ASYNC_MIN_BYTES     (1ull << 20)   /* 1 MiB async offload threshold */
#define GM_SDMA_BLIT_CHUNK_MAX_BYTES     (16ull << 20)  /* 16 MiB per SDMA segment */
#define GM_SDMA_BLIT_CHUNK_MIN_BYTES     (4096ull)      /* 4 KiB minimum custom chunk */
#define GM_SDMA_BLIT_ALIGN_BYTES         (4ull)         /* 4-byte SDMA 7.0 dword alignment */
#define GM_SDMA_BLIT_REGION_BATCH        64u

typedef enum {
    GM_SDMA_ROUTE_REJECT          = 0,
    GM_SDMA_ROUTE_INLINE_FALLBACK = 1,
    GM_SDMA_ROUTE_ASYNC_SDMA      = 2,
} gm_sdma_blit_route_t;

typedef enum {
    GM_SDMA_REASON_OK              = 0,
    GM_SDMA_REASON_INVALID_ARGS    = 1,
    GM_SDMA_REASON_DST_READ_ONLY   = 2,
    GM_SDMA_REASON_OUT_OF_BOUNDS   = 3,
    GM_SDMA_REASON_BELOW_THRESHOLD = 4,
    GM_SDMA_REASON_NO_ASYNC_ENGINE = 5,
    GM_SDMA_REASON_UNALIGNED       = 6,
    GM_SDMA_REASON_HOST_ONLY       = 7,
    GM_SDMA_REASON_OVERLAP         = 8,
    GM_SDMA_REASON_UNSUPPORTED_IMG = 9,
} gm_sdma_blit_reason_t;

typedef struct {
    uint32_t sdma_ring_flags;       /* Bitmask including GARNET_SDMA_RING_F_KERNEL_ASYNC */
    bool     has_vk_transfer_queue; /* Dedicated Vulkan transfer-only queue active */
    bool     disabled_by_env;       /* GARNET_NO_ASYNC_SDMA=1 kill-switch */
    uint64_t async_min_bytes;       /* 0 => GM_SDMA_BLIT_ASYNC_MIN_BYTES (1 MiB) */
    uint64_t max_chunk_bytes;       /* 0 => GM_SDMA_BLIT_CHUNK_MAX_BYTES (16 MiB) */
} gm_sdma_blit_caps_t;

typedef struct {
    VkBuffer src;
    uint64_t src_off;
    uint64_t src_len;
    VkBuffer dst;
    uint64_t dst_off;
    uint64_t dst_len;
    uint64_t copy_size;
    bool     dst_read_only;
    bool     src_host_only;
    bool     dst_host_only;
} gm_sdma_copy_req_t;

typedef struct {
    gm_sdma_blit_route_t  route;
    gm_sdma_blit_reason_t reason;
    int                   err_code;       /* 0, -EINVAL, -EACCES, -ERANGE */
    uint64_t              chunk_bytes;
    uint64_t              segment_count;  /* Exact segment count for ASYNC_SDMA */
} gm_sdma_copy_plan_t;

typedef struct {
    uint64_t async_copies;
    uint64_t async_bytes;
    uint64_t async_segments;
    uint64_t fallback_copies;
    uint64_t fallback_bytes;
    uint64_t rejected_copies;
} gm_sdma_blit_stats_t;

/* Optional async SDMA segment emitter (return 0 on success; non-zero triggers safe fallback). */
typedef int (*gm_sdma_async_chunk_fn)(void *ctx,
                                      VkBuffer src, uint64_t src_off,
                                      VkBuffer dst, uint64_t dst_off,
                                      uint64_t chunk_size,
                                      uint64_t seg_index,
                                      uint64_t seg_total);

gm_sdma_blit_caps_t gm_sdma_blit_caps_from_device(const gm_vk_device_t *vkd,
                                                  uint32_t sdma_ring_flags,
                                                  bool disabled_by_env);

/* Pure deterministic routing & segmentation planner (bounds, alignment, overlap, chunking). */
gm_sdma_copy_plan_t gm_sdma_blit_plan_copy(const gm_sdma_blit_caps_t *caps,
                                           const gm_sdma_copy_req_t *req);

/* Record or submit a buffer-to-buffer copy according to gm_sdma_blit_plan_copy(). */
bool gm_sdma_blit_record_copy(gm_vk_device_t *vkd,
                              gm_cb_state_t *cb,
                              VkCommandBuffer cmd,
                              const gm_sdma_blit_caps_t *caps,
                              const gm_sdma_copy_req_t *req,
                              gm_sdma_async_chunk_fn async_fn,
                              void *async_ctx,
                              gm_sdma_blit_stats_t *stats_out,
                              gm_sdma_copy_plan_t *plan_out);

/* Submit a recorded transfer command buffer on the dedicated transfer queue (or gfx fallback). */
VkResult gm_sdma_blit_submit_transfer(gm_vk_device_t *vkd,
                                      VkCommandBuffer transfer_cmd,
                                      VkSemaphore wait_sem, uint64_t wait_val,
                                      VkSemaphore signal_sem, uint64_t signal_val,
                                      VkFence fence);

/* ---- Async Buffer <-> Texture Transfer Routing & Timeline Handoff ---- */

typedef enum {
    GM_SDMA_DIR_BUF_TO_TEX = 0,
    GM_SDMA_DIR_TEX_TO_BUF = 1,
} gm_sdma_buf_tex_dir_t;

typedef struct {
    VkBuffer buf;
    uint64_t offset; /* Must be 4-byte aligned ((offset & 3ull) == 0ull) */
    uint64_t size;   /* Must be >= requested size */
} gm_sdma_scratch_slice_t;

/* Allocator callback for 4-byte-aligned scratch buffers used by unaligned depth/stencil copies. */
typedef bool (*gm_sdma_scratch_alloc_fn)(void *ctx,
                                         uint64_t size,
                                         gm_sdma_scratch_slice_t *out_slice);

typedef struct {
    gm_sdma_buf_tex_dir_t    dir;
    VkBuffer                 buf;
    uint64_t                 buf_off;         /* Total Vulkan buffer offset ([buf rdna4VkOffset] + off) */
    uint64_t                 buf_len;         /* Total Vulkan buffer end ([buf rdna4VkOffset] + len) */
    uint64_t                 bytes_per_row;
    uint64_t                 bytes_per_image;
    VkImage                  img;
    VkFormat                 img_vk_fmt;      /* Optional VkFormat (e.g., VK_FORMAT_D32_SFLOAT_S8_UINT) */
    VkImageLayout            img_layout;
    VkImageAspectFlags       aspect_mask;
    uint32_t                 mip_level;
    uint32_t                 array_slice;
    int32_t                  origin_x;
    int32_t                  origin_y;
    int32_t                  origin_z;
    uint32_t                 width;
    uint32_t                 height;
    uint32_t                 depth;
    uint32_t                 bpp;             /* Format or aspect bytes per pixel (or compressed block) */
    uint32_t                 block_dim;       /* 1 for uncompressed, 4 for BC/ASTC */
    uint32_t                 sample_count;    /* 1 for single-sampled */
    bool                     is_3d;
    bool                     is_depth_stencil;
    bool                     img_has_dcc;     /* Depth/stencil DCC surfaces never route through SDMA/CP DMA */
    bool                     dst_read_only;
    bool                     host_only;
    gm_sdma_scratch_alloc_fn scratch_alloc;   /* Required when depth/stencil copy has (buf_off & 3) != 0 */
    void                    *scratch_ctx;
} gm_sdma_buf_tex_req_t;

typedef struct {
    gm_sdma_blit_route_t  route;
    gm_sdma_blit_reason_t reason;
    int                   err_code;
    uint64_t              total_bytes;
    uint64_t              row_stride_bytes;
    uint64_t              slice_stride_bytes;
    uint32_t              rows_per_chunk;
    uint64_t              segment_count;
    bool                  needs_timeline_handoff;
    bool                  needs_ds_align_staging; /* True when DS copy total buf_off % 4 != 0 */
} gm_sdma_buf_tex_plan_t;

typedef int (*gm_sdma_async_buf_tex_fn)(void *ctx,
                                        const gm_sdma_buf_tex_req_t *req,
                                        const VkBufferImageCopy *region,
                                        uint64_t seg_index,
                                        uint64_t seg_total);

/* Returns true for Vulkan depth, stencil, or combined depth/stencil image formats. */
bool gm_sdma_vk_fmt_is_depth_stencil(VkFormat fmt);

/* Pure deterministic routing & chunk planner for >= 1 MiB Buffer <-> Texture copies. */
gm_sdma_buf_tex_plan_t gm_sdma_blit_plan_buf_tex(const gm_sdma_blit_caps_t *caps,
                                                 const gm_sdma_buf_tex_req_t *req);

/* Record or submit a Buffer <-> Texture copy with optional async segment callback. */
bool gm_sdma_blit_record_buf_tex(gm_vk_device_t *vkd,
                                 gm_cb_state_t *cb,
                                 VkCommandBuffer cmd,
                                 const gm_sdma_blit_caps_t *caps,
                                 const gm_sdma_buf_tex_req_t *req,
                                 gm_sdma_async_buf_tex_fn async_fn,
                                 void *async_ctx,
                                 gm_sdma_blit_stats_t *stats_out,
                                 gm_sdma_buf_tex_plan_t *plan_out);

/* Submit an async Buffer <-> Texture transfer CB with strict timeline-semaphore handoff. */
VkResult gm_sdma_blit_submit_buf_tex_handoff(gm_vk_device_t *vkd,
                                             VkCommandBuffer transfer_cmd,
                                             VkSemaphore timeline_sem,
                                             uint64_t wait_val,
                                             uint64_t signal_val,
                                             VkFence fence);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_SDMA_BLIT_H */
