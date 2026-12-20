/*
 * test-core-draw-dirty.c - Linux ASan+UBSan behavioral test suite for
 * core/gm_draw_dirty.{h,c} and gm_pack_v4_stage_inputs tex_meta propagation:
 * verifies zero redundant vkCmdSet* & Set-1 descriptor rebinds across consecutive
 * identical draws, minimal targeted emission on single-state mutation, and clean
 * invalidation on render-pass begin, sub-CB rollover, and pipeline/layout switches.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/gm_binding_encode.h"
#include "core/gm_draw_dirty.h"

typedef struct {
    uint32_t viewport;
    uint32_t scissor;
    uint32_t cull;
    uint32_t front_face;
    uint32_t poly_mode;
    uint32_t depth_clamp;
    uint32_t depth_clip;
    VkBool32 last_depth_clip;
    uint32_t depth_bias;
    uint32_t blend_const;
    uint32_t stencil_ref;
    uint32_t depth_test;
    uint32_t depth_write;
    uint32_t depth_cmp;
    uint32_t stencil_test;
    uint32_t stencil_op;
    uint32_t topology;
    uint32_t prim_restart;
    uint32_t bind_set1;
    VkDescriptorSet last_set1;
    VkPipelineLayout last_set1_layout;
} dd_counts_t;

static dd_counts_t g_cnt;
static float g_blend[4];

static VKAPI_ATTR void VKAPI_CALL rec_viewport(VkCommandBuffer c, uint32_t f, uint32_t n, const VkViewport *v) {
    (void)c; (void)f; (void)n; (void)v; g_cnt.viewport++;
}
static VKAPI_ATTR void VKAPI_CALL rec_scissor(VkCommandBuffer c, uint32_t f, uint32_t n, const VkRect2D *r) {
    (void)c; (void)f; (void)n; (void)r; g_cnt.scissor++;
}
static VKAPI_ATTR void VKAPI_CALL rec_cull(VkCommandBuffer c, VkCullModeFlags m) {
    (void)c; (void)m; g_cnt.cull++;
}
static VKAPI_ATTR void VKAPI_CALL rec_front(VkCommandBuffer c, VkFrontFace f) {
    (void)c; (void)f; g_cnt.front_face++;
}
static VKAPI_ATTR void VKAPI_CALL rec_poly(VkCommandBuffer c, VkPolygonMode m) {
    (void)c; (void)m; g_cnt.poly_mode++;
}
static VKAPI_ATTR void VKAPI_CALL rec_dclamp(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e; g_cnt.depth_clamp++;
}
static VKAPI_ATTR void VKAPI_CALL rec_dclip(VkCommandBuffer c, VkBool32 e) {
    (void)c; g_cnt.depth_clip++; g_cnt.last_depth_clip = e;
}
static VKAPI_ATTR void VKAPI_CALL rec_dbias(VkCommandBuffer c, float a, float b, float s) {
    (void)c; (void)a; (void)b; (void)s; g_cnt.depth_bias++;
}
static VKAPI_ATTR void VKAPI_CALL rec_blend(VkCommandBuffer c, const float rgba[4]) {
    (void)c;
    memcpy(g_blend, rgba, sizeof(g_blend));
    g_cnt.blend_const++;
}
static VKAPI_ATTR void VKAPI_CALL rec_sref(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t r) {
    (void)c; (void)f; (void)r; g_cnt.stencil_ref++;
}
static VKAPI_ATTR void VKAPI_CALL rec_dtest(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e; g_cnt.depth_test++;
}
static VKAPI_ATTR void VKAPI_CALL rec_dwrite(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e; g_cnt.depth_write++;
}
static VKAPI_ATTR void VKAPI_CALL rec_dcmp(VkCommandBuffer c, VkCompareOp op) {
    (void)c; (void)op; g_cnt.depth_cmp++;
}
static VKAPI_ATTR void VKAPI_CALL rec_stest(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e; g_cnt.stencil_test++;
}
static VKAPI_ATTR void VKAPI_CALL rec_sop(VkCommandBuffer c, VkStencilFaceFlags f,
                                          VkStencilOp a, VkStencilOp b, VkStencilOp d, VkCompareOp op) {
    (void)c; (void)f; (void)a; (void)b; (void)d; (void)op; g_cnt.stencil_op++;
}
static VKAPI_ATTR void VKAPI_CALL rec_topo(VkCommandBuffer c, VkPrimitiveTopology t) {
    (void)c; (void)t; g_cnt.topology++;
}
static VKAPI_ATTR void VKAPI_CALL rec_prestart(VkCommandBuffer c, VkBool32 e) {
    (void)c; (void)e; g_cnt.prim_restart++;
}
static VKAPI_ATTR void VKAPI_CALL rec_bind_ds(VkCommandBuffer c, VkPipelineBindPoint bp,
                                              VkPipelineLayout l, uint32_t first, uint32_t cnt,
                                              const VkDescriptorSet *sets, uint32_t dc, const uint32_t *doff) {
    (void)c; (void)bp; (void)dc; (void)doff;
    if (first == 1u && cnt == 1u && sets) {
        g_cnt.bind_set1++;
        g_cnt.last_set1 = sets[0];
        g_cnt.last_set1_layout = l;
    }
}

static void test_hot_draw_elision_and_invalidation(void) {
    memset(&g_cnt, 0, sizeof(g_cnt));
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    vk.cmd_set_viewport           = rec_viewport;
    vk.cmd_set_scissor            = rec_scissor;
    vk.cmd_set_cull_mode          = rec_cull;
    vk.cmd_set_front_face         = rec_front;
    vk.cmd_set_depth_bias         = rec_dbias;
    vk.cmd_set_blend_constants    = rec_blend;
    vk.cmd_set_stencil_reference  = rec_sref;
    vk.cmd_bind_descriptor_sets   = rec_bind_ds;

    gm_draw_dyn_procs_t ext = {
        .cmd_set_cull_mode                = rec_cull,
        .cmd_set_front_face               = rec_front,
        .cmd_set_primitive_topology       = rec_topo,
        .cmd_set_primitive_restart_enable = rec_prestart,
        .cmd_set_polygon_mode             = rec_poly,
        .cmd_set_depth_clamp_enable       = rec_dclamp,
        .cmd_set_depth_clip_enable        = rec_dclip,
        .cmd_set_depth_test_enable        = rec_dtest,
        .cmd_set_depth_write_enable       = rec_dwrite,
        .cmd_set_depth_compare_op         = rec_dcmp,
        .cmd_set_stencil_test_enable      = rec_stest,
        .cmd_set_stencil_op               = rec_sop,
    };

    const VkCommandBuffer cmd   = (VkCommandBuffer)(uintptr_t)0xC001u;
    const VkPipeline pipeA      = (VkPipeline)(uintptr_t)0xA001u;
    const VkPipeline pipeB      = (VkPipeline)(uintptr_t)0xA002u;
    const VkPipelineLayout lay1 = (VkPipelineLayout)(uintptr_t)0xB001u;
    const VkPipelineLayout lay2 = (VkPipelineLayout)(uintptr_t)0xB002u;
    const VkDescriptorSet set1  = (VkDescriptorSet)(uintptr_t)0xD001u;

    gm_draw_dirty_t dd;
    gm_draw_dirty_init(&dd);

    VkViewport vp = { 0.0f, 0.0f, 1920.0f, 1080.0f, 0.0f, 1.0f };
    VkRect2D sc   = { { 0, 0 }, { 1920u, 1080u } };
    float blend[4] = { 1.0f, 0.5f, 0.25f, 0.75f };
    gm_depth_stencil_state_t ds;
    memset(&ds, 0, sizeof(ds));
    ds.depth_test_enable = true;
    ds.depth_write_enable = true;
    ds.depth_compare_op = VK_COMPARE_OP_LESS;

    gm_draw_dirty_set_viewports(&dd, &vp, 1u);
    gm_draw_dirty_set_scissors(&dd, &sc, 1u);
    gm_draw_dirty_set_cull_mode(&dd, VK_CULL_MODE_BACK_BIT);
    gm_draw_dirty_set_front_face(&dd, VK_FRONT_FACE_CLOCKWISE);
    gm_draw_dirty_set_polygon_mode(&dd, VK_POLYGON_MODE_FILL);
    gm_draw_dirty_set_depth_clamp(&dd, VK_FALSE);
    gm_draw_dirty_set_depth_clip(&dd, VK_TRUE);
    gm_draw_dirty_set_depth_bias(&dd, 1.0f, 0.0f, 2.0f);
    gm_draw_dirty_set_blend_constants(&dd, blend);
    gm_draw_dirty_set_stencil_ref(&dd, 7u, 7u);
    gm_draw_dirty_set_depth_stencil(&dd, &ds);
    gm_draw_dirty_set_topology(&dd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

    /* Draw #1: emits initial dynamic state & binds Set-1 once. */
    gm_draw_dirty_on_pipeline_switch(&dd, pipeA, lay1);
    assert(gm_draw_dirty_bind_set1(&dd, &vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lay1, set1));
    uint32_t emitted1 = gm_draw_dirty_flush(&dd, &vk, &ext, cmd);
    assert(emitted1 > 0u);
    assert(g_cnt.bind_set1 == 1u);
    assert(g_cnt.viewport == 1u && g_cnt.scissor == 1u);
    assert(g_cnt.cull == 1u && g_cnt.front_face == 1u);
    assert(g_cnt.depth_clip == 1u && g_cnt.last_depth_clip == VK_TRUE);
    assert(g_cnt.depth_bias == 1u && g_cnt.blend_const == 1u && g_cnt.stencil_ref == 1u);
    assert(memcmp(g_blend, blend, sizeof(blend)) == 0);

    /* Draws #2..#101 with identical state: ZERO dynamic-state calls & ZERO Set-1 rebinds! */
    dd_counts_t snap = g_cnt;
    for (int i = 0; i < 100; ++i) {
        gm_draw_dirty_set_viewports(&dd, &vp, 1u);
        gm_draw_dirty_set_scissors(&dd, &sc, 1u);
        gm_draw_dirty_set_cull_mode(&dd, VK_CULL_MODE_BACK_BIT);
        gm_draw_dirty_set_front_face(&dd, VK_FRONT_FACE_CLOCKWISE);
        gm_draw_dirty_set_depth_clip(&dd, VK_TRUE);
        gm_draw_dirty_set_depth_bias(&dd, 1.0f, 0.0f, 2.0f);
        gm_draw_dirty_set_blend_constants(&dd, blend);
        gm_draw_dirty_set_stencil_ref(&dd, 7u, 7u);
        gm_draw_dirty_set_depth_stencil(&dd, &ds);
        gm_draw_dirty_set_topology(&dd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        assert(!gm_draw_dirty_bind_set1(&dd, &vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lay1, set1));
        assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 0u);
    }
    assert(memcmp(&snap, &g_cnt, sizeof(snap)) == 0);
    assert(dd.set1_elided == 100ull);
    assert(dd.vk_dyn_elided >= 100ull);

    /* Mutating ONLY scissor emits ONLY vkCmdSetScissor. */
    VkRect2D sc2 = { { 10, 20 }, { 800u, 600u } };
    gm_draw_dirty_set_scissors(&dd, &sc2, 1u);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 1u);
    assert(g_cnt.scissor == snap.scissor + 1u);
    assert(g_cnt.viewport == snap.viewport);
    assert(g_cnt.cull == snap.cull);

    /* Mutating ONLY front/back stencil ref to distinct values emits 2 vkCmdSetStencilReference calls. */
    gm_draw_dirty_set_stencil_ref(&dd, 3u, 9u);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 2u);
    assert(g_cnt.stencil_ref == snap.stencil_ref + 2u);

    /* Pipeline switch with SAME layout preserves Set-1 binding, marks dynamic state dirty. */
    gm_draw_dirty_on_pipeline_switch(&dd, pipeB, lay1);
    assert(!gm_draw_dirty_bind_set1(&dd, &vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lay1, set1));
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) > 0u);

    /* Pipeline switch with DIFFERENT layout invalidates Set-1 so it rebinds cleanly. */
    gm_draw_dirty_on_pipeline_switch(&dd, pipeA, lay2);
    assert(gm_draw_dirty_bind_set1(&dd, &vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lay2, set1));
    assert(g_cnt.bind_set1 == 2u && g_cnt.last_set1_layout == lay2);

    /* Render-pass begin & sub-CB rollover invalidate ALL dynamic state & Set-1 while preserving values. */
    gm_draw_dirty_on_pass_begin(&dd);
    assert(gm_draw_dirty_bind_set1(&dd, &vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lay2, set1));
    assert(g_cnt.bind_set1 == 3u);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) > 0u);
    assert(g_cnt.blend_const == 3u && memcmp(g_blend, blend, sizeof(blend)) == 0);

    gm_draw_dirty_on_subcb_rollover(&dd);
    assert(gm_draw_dirty_bind_set1(&dd, &vk, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, lay2, set1));
    assert(g_cnt.bind_set1 == 4u);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) > 0u);
    assert(g_cnt.blend_const == 4u && memcmp(g_blend, blend, sizeof(blend)) == 0);
}

