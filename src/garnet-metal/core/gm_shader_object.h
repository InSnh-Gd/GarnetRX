/*
 * gm_shader_object.h - VK_EXT_shader_object per-stage lifecycle,
 * disk-cacheable VK_SHADER_CODE_TYPE_BINARY_EXT fast-reload, linked-stage fallback,
 * and complete VK_EXT_extended_dynamic_state3 bitmask dirty-tracked emission table.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef GARNET_METAL_CORE_GM_SHADER_OBJECT_H
#define GARNET_METAL_CORE_GM_SHADER_OBJECT_H

#include "gm_vk_device.h"
#include "../garnet_vertex_divisor.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_SO_BIN_MAGIC        0x474D534Fu /* 'GMSO' */
#define GM_SO_BIN_VERSION      1u
#define GM_SO_MAX_BIN_BYTES    (16u * 1024u * 1024u)
#define GM_SO_CACHE_CAP        128u
#define GM_EDS3_MAX_COLOR_ATTS 8u
#define GM_SO_MAX_VTX_BINDINGS 31u
#define GM_SO_MAX_VTX_ATTRS    31u
#define GM_SO_STRIDE_DYNAMIC   0xFFFFFFFFu

typedef enum {
    GM_SO_STAGE_VERTEX   = 0,
    GM_SO_STAGE_FRAGMENT = 1,
    GM_SO_STAGE_MESH     = 2,
    GM_SO_STAGE_TASK     = 3,
    GM_SO_STAGE_COMPUTE  = 4,
    GM_SO_STAGE_COUNT    = 5,
} gm_so_stage_t;

/* On-disk binary framing header for VK_SHADER_CODE_TYPE_BINARY_EXT cache blobs. */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t vendor_id;
    uint32_t device_id;
    uint8_t  cache_uuid[VK_UUID_SIZE];
    uint32_t stage;
    uint32_t next_stage;
    uint32_t flags;
    uint32_t binary_len;
    uint8_t  key_sha256[32];
    uint64_t layout_hash;
    uint64_t fnv1a64;
} gm_so_bin_hdr_t;

typedef struct {
    gm_so_stage_t               stage;
    VkShaderStageFlags          next_stage;
    VkShaderCreateFlagsEXT      flags;
    const uint32_t             *spirv_words;
    size_t                      spirv_bytes;
    const char                 *entry_point;
    uint32_t                    set_layout_count;
    const VkDescriptorSetLayout *set_layouts;
    uint32_t                    push_range_count;
    const VkPushConstantRange  *push_ranges;
    const VkSpecializationInfo *spec_info;
    uint64_t                    layout_hash;
    const char                 *disk_cache_dir; /* Optional: NULL disables disk binary cache */
} gm_so_stage_desc_t;

typedef struct {
    uint8_t            key_sha256[32];
    gm_so_stage_t      stage;
    VkShaderStageFlags next_stage;
    VkShaderCreateFlagsEXT flags;
    uint64_t           layout_hash;
} gm_so_key_t;

typedef struct {
    gm_so_key_t key;
    VkShaderEXT shader;
    uint64_t    lru_tick;
    uint32_t    refcnt;
    bool        occupied;
} gm_so_cache_entry_t;

typedef struct {
    VkShaderEXT shader;
    uint64_t    retire_serial;
} gm_so_retired_t;

typedef struct {
    gm_vk_device_t      *vkd;
    gm_mutex_t           mu; /* Rank 4 */
    gm_so_cache_entry_t  entries[GM_SO_CACHE_CAP];
    uint64_t             lru_clock;

    /* Deferred GPU-serial retirement queue (zero live GPU UAF on LRU eviction). */
    uint64_t             current_serial;
    gm_so_retired_t     *retired;
    size_t               retired_count;
    size_t               retired_cap;

    /* Telemetry counters. */
    uint64_t             mem_hits;
    uint64_t             disk_binary_hits;
    uint64_t             disk_binary_misses;
    uint64_t             incompatible_reloads;
    uint64_t             spirv_compiles;
    uint64_t             binary_saves;
    uint64_t             linked_fallbacks;
    uint64_t             evictions;
    uint64_t             deferred_retirements;
    uint64_t             reaped_shaders;
} gm_so_mgr_t;

