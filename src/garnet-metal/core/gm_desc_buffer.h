/*
 * gm_desc_buffer.h - VK_EXT_descriptor_buffer GPU-VA ring allocator,
 * direct vkGetDescriptorEXT writer, alignment/wraparound protection, and automatic
 * fail-closed fallback to legacy Set-0/Set-1 descriptor pools.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef GARNET_METAL_CORE_GM_DESC_BUFFER_H
#define GARNET_METAL_CORE_GM_DESC_BUFFER_H

#include "gm_vk_device.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_DB_DEFAULT_RES_RING_BYTES (4u * 1024u * 1024u)
#define GM_DB_DEFAULT_SMP_RING_BYTES (4u * 1024u * 1024u)
#define GM_DB_MAX_FRAMES_IN_FLIGHT   64u
#define GM_DB_MAX_ACTIVE_RECORDERS   64u

typedef enum {
    GM_DB_MODE_LEGACY_FALLBACK   = 0,
    GM_DB_MODE_DESCRIPTOR_BUFFER = 1,
} gm_db_mode_t;

typedef enum {
    GM_DB_SET_NONE          = 0, /* Ineligible: fall back to push/legacy descriptor sets */
    GM_DB_SET_RESOURCE_ONLY = 1, /* Resource-only set -> res_ring (buffer index 0) */
    GM_DB_SET_SAMPLER_ONLY  = 2, /* Sampler-only set -> smp_ring (buffer index 1) */
    GM_DB_SET_COMBINED      = 3, /* Mixed resources + samplers -> smp_ring (buffer index 1) */
} gm_db_set_kind_t;

typedef struct {
    uint64_t     serial;
    uint64_t     end_pos; /* Monotonic total_allocated high-water mark */
} gm_db_frame_mark_t;

typedef struct {
    uint64_t id;
    uint64_t res_pin;
    uint64_t smp_pin;
    bool     active;
} gm_db_recorder_t;

typedef struct {
    VkBuffer            buffer;
    VkDeviceMemory      memory;
    VkDeviceAddress     gpu_va;
    uint8_t            *mapped;
    VkDeviceSize        capacity;
    VkDeviceSize        offset_alignment;
    VkDeviceSize        head;
    VkDeviceSize        tail;
    VkDeviceSize        in_use;
    VkDeviceSize        frame_bytes_accum;
    uint64_t            total_allocated;
    uint64_t            total_reclaimed;
    uint64_t            completed_pos;
    bool                is_sampler_ring;

    gm_db_frame_mark_t  marks[GM_DB_MAX_FRAMES_IN_FLIGHT];
    uint32_t            mark_head;
    uint32_t            mark_count;

    /* Telemetry counters. */
    uint64_t            alloc_count;
    uint64_t            wrap_count;
    uint64_t            overflow_fallbacks;
    uint64_t            recorder_pin_stalls;
} gm_db_ring_t;

typedef struct {
    VkDeviceSize    offset;
    VkDeviceSize    size;
    uint8_t        *cpu_ptr;
    VkDeviceAddress gpu_va;
    bool            is_sampler;
    bool            allows_resources;
} gm_db_slice_t;

typedef struct {
    gm_vk_device_t                               *vkd;
    gm_mutex_t                                    mu; /* Rank 5 */
    gm_db_mode_t                                  mode;
    gm_db_ring_t                                  res_ring;
    gm_db_ring_t                                  smp_ring;
    bool                                          smp_ring_allows_resources;
    VkPhysicalDeviceDescriptorBufferPropertiesEXT props;

    /* Active recording-CB pins so concurrent/out-of-order CB submissions never
     * reclaim or overwrite slices belonging to a still-recording command buffer. */
    gm_db_recorder_t                              recorders[GM_DB_MAX_ACTIVE_RECORDERS];
    uint32_t                                      active_recorder_count;
    uint32_t                                      overflow_recorder_count;
    uint64_t                                      overflow_res_pin;
    uint64_t                                      overflow_smp_pin;
    uint64_t                                      next_recorder_id;

    /* Telemetry counters. */
    uint64_t                                      desc_buf_draws;
    uint64_t                                      legacy_fallback_draws;
    uint64_t                                      bind_ring_calls;
    uint64_t                                      set_offset_calls;
} gm_desc_buf_mgr_t;

/* Capability & runtime kill-switch query (GARNET_DESC_BUFFER=0 forces legacy fallback). */
bool gm_db_is_enabled(const gm_vk_device_t *vkd);

/* Initialize manager; automatically falls back to GM_DB_MODE_LEGACY_FALLBACK if
 * unavailable, killed via GARNET_DESC_BUFFER=0, or if GPU buffer allocation fails. */