static void test_depth_clip_emits_independently_of_clamp(void) {
    memset(&g_cnt, 0, sizeof(g_cnt));
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    gm_draw_dyn_procs_t ext = {
        .cmd_set_depth_clip_enable = rec_dclip,
    };
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC0C1u;
    gm_draw_dirty_t dd;
    gm_draw_dirty_init(&dd);

    gm_draw_dirty_set_depth_clip(&dd, VK_TRUE);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 1u);
    assert(g_cnt.depth_clip == 1u && g_cnt.last_depth_clip == VK_TRUE);

    gm_draw_dirty_set_depth_clip(&dd, VK_TRUE);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 0u);
    assert(g_cnt.depth_clip == 1u);

    gm_draw_dirty_set_depth_clip(&dd, VK_FALSE);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 1u);
    assert(g_cnt.depth_clip == 2u && g_cnt.last_depth_clip == VK_FALSE);

    gm_draw_dirty_set_depth_clip(&dd, VK_FALSE);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 0u);
    assert(g_cnt.depth_clip == 2u);
}

static void test_depth_clip_ext_gate_blocks_vk_fallback(void) {
    memset(&g_cnt, 0, sizeof(g_cnt));
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    vk.cmd_set_depth_clip_enable = rec_dclip;
    gm_draw_dyn_procs_t ext;
    memset(&ext, 0, sizeof(ext));
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC0C2u;
    gm_draw_dirty_t dd;
    gm_draw_dirty_init(&dd);

    gm_draw_dirty_set_depth_clip(&dd, VK_TRUE);
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 0u);
    assert(g_cnt.depth_clip == 0u);
}

