// Host ASan+UBSan unit + contract test for garnet_gpl.h and GPL + EDS1/2/3 wiring.
#if __has_include(<vulkan/vulkan_core.h>)
#include <vulkan/vulkan_core.h>
#endif
#include "garnet_gpl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks = 0, g_fails = 0;

static void check(int cond, const char *msg) {
    g_checks++;
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_fails++;
    }
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = (char *)malloc((size_t)n + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t r = fread(buf, 1, (size_t)n, f);
    buf[r] = '\0';
    fclose(f);
    return buf;
}

int main(void) {
    // 1. Topology class folding
    check(garnet_gpl_topo_class(GARNET_VK_TOPO_POINT_LIST) == GARNET_VK_TOPO_POINT_LIST, "POINT_LIST stays POINT");
    check(garnet_gpl_topo_class(GARNET_VK_TOPO_LINE_LIST) == GARNET_VK_TOPO_LINE_LIST, "LINE_LIST -> LINE class");
    check(garnet_gpl_topo_class(GARNET_VK_TOPO_LINE_STRIP) == GARNET_VK_TOPO_LINE_LIST, "LINE_STRIP folds to LINE class");
    check(garnet_gpl_topo_class(GARNET_VK_TOPO_TRIANGLE_LIST) == GARNET_VK_TOPO_TRIANGLE_LIST, "TRIANGLE_LIST -> TRIANGLE class");
    check(garnet_gpl_topo_class(GARNET_VK_TOPO_TRIANGLE_STRIP) == GARNET_VK_TOPO_TRIANGLE_LIST, "TRIANGLE_STRIP folds to TRIANGLE class");
    check(garnet_gpl_topo_class(10u) == 10u, "PATCH_LIST passes through");
    check(garnet_gpl_is_strip_topo(GARNET_VK_TOPO_LINE_STRIP) && garnet_gpl_is_strip_topo(GARNET_VK_TOPO_TRIANGLE_STRIP), "strip detection true for strips");
    check(!garnet_gpl_is_strip_topo(GARNET_VK_TOPO_LINE_LIST) && !garnet_gpl_is_strip_topo(GARNET_VK_TOPO_TRIANGLE_LIST), "strip detection false for lists");

    // 2. Eligibility matrix
    check(garnet_gpl_eligible(1, 1, 0, 0, 0, 0, 0, 0, 0) == 1, "standard render PSO eligible for GPL");
    check(garnet_gpl_eligible(0, 1, 0, 0, 0, 0, 0, 0, 0) == 0, "gpl disabled -> ineligible");
    check(garnet_gpl_eligible(1, 0, 0, 0, 0, 0, 0, 0, 0) == 0, "vertex-only (no frag) -> ineligible");
    check(garnet_gpl_eligible(1, 1, 1, 0, 0, 0, 0, 0, 0) == 0, "tessellation -> ineligible");
    check(garnet_gpl_eligible(1, 1, 0, 1, 0, 0, 0, 0, 0) == 0, "ICB -> ineligible");
    check(garnet_gpl_eligible(1, 1, 0, 0, 1, 0, 0, 0, 0) == 0, "fallback placeholder -> ineligible");
    check(garnet_gpl_eligible(1, 1, 0, 0, 0, 1, 0, 0, 0) == 0, "rasterizer discard -> ineligible");
    check(garnet_gpl_eligible(1, 1, 0, 0, 0, 0, 1, 0, 0) == 0, "GPU argument tables -> ineligible");
    check(garnet_gpl_eligible(1, 1, 0, 0, 0, 0, 0, 1, 0) == 1, "binary archive pipeline stays eligible for GPL");
    check(garnet_gpl_eligible(1, 1, 0, 0, 0, 0, 0, 0, 1) == 0, "kill switch -> ineligible");

    // 3. Variant key folding
    uint64_t k_tri0 = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_LIST, 0u, 1u, 0u, 0u, 1, 1, 1);
    uint64_t k_tri1 = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_STRIP, 2u, 0u, 0x12345u, 3u, 1, 1, 1);
    check(k_tri0 == k_tri1, "GPL folds cull/front/ds/fillMode/depthClamp and TRIANGLE_LIST<->STRIP into one key");

    uint64_t k_line0 = garnet_gpl_variant_key(GARNET_VK_TOPO_LINE_LIST, 0u, 1u, 0u, 0u, 1, 1, 1);
    uint64_t k_line1 = garnet_gpl_variant_key(GARNET_VK_TOPO_LINE_STRIP, 1u, 0u, 0x99u, 2u, 1, 1, 1);
    check(k_line0 == k_line1 && k_line0 != k_tri0, "GPL separates LINE class from TRIANGLE class and folds LINE_LIST<->STRIP");

    uint64_t k_vp2 = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_LIST, 0u, 1u, 0u, (1u << 3), 1, 1, 1);
    check(k_vp2 != k_tri0, "GPL preserves viewportCount > 1 in variant key");

    uint64_t k_sl = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_LIST, 2u, 1u, 7u, 4u, 1, 1, 1);
    uint64_t k_sl_mono = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_LIST, 2u, 1u, 7u, 4u, 0, 1, 1);
    check(k_sl == k_sl_mono, "programmable sample locations falls back to full monolithic key");

    uint64_t k_nopoly = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_LIST, 0u, 0u, 0u, 1u, 1, 0, 1);
    check(k_nopoly != k_tri0, "without EDS3 polygonMode, fillLine stays in variant key");

    uint64_t k_noclamp = garnet_gpl_variant_key(GARNET_VK_TOPO_TRIANGLE_LIST, 0u, 0u, 0u, 2u, 1, 1, 0);
    check(k_noclamp != k_tri0, "without EDS3 depthClamp, depthClamp stays in variant key");

    // Monolithic key exact bit layout
    uint64_t km = garnet_gpl_variant_key(3u, 2u, 1u, 0xABCDu, 0x15u, 0, 1, 1);
    uint64_t km_exp = 3ull | (2ull << 8) | (1ull << 16) | (0xABCDull << 24) | (0x15ull << 56);
    check(km == km_exp, "monolithic key matches exact legacy layout");

    // 3b. Push-constant range builder truth table (shared by init and prewarm)
    {
        garnet_gpl_pc_range_t r0 = garnet_gpl_push_range_raw(0u, 0u, GARNET_VK_STAGE_VERTEX_BIT);
        check(r0.stageFlags == 0u && r0.offset == 0u && r0.size == 0u, "push_range none -> empty");
        garnet_gpl_pc_range_t rv = garnet_gpl_push_range_raw(32u, 0u, GARNET_VK_STAGE_VERTEX_BIT);
        check(rv.stageFlags == GARNET_VK_STAGE_VERTEX_BIT && rv.offset == 0u && rv.size == 32u, "push_range VS only");
        garnet_gpl_pc_range_t rf = garnet_gpl_push_range_raw(0u, 48u, GARNET_VK_STAGE_VERTEX_BIT);
        check(rf.stageFlags == GARNET_VK_STAGE_FRAGMENT_BIT && rf.offset == 0u && rf.size == 48u, "push_range FS only");
        garnet_gpl_pc_range_t rb1 = garnet_gpl_push_range_raw(64u, 16u, GARNET_VK_STAGE_VERTEX_BIT);
        check(rb1.stageFlags == (GARNET_VK_STAGE_VERTEX_BIT | GARNET_VK_STAGE_FRAGMENT_BIT) && rb1.offset == 0u && rb1.size == 64u,
              "push_range VS > FS merges flags and takes max size");
        garnet_gpl_pc_range_t rb2 = garnet_gpl_push_range_raw(16u, 80u, GARNET_VK_STAGE_VERTEX_BIT);
        check(rb2.stageFlags == (GARNET_VK_STAGE_VERTEX_BIT | GARNET_VK_STAGE_FRAGMENT_BIT) && rb2.offset == 0u && rb2.size == 80u,
              "push_range FS > VS merges flags and takes max size");
        garnet_gpl_pc_range_t rt = garnet_gpl_push_range_raw(24u, 24u, GARNET_VK_STAGE_TESS_EVAL_BIT);
        check(rt.stageFlags == (GARNET_VK_STAGE_TESS_EVAL_BIT | GARNET_VK_STAGE_FRAGMENT_BIT) && rt.size == 24u,
              "push_range preserves tessellation eval stage");
#if defined(VK_VERSION_1_0)
        VkPushConstantRange vkr = garnet_gpl_push_range(32u, 64u, VK_SHADER_STAGE_VERTEX_BIT);
        check(vkr.stageFlags == (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT) &&
              vkr.offset == 0u && vkr.size == 64u,
              "VkPushConstantRange garnet_gpl_push_range matches Vulkan types");
#endif
    }

    // 4. Source contract checks
    char *be = slurp("garnet_backend.m");
    char *pi = slurp("garnet_pipelines.m");
    char *me = slurp("garnet_mesh.m");
    char *cm = slurp("garnet_render_encoder.m");
    char *dd = slurp("core/gm_draw_dirty.c");
    char *so = slurp("core/gm_shader_object.c");
    check(be && pi && me && cm && dd && so, "source files readable");
    if (be && pi && me && cm && dd && so) {
        check(strstr(be, "VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME") != NULL &&
              strstr(be, "VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME") != NULL &&
              strstr(be, "VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME") != NULL,
              "garnet_backend.m queries and enables GPL + EDS3 extensions");
        check(strstr(be, "GARNET_NOGPL_FILE") != NULL &&
              strstr(be, "rdna4_gpl_prewarm_start();") != NULL &&
              strstr(be, "seeded read-only from") != NULL,
              "garnet_backend.m honors /private/tmp/garnet-nogpl, triggers pre-warm, and seeds cold app caches read-only");
        check(strstr(pi, "VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT") != NULL &&
              strstr(pi, "VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT") != NULL &&
              strstr(pi, "VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT") != NULL &&
              strstr(pi, "VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT") != NULL &&
              strstr(pi, "VK_PIPELINE_CREATE_LIBRARY_BIT_KHR") != NULL &&
              strstr(pi, "VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT") == NULL,
              "garnet_pipelines.m uses 3-library GPL fast-link without LTO");
        check(strstr(pi, "rdna4_gpl_prewarm_v4_one") != NULL &&
              strstr(pi, "@\".f.spv\"") != NULL &&
              strstr(pi, "rdna4x_v4_bind_plan_parse(") != NULL &&
              strstr(pi, "rdna4_v4_create_set0_and_layout(") != NULL &&
              strstr(pi, "rdna4_pc_save(\"prewarm\")") != NULL,
              "garnet_pipelines.m dynamically pre-warms ABI v4 spvcache fragment libraries and persists cache on miss");
        check(strstr(pi, "rdna4_pc_maybe_save_after_compile(rdna4_now() - tInit, \"gfx-pipeline-init\")") != NULL &&
              strstr(pi, "QOS_CLASS_USER_INITIATED") != NULL &&
              strstr(pi, "QOS_CLASS_UTILITY") != NULL,
              "garnet_pipelines.m triggers incremental PSO-init save and USER_INITIATED->UTILITY prewarm QoS");
        check(strstr(be, "MESA_SHADER_CACHE_DISABLE") != NULL &&
              strstr(be, "rdna4_dp_prewarm(2u)") != NULL &&
              strstr(be, "rdna4pc_derive_key_v3(") != NULL &&
              strstr(be, "rdna4pc_over_cap(") != NULL,
              "garnet_backend.m wires Mesa cache disable, WS pool prewarm, v3 key derivation, and cap warning");
        check(strstr(cm, "gm_draw_dirty_flush(") != NULL &&
              strstr(cm, "RDNA4R.cmdSetCullMode") != NULL &&
              strstr(cm, "RDNA4R.cmdSetFrontFace") != NULL &&
              strstr(cm, "RDNA4R.cmdSetPrimitiveTopology") != NULL &&
              strstr(cm, "RDNA4R.cmdSetPrimitiveRestartEnable") != NULL &&
              strstr(cm, "RDNA4R.cmdSetPolygonMode") != NULL &&
              strstr(cm, "RDNA4R.cmdSetDepthClampEnable") != NULL &&
              strstr(cm, "RDNA4R.cmdSetDepthClipEnable") != NULL &&
              strstr(cm, "RDNA4R.cmdSetDepthTestEnable") != NULL &&
              strstr(cm, "RDNA4R.cmdSetStencilOp") != NULL &&
              strstr(dd, "ext->cmd_set_polygon_mode(") != NULL &&
              strstr(dd, "ext->cmd_set_depth_clamp_enable(") != NULL &&
              strstr(dd, "ext->cmd_set_depth_clip_enable(") != NULL &&
              strstr(dd, "ext->cmd_set_stencil_op(") != NULL,
              "garnet_render_encoder.m + gm_draw_dirty.c emit all Vulkan 1.3 + EDS3 dynamic states for GPL pipelines");
        check(strstr(cm, "gm_draw_dirty_set_cull_mode(") != NULL &&
              strstr(cm, "gm_draw_dirty_set_depth_stencil(") != NULL &&
              strstr(dd, "GM_DD_CULL_FRONT") != NULL &&
              strstr(dd, "GM_DD_DEPTH_STENCIL") != NULL,
              "garnet_render_encoder.m + gm_draw_dirty.c dirty-track raster and depth/stencil dynamic state in setters");
        check(strstr(be, "RDNA4R.cmdSetDepthClipEnable") != NULL &&
              strstr(be, "d->vk.cmd_set_depth_clip_enable") != NULL &&
              strstr(pi, "VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT") != NULL &&
              strstr(pi, "VkPipelineRasterizationDepthClipStateCreateInfoEXT") != NULL &&
              strstr(me, "VkPipelineRasterizationDepthClipStateCreateInfoEXT") != NULL &&
              strstr(cm, "gm_draw_dirty_set_depth_clip(") != NULL &&
              strstr(cm, "gm_eds3_set_depth_clip(") != NULL &&
              strstr(so, "vkd->vk.cmd_set_depth_clip_enable(") != NULL,
              "depth clip is wired through backend, draw-dirty, EDS3, and static/dynamic pipeline paths");
    }
    free(be); free(pi); free(me); free(cm); free(dd); free(so);

    printf("test-gpl: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