VkResult gm_db_mgr_init(gm_desc_buf_mgr_t *mgr,
                        gm_vk_device_t *vkd,
                        VkDeviceSize res_ring_bytes,
                        VkDeviceSize smp_ring_bytes);

void gm_db_mgr_destroy(gm_desc_buf_mgr_t *mgr);

/* Descriptor byte-size lookup from hardware VkPhysicalDeviceDescriptorBufferPropertiesEXT. */
size_t gm_db_descriptor_size(const gm_desc_buf_mgr_t *mgr, VkDescriptorType type);

/* Classify a descriptor set's binding types to pick res_ring (0), smp_ring (1), or legacy fallback. */
gm_db_set_kind_t gm_db_classify_set_types(gm_desc_buf_mgr_t *mgr,
                                          const uint32_t *vk_types,
                                          uint32_t count,
                                          bool uses_bindless_heap);

/* Verify a descriptor slice's entire GPU VA range resides within RADV's 32-bit address32_hi window. */
bool gm_db_slice_va_matches_hi(const gm_db_slice_t *slice, uint32_t address32_hi);

/* Sub-allocate an offset-aligned descriptor slice from resource or sampler ring.
 * Returns false on ring exhaustion (caller automatically falls back to legacy Set-0/Set-1). */
bool gm_db_alloc_resource_slice(gm_desc_buf_mgr_t *mgr,
                                VkDeviceSize size_bytes,
                                gm_db_slice_t *out_slice);
bool gm_db_alloc_sampler_slice(gm_desc_buf_mgr_t *mgr,
                               VkDeviceSize size_bytes,
                               gm_db_slice_t *out_slice);
bool gm_db_alloc_combined_slice(gm_desc_buf_mgr_t *mgr,
                                VkDeviceSize size_bytes,
                                gm_db_slice_t *out_slice);

/* Per-CB recording pin lifecycle: prevents concurrent/out-of-order CB submission
 * from reclaiming slices belonging to an unsubmitted or still-recording CB. */
uint64_t gm_db_begin_recording(gm_desc_buf_mgr_t *mgr);
bool     gm_db_commit_recording(gm_desc_buf_mgr_t *mgr, uint64_t recorder_id, uint64_t submit_serial);
void     gm_db_abort_recording(gm_desc_buf_mgr_t *mgr, uint64_t recorder_id);

/* Record frame submission watermark and reclaim completed GPU frames. */
bool gm_db_end_frame(gm_desc_buf_mgr_t *mgr, uint64_t submit_serial);
void gm_db_reclaim(gm_desc_buf_mgr_t *mgr, uint64_t completed_serial);

/* Direct raw descriptor emission via vkGetDescriptorEXT into mapped GPU ring memory. */
bool gm_db_write_buffer_desc(gm_desc_buf_mgr_t *mgr,
                             const gm_db_slice_t *slice,
                             VkDeviceSize binding_offset,
                             VkDescriptorType type,
                             VkDeviceAddress buf_va,
                             VkDeviceSize range,
                             VkFormat texel_format);

bool gm_db_write_image_desc(gm_desc_buf_mgr_t *mgr,
                            const gm_db_slice_t *slice,
                            VkDeviceSize binding_offset,
                            VkDescriptorType type,
                            VkImageView view,
                            VkImageLayout layout,
                            VkSampler sampler);

bool gm_db_write_sampler_desc(gm_desc_buf_mgr_t *mgr,
                              const gm_db_slice_t *slice,
                              VkDeviceSize binding_offset,
                              VkSampler sampler);

/* Command-buffer binding helpers (index 0 = resource ring, index 1 = sampler ring). */
bool gm_db_cmd_bind_rings(gm_desc_buf_mgr_t *mgr, VkCommandBuffer cmd);
bool gm_db_cmd_set_offsets(gm_desc_buf_mgr_t *mgr,
                           VkCommandBuffer cmd,
                           VkPipelineBindPoint bind_point,
                           VkPipelineLayout layout,
                           uint32_t first_set,
                           uint32_t set_count,
                           const uint32_t *buf_indices,
                           const VkDeviceSize *offsets);

/* Thread-safe mode query (locks mgr->mu). */
gm_db_mode_t gm_db_get_mode(gm_desc_buf_mgr_t *mgr);

/* Select draw binding path with automatic legacy Set-0/Set-1 fallback accounting. */
gm_db_mode_t gm_db_select_draw_path(gm_desc_buf_mgr_t *mgr, bool slice_ok);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_DESC_BUFFER_H */