static void test_cached_tex_meta_zero_lock_packing(void) {
    gm_stage_slots_t slots;
    memset(&slots, 0, sizeof(slots));
    slots.tex_res_ids[5] = 0x105ull;
    slots.tex_mask_lo = (1ull << 5);
    slots.tex_meta[5] = (gm_stage_tex_meta_t){
        .levels = 9u,
        .level_base = 123u,
        .int_channels = 4u,
        .bicubic = 7u,
    };
    slots.tex_res_ids[70] = 0x170ull;
    slots.tex_mask_hi = (1ull << (70u - 64u));
    slots.tex_meta[70] = (gm_stage_tex_meta_t){
        .levels = 4u,
        .level_base = 456u,
        .int_channels = 2u,
        .bicubic = 3u,
    };

    rdna4x_v4_stage_inputs_t in;
    gm_pack_v4_stage_inputs(&slots, 0x8000ull, 0ull, 0ull, &in);
    assert(in.tex_levels[5] == 9u && in.tex_level_base[5] == 123u);
    assert(in.tex_int_channels[5] == 4u && in.tex_bicubic[5] == 7u);
    assert(in.tex_levels[70] == 4u && in.tex_level_base[70] == 456u);
    assert(in.tex_int_channels[70] == 2u && in.tex_bicubic[70] == 3u);
}