/* Complete EDS3 dynamic-state dirty bitmask. */
enum {
    GM_EDS3_DIRTY_POLYGON_MODE      = (1u << 0),
    GM_EDS3_DIRTY_DEPTH_CLAMP       = (1u << 1),
    GM_EDS3_DIRTY_COLOR_BLEND_EN    = (1u << 2),
    GM_EDS3_DIRTY_COLOR_BLEND_EQ    = (1u << 3),
    GM_EDS3_DIRTY_COLOR_WRITE_MASK  = (1u << 4),
    GM_EDS3_DIRTY_RAST_SAMPLES      = (1u << 5),
    GM_EDS3_DIRTY_SAMPLE_MASK       = (1u << 6),
    GM_EDS3_DIRTY_ALPHA_TO_COVERAGE = (1u << 7),
    GM_EDS3_DIRTY_DEPTH_CLIP        = (1u << 8),
    GM_EDS3_DIRTY_ALL               = 0x1FFu,
};

typedef struct {
    VkPolygonMode           polygon_mode;
    VkBool32                depth_clamp_enable;
    VkBool32                depth_clip_enable;
    uint32_t                color_attachment_count;
    VkBool32                color_blend_enable[GM_EDS3_MAX_COLOR_ATTS];
    VkColorBlendEquationEXT color_blend_eq[GM_EDS3_MAX_COLOR_ATTS];
    VkColorComponentFlags   color_write_mask[GM_EDS3_MAX_COLOR_ATTS];
    VkSampleCountFlagBits   rasterization_samples;
    VkSampleMask            sample_mask[2];
    VkBool32                alpha_to_coverage_enable;

    uint32_t                dirty_mask;
    bool                    initialized;
    uint64_t                cmds_emitted;
    uint64_t                cmds_elided;
} gm_eds3_state_t;

/* Capability & runtime kill-switch queries (GARNET_SHADER_OBJECT=0 disables both). */
bool gm_so_is_enabled(const gm_vk_device_t *vkd);
bool gm_eds3_is_enabled(const gm_vk_device_t *vkd);

/* Stage conversion helpers. */
VkShaderStageFlagBits gm_so_stage_to_vk(gm_so_stage_t stage);
VkShaderStageFlags    gm_so_default_next_stage(gm_so_stage_t stage, bool has_fragment);

/* Compute deterministic cache key (SHA-256 of SPIR-V + entry point + stage/layout). */
bool gm_so_compute_key(const gm_so_stage_desc_t *desc, gm_so_key_t *out_key);

/* Manager lifecycle (destroys every cached and retired VkShaderEXT cleanly after device idle). */
void gm_so_mgr_init(gm_so_mgr_t *mgr, gm_vk_device_t *vkd);
void gm_so_mgr_destroy(gm_so_mgr_t *mgr);

/* Update active submission serial used to tag LRU-evicted shaders, defer explicit
 * retirement, and reap shaders whose retire_serial <= completed_serial. */
void     gm_so_mgr_set_serial(gm_so_mgr_t *mgr, uint64_t current_serial);
bool     gm_so_mgr_retire(gm_so_mgr_t *mgr, VkShaderEXT shader, uint64_t retire_serial);
uint32_t gm_so_mgr_reap(gm_so_mgr_t *mgr, uint64_t completed_serial);

/* Per-stage independent VkShaderEXT fetch/compile with binary disk cache reload & save.
 * Increments entry refcnt on success; callers MUST pair with gm_so_release_stage(). */
VkResult gm_so_get_or_create_stage(gm_so_mgr_t *mgr,
                                   const gm_so_stage_desc_t *desc,
                                   VkShaderEXT *out_shader,
                                   bool *out_from_binary_cache);
