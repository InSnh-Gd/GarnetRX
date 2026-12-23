/*
 * gm_draw_dirty.h - Per-encoder hot-draw dynamic-state & Set-1 bindless descriptor
 * dirty tracker. Elides redundant vkCmdSet* and Set-1 vkCmdBindDescriptorSets calls
 * across identical consecutive draws while invalidating cleanly on render-pass begin,
 * sub-CB rollover, and pipeline/layout switches.
 */
#ifndef GARNET_METAL_CORE_GM_DRAW_DIRTY_H
#define GARNET_METAL_CORE_GM_DRAW_DIRTY_H

#include "gm_common.h"
#include "gm_states_residency.h"
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GM_DD_MAX_VIEWPORTS 16u
#define GM_DD_MAX_SCISSORS  16u

enum {
    GM_DD_VIEWPORT      = (1u << 0),
    GM_DD_SCISSOR       = (1u << 1),
    GM_DD_CULL_FRONT    = (1u << 2),
    GM_DD_POLY_CLAMP    = (1u << 3),
    GM_DD_DEPTH_BIAS    = (1u << 4),
    GM_DD_BLEND_CONST   = (1u << 5),
    GM_DD_STENCIL_REF   = (1u << 6),
    GM_DD_DEPTH_STENCIL = (1u << 7),
    GM_DD_TOPOLOGY      = (1u << 8),
    GM_DD_SET1          = (1u << 9),
    GM_DD_LOGIC_OP      = (1u << 10),
    GM_DD_PROVOKING_VTX = (1u << 11),
    GM_DD_SAMPLE_MASK   = (1u << 12),
    GM_DD_DEPTH_CLIP    = (1u << 13),
    GM_DD_ALL_DYN       = 0x3DFFu,
    GM_DD_ALL           = 0x3FFFu,
};

/* Extended dynamic state function pointers (optional; null slots are safely skipped). */
typedef struct {
    PFN_vkCmdSetCullMode               cmd_set_cull_mode;
    PFN_vkCmdSetFrontFace              cmd_set_front_face;
    PFN_vkCmdSetPrimitiveTopology      cmd_set_primitive_topology;
    PFN_vkCmdSetPrimitiveRestartEnable cmd_set_primitive_restart_enable;
    PFN_vkCmdSetPolygonModeEXT         cmd_set_polygon_mode;
    PFN_vkCmdSetDepthClampEnableEXT    cmd_set_depth_clamp_enable;
    PFN_vkCmdSetDepthClipEnableEXT     cmd_set_depth_clip_enable;
    PFN_vkCmdSetDepthTestEnable        cmd_set_depth_test_enable;
    PFN_vkCmdSetDepthWriteEnable       cmd_set_depth_write_enable;
    PFN_vkCmdSetDepthCompareOp         cmd_set_depth_compare_op;
    PFN_vkCmdSetStencilTestEnable      cmd_set_stencil_test_enable;
    PFN_vkCmdSetStencilOp              cmd_set_stencil_op;
    PFN_vkCmdSetLogicOpEnableEXT       cmd_set_logic_op_enable;
    PFN_vkCmdSetLogicOpEXT             cmd_set_logic_op;
    PFN_vkCmdSetProvokingVertexModeEXT cmd_set_provoking_vertex_mode;
    PFN_vkCmdSetSampleMaskEXT          cmd_set_sample_mask;
} gm_draw_dyn_procs_t;

typedef struct {
    uint32_t                 dirty;
    VkPipeline               cur_pipe;
    VkPipelineLayout         cur_layout;

    VkDescriptorSet          bound_set1;
    VkPipelineLayout         bound_set1_layout;
    bool                     set1_bound;

    uint32_t                 viewport_count;
    VkViewport               viewports[GM_DD_MAX_VIEWPORTS];
    uint32_t                 scissor_count;
    VkRect2D                 scissors[GM_DD_MAX_SCISSORS];

    VkCullModeFlags          cull_mode;
    VkFrontFace              front_face;
    VkPolygonMode            polygon_mode;
    VkBool32                 depth_clamp;
    VkBool32                 depth_clip;
    float                    depth_bias[3];      /* constant, clamp, slope */
    float                    blend_constants[4]; /* r, g, b, a */
    uint32_t                 stencil_ref[2];     /* front, back */

    gm_depth_stencil_state_t ds_state;
    bool                     has_ds_state;
    bool                     ds_emitted;

    VkPrimitiveTopology      topology;
    VkBool32                 prim_restart;
    bool                     topo_emitted;
    bool                     prim_restart_override;
    bool                     prim_restart_user;

    VkBool32                 logic_op_enable;
    VkLogicOp                logic_op;
    bool                     logic_op_active;
    bool                     logic_op_emitted;

    VkProvokingVertexModeEXT provoking_vertex_mode;
    bool                     provoking_vertex_active;
    bool                     provoking_vertex_emitted;

    VkSampleCountFlagBits    sample_mask_samples;
    uint32_t                 sample_mask_val;
    bool                     sample_mask_active;
    bool                     sample_mask_emitted;

    /* Per-encoder emission vs elision counters. */
    uint64_t                 vk_dyn_emitted;
    uint64_t                 vk_dyn_elided;
    uint64_t                 set1_emitted;
    uint64_t                 set1_elided;
} gm_draw_dirty_t;

void gm_draw_dirty_init(gm_draw_dirty_t *dd);
void gm_draw_dirty_on_pass_begin(gm_draw_dirty_t *dd);
void gm_draw_dirty_on_subcb_rollover(gm_draw_dirty_t *dd);
void gm_draw_dirty_on_pipeline_switch(gm_draw_dirty_t *dd, VkPipeline pipe, VkPipelineLayout layout);