static uint32_t g_gl_lo_en, g_gl_lo_op, g_gl_pv, g_gl_sm;
static VkBool32 g_last_lo_en;
static VkLogicOp g_last_lo;
static VkProvokingVertexModeEXT g_last_pv;
static VkSampleMask g_last_sm;

static VKAPI_ATTR void VKAPI_CALL rec_lo_en(VkCommandBuffer c, VkBool32 e) {
    (void)c; g_gl_lo_en++; g_last_lo_en = e;
}
static VKAPI_ATTR void VKAPI_CALL rec_lo(VkCommandBuffer c, VkLogicOp op) {
    (void)c; g_gl_lo_op++; g_last_lo = op;
}
static VKAPI_ATTR void VKAPI_CALL rec_pv(VkCommandBuffer c, VkProvokingVertexModeEXT m) {
    (void)c; g_gl_pv++; g_last_pv = m;
}
static VKAPI_ATTR void VKAPI_CALL rec_sm(VkCommandBuffer c, VkSampleCountFlagBits s, const VkSampleMask *m) {
    (void)c; (void)s; g_gl_sm++; g_last_sm = m ? *m : 0u;
}

static void test_gl_spi_dynamic_states(void) {
    assert(gm_metal_logic_op_to_vk(0u) == VK_LOGIC_OP_CLEAR);
    assert(gm_metal_logic_op_to_vk(2u) == VK_LOGIC_OP_COPY);
    assert(gm_metal_logic_op_to_vk(5u) == VK_LOGIC_OP_INVERT);
    assert(gm_metal_logic_op_to_vk(10u) == VK_LOGIC_OP_XOR);
    assert(gm_metal_logic_op_to_vk(12u) == VK_LOGIC_OP_AND_REVERSE);
    assert(gm_metal_logic_op_to_vk(15u) == VK_LOGIC_OP_OR_INVERTED);

    assert(gm_metal_compute_sample_mask(4u, UINT64_MAX, 1.0f, false) == 0xFu);
    assert(gm_metal_compute_sample_mask(4u, 0xFFFFFFFFull, 1.0f, true) == 0xFu);
    assert(gm_metal_compute_sample_mask(4u, 0xAu, 1.0f, false) == 0xAu);
    assert(gm_metal_compute_sample_mask(4u, UINT64_MAX, 0.5f, false) == 0x3u);
    assert(gm_metal_compute_sample_mask(4u, UINT64_MAX, 0.5f, true) == 0xCu);
    assert(gm_metal_compute_sample_mask(4u, 0xAu, 0.5f, true) == 0x8u);

    g_gl_lo_en = g_gl_lo_op = g_gl_pv = g_gl_sm = 0u;
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    gm_draw_dyn_procs_t ext;
    memset(&ext, 0, sizeof(ext));
    ext.cmd_set_primitive_topology = rec_topo;
    ext.cmd_set_primitive_restart_enable = rec_prestart;
    ext.cmd_set_logic_op_enable = rec_lo_en;
    ext.cmd_set_logic_op = rec_lo;
    ext.cmd_set_provoking_vertex_mode = rec_pv;
    ext.cmd_set_sample_mask = rec_sm;

    gm_draw_dirty_t dd;
    gm_draw_dirty_init(&dd);
    const VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC009u;

    /* GL primitive restart override disables restart even on triangle strips when enabled == false. */
    gm_draw_dirty_set_topology(&dd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
    assert(dd.prim_restart == VK_TRUE);
    gm_draw_dirty_set_primitive_restart(&dd, false, true);
    assert(dd.prim_restart == VK_FALSE);
    gm_draw_dirty_set_topology(&dd, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);
    assert(dd.prim_restart == VK_FALSE);

    gm_draw_dirty_set_logic_op(&dd, true, gm_metal_logic_op_to_vk(10u), true);
    gm_draw_dirty_set_provoking_vertex(&dd, VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT, true);
    gm_draw_dirty_set_sample_mask(&dd, VK_SAMPLE_COUNT_4_BIT, 0x5u, true);
    uint32_t em = gm_draw_dirty_flush(&dd, &vk, &ext, cmd);
    assert(em > 0u);
    assert(g_gl_lo_en == 1u && g_last_lo_en == VK_TRUE);
    assert(g_gl_lo_op == 1u && g_last_lo == VK_LOGIC_OP_XOR);
    assert(g_gl_pv == 1u && g_last_pv == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT);
    assert(g_gl_sm == 1u && g_last_sm == 0x5u);

    /* Identical second flush elides everything. */
    assert(gm_draw_dirty_flush(&dd, &vk, &ext, cmd) == 0u);
}

int main(void) {
    test_hot_draw_elision_and_invalidation();
    test_depth_clip_emits_independently_of_clamp();
    test_depth_clip_ext_gate_blocks_vk_fallback();
    test_cached_tex_meta_zero_lock_packing();
    test_gl_spi_dynamic_states();
    printf("PASS test-core-draw-dirty\n");
    return 0;
}