void     gm_so_release_stage(gm_so_mgr_t *mgr, VkShaderEXT shader);

/* Linked-stage fallback (e.g. VS+FS or Task+Mesh created with LINK_STAGE_BIT_EXT).
 * Caller owns returned handles and destroys them with gm_so_destroy_shader(). */
VkResult gm_so_create_linked_pair(gm_so_mgr_t *mgr,
                                  const gm_so_stage_desc_t *first_stage,
                                  const gm_so_stage_desc_t *second_stage,
                                  VkShaderEXT out_shaders[2]);

void gm_so_destroy_shader(const gm_vk_device_t *vkd, VkShaderEXT shader);

/* Bind graphics (VS/FS or Task/Mesh/FS, unbinding unused stages), unbind all graphics
 * shader objects (required when switching back to a legacy VkPipeline), or bind compute. */
bool gm_so_cmd_bind_graphics(const gm_vk_device_t *vkd,
                             VkCommandBuffer cmd,
                             VkShaderEXT vs,
                             VkShaderEXT fs,
                             VkShaderEXT task,
                             VkShaderEXT mesh);
bool gm_so_cmd_unbind_graphics(const gm_vk_device_t *vkd,
                               VkCommandBuffer cmd);
bool gm_so_cmd_bind_compute(const gm_vk_device_t *vkd,
                            VkCommandBuffer cmd,
                            VkShaderEXT cs);

typedef struct {
    uint32_t binding;
    uint32_t buffer_index;
    uint32_t stride;         /* Bytes, or GM_SO_STRIDE_DYNAMIC when dynamic_stride is true */
    uint32_t step_function;  /* GARNET_VSTEP_* (0=constant, 1=per-vertex, 2=per-instance) */
    uint64_t step_rate;      /* Metal stepRate (instance divisor) */
    bool     dynamic_stride;
} gm_so_vtx_binding_in_t;

typedef struct {
    uint32_t location;
    uint32_t binding;
    uint32_t mtl_format;     /* Optional MTLVertexFormat when vk_format == VK_FORMAT_UNDEFINED */
    VkFormat vk_format;      /* Optional pre-translated VkFormat (takes precedence if non-zero) */
    uint32_t offset;
} gm_so_vtx_attr_in_t;

typedef struct {
    uint32_t                              binding_count;
    uint32_t                              attr_count;
    VkVertexInputBindingDescription2EXT   bindings[GM_SO_MAX_VTX_BINDINGS];
    VkVertexInputAttributeDescription2EXT attrs[GM_SO_MAX_VTX_ATTRS];
    uint32_t                              buffer_indices[GM_SO_MAX_VTX_BINDINGS];
    bool                                  dynamic_stride[GM_SO_MAX_VTX_BINDINGS];
    bool                                  has_dynamic_stride;
} gm_so_vertex_input_t;

/* Translate Metal MTLVertexFormat numeric enum to VkFormat (VK_FORMAT_UNDEFINED if unsupported). */
VkFormat gm_so_mtl_vertex_format_to_vk(uint32_t mtl_fmt);

/* Translate Metal/ABI v4 vertex bindings + attributes into VK_EXT_shader_object
 * VkVertexInputBindingDescription2EXT / VkVertexInputAttributeDescription2EXT arrays.
 * Fail-closed: returns false on any unsupported format, step function, divisor, or limit overflow. */
bool gm_so_translate_vertex_input(const gm_vk_device_t *vkd,
                                  const gm_so_vtx_binding_in_t *bindings_in,
                                  uint32_t binding_count,
                                  const gm_so_vtx_attr_in_t *attrs_in,
                                  uint32_t attr_count,
                                  const garnet_vdiv_caps_t *vdiv_caps,
                                  gm_so_vertex_input_t *out);

/* Emit vkCmdSetVertexInputEXT (patching runtime strides if vi->has_dynamic_stride is set). */
bool gm_so_cmd_emit_vertex_input(const gm_vk_device_t *vkd,
                                 VkCommandBuffer cmd,
                                 const gm_so_vertex_input_t *vi,
                                 const uint32_t *runtime_strides,
                                 uint32_t runtime_stride_count);