void gm_draw_dirty_set_viewports(gm_draw_dirty_t *dd, const VkViewport *vps, uint32_t count);
void gm_draw_dirty_set_scissors(gm_draw_dirty_t *dd, const VkRect2D *scs, uint32_t count);
void gm_draw_dirty_set_cull_mode(gm_draw_dirty_t *dd, VkCullModeFlags cull);
void gm_draw_dirty_set_front_face(gm_draw_dirty_t *dd, VkFrontFace front);
void gm_draw_dirty_set_polygon_mode(gm_draw_dirty_t *dd, VkPolygonMode mode);
void gm_draw_dirty_set_depth_clamp(gm_draw_dirty_t *dd, VkBool32 clamp);
void gm_draw_dirty_set_depth_clip(gm_draw_dirty_t *dd, VkBool32 clip);
void gm_draw_dirty_set_depth_bias(gm_draw_dirty_t *dd, float constant, float clamp, float slope);
void gm_draw_dirty_set_blend_constants(gm_draw_dirty_t *dd, const float rgba[4]);
void gm_draw_dirty_set_stencil_ref(gm_draw_dirty_t *dd, uint32_t front_ref, uint32_t back_ref);
void gm_draw_dirty_set_depth_stencil(gm_draw_dirty_t *dd, const gm_depth_stencil_state_t *ds_or_null);
void gm_draw_dirty_set_topology(gm_draw_dirty_t *dd, VkPrimitiveTopology topo);
void gm_draw_dirty_set_primitive_restart(gm_draw_dirty_t *dd, bool enabled, bool override_on);
void gm_draw_dirty_set_logic_op(gm_draw_dirty_t *dd, bool enable, VkLogicOp op, bool active);
void gm_draw_dirty_set_provoking_vertex(gm_draw_dirty_t *dd, VkProvokingVertexModeEXT mode, bool active);
void gm_draw_dirty_set_sample_mask(gm_draw_dirty_t *dd, VkSampleCountFlagBits samples,
                                     uint32_t mask, bool active);

/* Map Metal/D3D logicOperation low-4-bit enum to Vulkan VkLogicOp. */
static inline VkLogicOp gm_metal_logic_op_to_vk(uint32_t mtl_op) {
    static const VkLogicOp k_map[16] = {
        VK_LOGIC_OP_CLEAR,         /* 0 */
        VK_LOGIC_OP_SET,           /* 1 */
        VK_LOGIC_OP_COPY,          /* 2 */
        VK_LOGIC_OP_COPY_INVERTED, /* 3 */
        VK_LOGIC_OP_NO_OP,         /* 4 */
        VK_LOGIC_OP_INVERT,        /* 5 */
        VK_LOGIC_OP_AND,           /* 6 */
        VK_LOGIC_OP_NAND,          /* 7 */
        VK_LOGIC_OP_OR,            /* 8 */
        VK_LOGIC_OP_NOR,           /* 9 */
        VK_LOGIC_OP_XOR,           /* 10 */
        VK_LOGIC_OP_EQUIVALENT,    /* 11 */
        VK_LOGIC_OP_AND_REVERSE,   /* 12 */
        VK_LOGIC_OP_AND_INVERTED,  /* 13 */
        VK_LOGIC_OP_OR_REVERSE,    /* 14 */
        VK_LOGIC_OP_OR_INVERTED,   /* 15 */
    };
    return k_map[mtl_op & 0xFu];
}

/* Compute effective Vulkan sample mask from Metal sampleMask + sampleCoverage + sampleCoverageInvert. */
static inline uint32_t gm_metal_compute_sample_mask(uint32_t samples, uint64_t sample_mask,
                                                    float coverage, bool coverage_invert) {
    if (samples == 0u) samples = 1u;
    if (samples > 32u) samples = 32u;
    const uint32_t all_bits = (samples >= 32u) ? 0xFFFFFFFFu : ((1u << samples) - 1u);
    uint32_t mask = (uint32_t)(sample_mask & (uint64_t)all_bits);
    if (isnan(coverage)) coverage = 0.0f;
    if (coverage < 0.0f) coverage = 0.0f;
    if (coverage > 1.0f) coverage = 1.0f;
    if (coverage < 1.0f) {
        uint32_t cov_cnt = (uint32_t)(coverage * (float)samples + 0.5f);
        if (cov_cnt > samples) cov_cnt = samples;
        uint32_t cov_mask = (cov_cnt == 0u) ? 0u : ((cov_cnt >= 32u) ? 0xFFFFFFFFu : ((1u << cov_cnt) - 1u));
        if (coverage_invert) cov_mask = (~cov_mask) & all_bits;
        mask &= cov_mask;
    }
    return mask;
}

/* Emit only the dynamic-state Vulkan commands marked dirty; returns emitted command count. */
uint32_t gm_draw_dirty_flush(gm_draw_dirty_t *dd,
                             const gm_vk_dispatch_t *vk,
                             const gm_draw_dyn_procs_t *ext,
                             VkCommandBuffer cmd);

/* Bind Set-1 bindless descriptor set only when not already bound for (layout, set1). */
bool gm_draw_dirty_bind_set1(gm_draw_dirty_t *dd,
                             const gm_vk_dispatch_t *vk,
                             VkCommandBuffer cmd,
                             VkPipelineBindPoint bp,
                             VkPipelineLayout layout,
                             VkDescriptorSet set1);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_DRAW_DIRTY_H */