/* Emit mandatory VK_EXT_shader_object dynamic states (VUID-vkCmdDraw-None-086xx) before draw:
 * ViewportWithCount, ScissorWithCount, VertexInputEXT, RasterizerDiscardEnable,
 * DepthBiasEnable, DepthBoundsTestEnable, LineWidth, SampleMaskEXT,
 * SampleLocationsEnableEXT (when VK_EXT_sample_locations is enabled),
 * AlphaToOneEnableEXT, and LogicOpEnableEXT. */
bool gm_so_cmd_emit_mandatory_state_ex(const gm_vk_device_t *vkd,
                                       VkCommandBuffer cmd,
                                       uint32_t vp_count,
                                       const VkViewport *vps,
                                       uint32_t sc_count,
                                       const VkRect2D *scs,
                                       bool rasterizer_discard,
                                       bool depth_bias_enable,
                                       VkSampleCountFlagBits samples,
                                       uint32_t sample_mask,
                                       bool alpha_to_one,
                                       bool logic_op_enable,
                                       const gm_so_vertex_input_t *vertex_input,
                                       const uint32_t *runtime_strides,
                                       uint32_t runtime_stride_count);

bool gm_so_cmd_emit_mandatory_state(const gm_vk_device_t *vkd,
                                    VkCommandBuffer cmd,
                                    uint32_t vp_count,
                                    const VkViewport *vps,
                                    uint32_t sc_count,
                                    const VkRect2D *scs,
                                    bool rasterizer_discard,
                                    bool depth_bias_enable,
                                    VkSampleCountFlagBits samples,
                                    uint32_t sample_mask,
                                    bool alpha_to_one,
                                    bool logic_op_enable);

/* EDS3 dynamic-state dirty-tracked setters and command emission. */
void gm_eds3_reset(gm_eds3_state_t *st);
void gm_eds3_set_polygon_mode(gm_eds3_state_t *st, VkPolygonMode mode);
void gm_eds3_set_depth_clamp(gm_eds3_state_t *st, bool enable);
void gm_eds3_set_depth_clip(gm_eds3_state_t *st, bool enable);
void gm_eds3_set_color_attachment_count(gm_eds3_state_t *st, uint32_t count);
void gm_eds3_set_color_blend_enable(gm_eds3_state_t *st, uint32_t att, bool enable);
void gm_eds3_set_color_blend_equation(gm_eds3_state_t *st, uint32_t att,
                                      const VkColorBlendEquationEXT *eq);
void gm_eds3_set_color_write_mask(gm_eds3_state_t *st, uint32_t att,
                                  VkColorComponentFlags mask);
void gm_eds3_set_rasterization_samples(gm_eds3_state_t *st, VkSampleCountFlagBits samples);
void gm_eds3_set_sample_mask(gm_eds3_state_t *st, uint32_t mask0, uint32_t mask1);
void gm_eds3_set_alpha_to_coverage(gm_eds3_state_t *st, bool enable);

/* Synchronize all pipeline-owned EDS3 color blend, write-mask, and multisample fields.
 * Uses max(pass_color_count, pso_color_count) so switching from a 2-attachment MRT PSO
 * to a 1-attachment PSO explicitly clears attachment 1's blend/write-mask state. */
void gm_eds3_sync_from_pipeline(gm_eds3_state_t *st,
                                uint32_t pass_color_count,
                                uint32_t pso_color_count,
                                const VkPipelineColorBlendAttachmentState *pso_blends,
                                VkSampleCountFlagBits samples,
                                uint32_t sample_mask,
                                bool alpha_to_coverage);

/* Emit only dirty EDS3 commands; returns number of commands emitted. */
uint32_t gm_eds3_flush(const gm_vk_device_t *vkd, VkCommandBuffer cmd, gm_eds3_state_t *st);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_SHADER_OBJECT_H */
