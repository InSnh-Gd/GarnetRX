/*
 * test-core-shader-object.c - ASan+UBSan host unit tests for gm_shader_object.{h,c}:
 * Per-stage VkShaderEXT lifecycle (VS/FS/MS/TS/CS), disk binary cache hit/miss/corruption/
 * incompatible-binary fallback, LRU eviction leak safety, linked-stage fallback,
 * complete EDS3 dirty-mask elision, and GARNET_SHADER_OBJECT=0 kill-switch.
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mock_vk_device.h"
#include "core/gm_shader_object.h"

static void cleanup_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    char p[768];
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        (void)unlink(p);
    }
    closedir(d);
    (void)rmdir(dir);
}

static void test_per_stage_lifecycle_and_binary_cache(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    /* Default-ON for non-WS without setting GARNET_SHADER_OBJECT=1. */
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.depth_clip_enable && dev.feats.eds3_depth_clip_enable);
    assert(dev.vk.cmd_set_depth_clip_enable != NULL);
    assert(gm_so_is_enabled(&dev));
    assert(gm_eds3_is_enabled(&dev));

    char tmpl[] = "/tmp/gm-so-cache-XXXXXX";
    char *cache_dir = mkdtemp(tmpl);
    assert(cache_dir != NULL);

    /* Simulate Seatbelt EPERM on fsync — binary cache save must still succeed! */
    mv.inject_fsync_errno = EPERM;

    gm_so_mgr_t mgr;
    gm_so_mgr_init(&mgr, &dev);

    const uint32_t vs_spv[4] = { 0x07230203u, 0x00010500u, 0x11111111u, 1u };
    const uint32_t fs_spv[4] = { 0x07230203u, 0x00010500u, 0x22222222u, 2u };
    const uint32_t ms_spv[4] = { 0x07230203u, 0x00010500u, 0x33333333u, 3u };
    const uint32_t ts_spv[4] = { 0x07230203u, 0x00010500u, 0x44444444u, 4u };
    const uint32_t cs_spv[4] = { 0x07230203u, 0x00010500u, 0x55555555u, 5u };

    gm_so_stage_desc_t vs_desc = {
        .stage = GM_SO_STAGE_VERTEX,
        .next_stage = gm_so_default_next_stage(GM_SO_STAGE_VERTEX, true),
        .spirv_words = vs_spv, .spirv_bytes = sizeof(vs_spv),
        .entry_point = "vs_main", .layout_hash = 0x1234ull,
        .disk_cache_dir = cache_dir,
    };
    gm_so_stage_desc_t fs_desc = {
        .stage = GM_SO_STAGE_FRAGMENT,
        .next_stage = 0u,
        .spirv_words = fs_spv, .spirv_bytes = sizeof(fs_spv),
        .entry_point = "fs_main", .layout_hash = 0x1234ull,
        .disk_cache_dir = cache_dir,
    };
    gm_so_stage_desc_t ts_desc = {
        .stage = GM_SO_STAGE_TASK,
        .next_stage = gm_so_default_next_stage(GM_SO_STAGE_TASK, true),
        .spirv_words = ts_spv, .spirv_bytes = sizeof(ts_spv),
        .entry_point = "ts_main", .layout_hash = 0x5678ull,
        .disk_cache_dir = cache_dir,
    };
    gm_so_stage_desc_t ms_desc = {
        .stage = GM_SO_STAGE_MESH,
        .next_stage = gm_so_default_next_stage(GM_SO_STAGE_MESH, true),
        .spirv_words = ms_spv, .spirv_bytes = sizeof(ms_spv),
        .entry_point = "ms_main", .layout_hash = 0x5678ull,
        .disk_cache_dir = cache_dir,
    };
    gm_so_stage_desc_t cs_desc = {
        .stage = GM_SO_STAGE_COMPUTE,
        .next_stage = 0u,
        .spirv_words = cs_spv, .spirv_bytes = sizeof(cs_spv),
        .entry_point = "cs_main", .layout_hash = 0x9999ull,
        .disk_cache_dir = cache_dir,
    };

    VkShaderEXT vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderEXT ts = VK_NULL_HANDLE, ms = VK_NULL_HANDLE, cs = VK_NULL_HANDLE;
    bool from_bin = true;

    assert(gm_so_get_or_create_stage(&mgr, &vs_desc, &vs, &from_bin) == VK_SUCCESS);
    assert(vs != VK_NULL_HANDLE && !from_bin);
    assert(gm_so_get_or_create_stage(&mgr, &fs_desc, &fs, &from_bin) == VK_SUCCESS);
    assert(gm_so_get_or_create_stage(&mgr, &ts_desc, &ts, &from_bin) == VK_SUCCESS);
    assert(gm_so_get_or_create_stage(&mgr, &ms_desc, &ms, &from_bin) == VK_SUCCESS);
    assert(gm_so_get_or_create_stage(&mgr, &cs_desc, &cs, &from_bin) == VK_SUCCESS);
    assert(mgr.spirv_compiles == 5u);
    assert(mgr.binary_saves == 5u);
    assert(mgr.disk_binary_misses == 5u);
    assert(mv.create_shader_spirv_calls == 5u);

    /* Second lookup hits in-memory cache (zero Vulkan calls). */
    VkShaderEXT vs2 = VK_NULL_HANDLE;
    assert(gm_so_get_or_create_stage(&mgr, &vs_desc, &vs2, &from_bin) == VK_SUCCESS);
    assert(vs2 == vs && mgr.mem_hits == 1u && mv.create_shader_spirv_calls == 5u);

    /* Graphics/Compute bind helpers + strict mesh/task stage validation. */
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC100u;
    assert(gm_so_cmd_bind_graphics(&dev, cmd, vs, fs, VK_NULL_HANDLE, VK_NULL_HANDLE));
    assert(mv.bind_shaders_calls == 1u && mv.last_bind_shader_count == 7u);
    assert(gm_so_cmd_bind_graphics(&dev, cmd, VK_NULL_HANDLE, fs, ts, ms));
    assert(!gm_so_cmd_bind_graphics(&dev, cmd, vs, fs, ts, ms));               /* mix VS & Mesh */
    assert(!gm_so_cmd_bind_graphics(&dev, cmd, vs, fs, ts, VK_NULL_HANDLE));   /* mix VS & Task */
    assert(!gm_so_cmd_bind_graphics(&dev, cmd, VK_NULL_HANDLE, fs, ts, VK_NULL_HANDLE)); /* Task without Mesh */
    dev.feats.mesh_shader = false;
    assert(!gm_so_cmd_bind_graphics(&dev, cmd, VK_NULL_HANDLE, fs, ts, ms));   /* Mesh disabled */
    assert(!gm_so_cmd_bind_graphics(&dev, cmd, VK_NULL_HANDLE, fs, VK_NULL_HANDLE, ms)); /* Mesh disabled */
    dev.feats.mesh_shader = true;
    assert(gm_so_cmd_bind_compute(&dev, cmd, cs));

    /* Linked-stage fallback (VS+FS created together with LINK_STAGE_BIT_EXT). */
    VkShaderEXT linked[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    assert(gm_so_create_linked_pair(&mgr, &vs_desc, &fs_desc, linked) == VK_SUCCESS);
    assert(linked[0] != VK_NULL_HANDLE && linked[1] != VK_NULL_HANDLE);
    assert(mgr.linked_fallbacks == 1u && mv.create_shader_linked_calls == 1u);
    gm_so_destroy_shader(&dev, linked[0]);
    gm_so_destroy_shader(&dev, linked[1]);

    gm_so_mgr_destroy(&mgr);
    mv.inject_fsync_errno = 0;

    /* Cold restart with fresh manager -> hits disk VK_SHADER_CODE_TYPE_BINARY_EXT! */
    gm_so_mgr_t mgr2;
    gm_so_mgr_init(&mgr2, &dev);
    VkShaderEXT vs_bin = VK_NULL_HANDLE;
    from_bin = false;
    assert(gm_so_get_or_create_stage(&mgr2, &vs_desc, &vs_bin, &from_bin) == VK_SUCCESS);
    assert(vs_bin != VK_NULL_HANDLE && from_bin);
    assert(mgr2.disk_binary_hits == 1u && mgr2.spirv_compiles == 0u);
    assert(mv.create_shader_binary_calls == 1u);

    /* Simulate driver update returning VK_INCOMPATIBLE_SHADER_BINARY_EXT -> auto SPIR-V fallback! */
    mv.inject_incompatible_shader_binary = true;
    VkShaderEXT fs_recomp = VK_NULL_HANDLE;
    from_bin = true;
    assert(gm_so_get_or_create_stage(&mgr2, &fs_desc, &fs_recomp, &from_bin) == VK_SUCCESS);
    assert(fs_recomp != VK_NULL_HANDLE && !from_bin);
    assert(mgr2.incompatible_reloads == 1u && mgr2.spirv_compiles == 1u);
    mv.inject_incompatible_shader_binary = false;

    /* Corrupt cached CS blob on disk -> FNV-1a fails cleanly -> recompiles from SPIR-V! */
    gm_so_key_t cs_key;
    assert(gm_so_compute_key(&cs_desc, &cs_key));
    char hex[65];
    gm_hex_encode(cs_key.key_sha256, 32u, hex);
    char cs_path[640];
    snprintf(cs_path, sizeof(cs_path), "%s/gmso-s%u-%s.bin", cache_dir, (unsigned)cs_key.stage, hex);
    int fd = open(cs_path, O_RDWR);
    assert(fd >= 0);
    uint8_t bad_byte = 0xAAu;
    assert(pwrite(fd, &bad_byte, 1u, (off_t)sizeof(gm_so_bin_hdr_t)) == 1);
    close(fd);

    VkShaderEXT cs_recomp = VK_NULL_HANDLE;
    from_bin = true;
    assert(gm_so_get_or_create_stage(&mgr2, &cs_desc, &cs_recomp, &from_bin) == VK_SUCCESS);
    assert(cs_recomp != VK_NULL_HANDLE && !from_bin);
    assert(mgr2.spirv_compiles == 2u);

    gm_so_mgr_destroy(&mgr2);
    cleanup_dir(cache_dir);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_lru_eviction_and_eds3_dirty_tracking(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Exceed GM_SO_CACHE_CAP to verify LRU eviction defers destruction until GPU serial retires
     * (zero live GPU UAF while in-flight CBs still reference evicted VkShaderEXT handles). */
    gm_so_mgr_t mgr;
    gm_so_mgr_init(&mgr, &dev);
    gm_so_mgr_set_serial(&mgr, 10u);
    for (uint32_t i = 0u; i < GM_SO_CACHE_CAP + 16u; ++i) {
        uint32_t spv[4] = { 0x07230203u, 0x00010500u, i, i ^ 0x5A5A5A5Au };
        gm_so_stage_desc_t d = {
            .stage = GM_SO_STAGE_FRAGMENT,
            .spirv_words = spv, .spirv_bytes = sizeof(spv),
            .entry_point = "main", .layout_hash = i,
        };
        VkShaderEXT sh = VK_NULL_HANDLE;
        assert(gm_so_get_or_create_stage(&mgr, &d, &sh, NULL) == VK_SUCCESS);
        assert(sh != VK_NULL_HANDLE);
        gm_so_release_stage(&mgr, sh);
    }
    assert(mgr.evictions == 16u);
    assert(mgr.deferred_retirements == 16u);
    /* All 16 evicted handles MUST still be alive before completed_serial reaches 10! */
    assert(mock_vk_live_count(&mv, 8u) == GM_SO_CACHE_CAP + 16u);
    assert(gm_so_mgr_reap(&mgr, 9u) == 0u);
    assert(mock_vk_live_count(&mv, 8u) == GM_SO_CACHE_CAP + 16u);
    /* Once GPU completes serial 10, all 16 evicted shaders are reaped cleanly! */
    assert(gm_so_mgr_reap(&mgr, 10u) == 16u);
    assert(mgr.reaped_shaders == 16u);
    assert(mock_vk_live_count(&mv, 8u) == GM_SO_CACHE_CAP);

    /* Refcount pin regression: when all GM_SO_CACHE_CAP entries are actively held
     * (refcnt > 0), LRU eviction MUST refuse to evict them (no UAF on live PSOs). */
    {
        gm_so_mgr_t pinned_mgr;
        gm_so_mgr_init(&pinned_mgr, &dev);
        VkShaderEXT pinned[GM_SO_CACHE_CAP];
        for (uint32_t i = 0u; i < GM_SO_CACHE_CAP; ++i) {
            uint32_t spv[4] = { 0x07230203u, 0x00010500u, 0x10000u + i, i ^ 0xA5A5A5A5u };
            gm_so_stage_desc_t d = {
                .stage = GM_SO_STAGE_FRAGMENT,
                .spirv_words = spv, .spirv_bytes = sizeof(spv),
                .entry_point = "main", .layout_hash = 0x10000u + i,
            };
            assert(gm_so_get_or_create_stage(&pinned_mgr, &d, &pinned[i], NULL) == VK_SUCCESS);
            assert(pinned[i] != VK_NULL_HANDLE);
        }
        uint32_t extra_spv[4] = { 0x07230203u, 0x00010500u, 0x99999u, 0x11111u };
        gm_so_stage_desc_t extra_d = {
            .stage = GM_SO_STAGE_FRAGMENT,
            .spirv_words = extra_spv, .spirv_bytes = sizeof(extra_spv),
            .entry_point = "main", .layout_hash = 0x99999u,
        };
        VkShaderEXT extra_sh = VK_NULL_HANDLE;
        assert(gm_so_get_or_create_stage(&pinned_mgr, &extra_d, &extra_sh, NULL) == VK_ERROR_OUT_OF_POOL_MEMORY);
        assert(extra_sh == VK_NULL_HANDLE);
        assert(pinned_mgr.evictions == 0u);
        /* Releasing one slot makes it eligible for eviction without touching pinned entries. */
        gm_so_release_stage(&pinned_mgr, pinned[0]);
        assert(gm_so_get_or_create_stage(&pinned_mgr, &extra_d, &extra_sh, NULL) == VK_SUCCESS);
        assert(extra_sh != VK_NULL_HANDLE);
        assert(pinned_mgr.evictions == 1u);
        gm_so_release_stage(&pinned_mgr, extra_sh);
        for (uint32_t i = 1u; i < GM_SO_CACHE_CAP; ++i) {
            gm_so_release_stage(&pinned_mgr, pinned[i]);
        }
        gm_so_mgr_destroy(&pinned_mgr);
    }

    /* Specialization constant collision regression: identical pData bytes with different
     * constantID (or different offset/size) MUST produce distinct keys & VkShaderEXT handles! */
    {
        const uint32_t spv[4] = { 0x07230203u, 0x00010500u, 0xCAFEBABEu, 0x12345678u };
        const uint32_t const_val[2] = { 42u, 42u };
        VkSpecializationMapEntry map_a = { .constantID = 0u, .offset = 0u, .size = 4u };
        VkSpecializationMapEntry map_b = { .constantID = 1u, .offset = 0u, .size = 4u };
        VkSpecializationMapEntry map_c = { .constantID = 0u, .offset = 4u, .size = 4u };
        VkSpecializationInfo spec_a = { 1u, &map_a, sizeof(const_val), const_val };
        VkSpecializationInfo spec_b = { 1u, &map_b, sizeof(const_val), const_val };
        VkSpecializationInfo spec_c = { 1u, &map_c, sizeof(const_val), const_val };
        VkSpecializationInfo spec_bad = { 1u, NULL, sizeof(const_val), const_val };

        gm_so_stage_desc_t da = {
            .stage = GM_SO_STAGE_COMPUTE, .spirv_words = spv, .spirv_bytes = sizeof(spv),
            .entry_point = "main", .spec_info = &spec_a,
        };
        gm_so_stage_desc_t db = da; db.spec_info = &spec_b;
        gm_so_stage_desc_t dc = da; dc.spec_info = &spec_c;
        gm_so_stage_desc_t dbad = da; dbad.spec_info = &spec_bad;

        gm_so_key_t ka, kb, kc, kbad;
        assert(gm_so_compute_key(&da, &ka));
        assert(gm_so_compute_key(&db, &kb));
        assert(gm_so_compute_key(&dc, &kc));
        assert(!gm_so_compute_key(&dbad, &kbad));
        assert(memcmp(ka.key_sha256, kb.key_sha256, 32u) != 0);
        assert(memcmp(ka.key_sha256, kc.key_sha256, 32u) != 0);

        VkShaderEXT sha = VK_NULL_HANDLE, shb = VK_NULL_HANDLE;
        assert(gm_so_get_or_create_stage(&mgr, &da, &sha, NULL) == VK_SUCCESS);
        assert(gm_so_get_or_create_stage(&mgr, &db, &shb, NULL) == VK_SUCCESS);
        assert(sha != VK_NULL_HANDLE && shb != VK_NULL_HANDLE && sha != shb);
    }

    gm_so_mgr_destroy(&mgr);
    assert(mock_vk_live_count(&mv, 8u) == 0u);

    /* EDS3 complete dynamic-state table & bitmask dirty-tracking elision. */
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC200u;
    gm_eds3_state_t eds3;
    gm_eds3_reset(&eds3);
    assert(eds3.depth_clip_enable == VK_TRUE);

    /* 1. First flush emits all 9 EDS3 dynamic-state commands. */
    uint32_t n = gm_eds3_flush(&dev, cmd, &eds3);
    assert(n == 9u);
    assert(eds3.dirty_mask == 0u);
    assert(mv.eds3_polygon_mode_calls == 1u);
    assert(mv.eds3_depth_clamp_calls == 1u);
    assert(mv.eds3_depth_clip_calls == 1u);
    assert(mv.last_eds3_depth_clip_enable == VK_TRUE);
    assert(mv.eds3_blend_en_calls == 1u);
    assert(mv.eds3_blend_eq_calls == 1u);
    assert(mv.eds3_write_mask_calls == 1u);
    assert(mv.eds3_rast_samples_calls == 1u);
    assert(mv.eds3_sample_mask_calls == 1u);
    assert(mv.eds3_alpha_to_cov_calls == 1u);

    /* 2. Redundant setters with unchanged values keep dirty_mask == 0 -> 0 commands emitted! */
    gm_eds3_set_polygon_mode(&eds3, VK_POLYGON_MODE_FILL);
    gm_eds3_set_depth_clamp(&eds3, false);
    gm_eds3_set_depth_clip(&eds3, true);
    gm_eds3_set_color_blend_enable(&eds3, 0u, false);
    gm_eds3_set_color_write_mask(&eds3, 0u, 0xFu);
    gm_eds3_set_rasterization_samples(&eds3, VK_SAMPLE_COUNT_1_BIT);
    gm_eds3_set_sample_mask(&eds3, 0xFFFFFFFFu, 0xFFFFFFFFu);
    gm_eds3_set_alpha_to_coverage(&eds3, false);
    assert(eds3.dirty_mask == 0u);
    n = gm_eds3_flush(&dev, cmd, &eds3);
    assert(n == 0u);
    assert(eds3.cmds_elided == 9u);

    /* 3. Mutate ONLY polygon mode -> exactly 1 command emitted, 8 elided. */
    gm_eds3_set_polygon_mode(&eds3, VK_POLYGON_MODE_LINE);
    assert(eds3.dirty_mask == GM_EDS3_DIRTY_POLYGON_MODE);
    n = gm_eds3_flush(&dev, cmd, &eds3);
    assert(n == 1u && mv.eds3_polygon_mode_calls == 2u);
    assert(eds3.cmds_elided == 17u);

    /* 3b. Mutating ONLY depth clip emits exactly the clip command. */
    gm_eds3_set_depth_clip(&eds3, false);
    assert(eds3.dirty_mask == GM_EDS3_DIRTY_DEPTH_CLIP);
    n = gm_eds3_flush(&dev, cmd, &eds3);
    assert(n == 1u && mv.eds3_depth_clip_calls == 2u);
    assert(mv.last_eds3_depth_clip_enable == VK_FALSE);

    /* 4. Mutate rasterization samples -> emits samples + sample_mask (2 commands). */
    gm_eds3_set_rasterization_samples(&eds3, VK_SAMPLE_COUNT_4_BIT);
    n = gm_eds3_flush(&dev, cmd, &eds3);
    assert(n == 2u && mv.eds3_rast_samples_calls == 2u && mv.eds3_sample_mask_calls == 2u);

    /* 5. Mutate color attachment count -> dirties blend_en + blend_eq + write_mask (3 commands). */
    gm_eds3_set_color_attachment_count(&eds3, 2u);
    VkColorBlendEquationEXT eq = {
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
        .alphaBlendOp = VK_BLEND_OP_ADD,
    };
    gm_eds3_set_color_blend_enable(&eds3, 1u, true);
    gm_eds3_set_color_blend_equation(&eds3, 1u, &eq);
    n = gm_eds3_flush(&dev, cmd, &eds3);
    assert(n == 3u);
    assert(mv.eds3_blend_en_calls == 2u && mv.eds3_blend_eq_calls == 2u && mv.eds3_write_mask_calls == 2u);

    /* 6. Missing any EDS3 proc pointer fails closed without clearing dirty_mask. */
    PFN_vkCmdSetSampleMaskEXT saved_sm = dev.vk.cmd_set_sample_mask;
    dev.vk.cmd_set_sample_mask = NULL;
    assert(!gm_eds3_is_enabled(&dev));
    gm_eds3_set_polygon_mode(&eds3, VK_POLYGON_MODE_POINT);
    assert(eds3.dirty_mask == GM_EDS3_DIRTY_POLYGON_MODE);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 0u);
    assert(eds3.dirty_mask == GM_EDS3_DIRTY_POLYGON_MODE); /* MUST stay dirty! */
    dev.vk.cmd_set_sample_mask = saved_sm;
    assert(gm_eds3_is_enabled(&dev));
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 1u);
    assert(eds3.dirty_mask == 0u);

    /* Missing the dynamic clip proc disables EDS3 only when the dynamic clip feature is active. */
    PFN_vkCmdSetDepthClipEnableEXT saved_clip = dev.vk.cmd_set_depth_clip_enable;
    dev.vk.cmd_set_depth_clip_enable = NULL;
    assert(!gm_eds3_is_enabled(&dev));
    gm_eds3_set_depth_clip(&eds3, true);
    assert(eds3.dirty_mask == GM_EDS3_DIRTY_DEPTH_CLIP);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 0u);
    assert(eds3.dirty_mask == GM_EDS3_DIRTY_DEPTH_CLIP);
    dev.vk.cmd_set_depth_clip_enable = saved_clip;
    assert(gm_eds3_is_enabled(&dev));

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_eds3_depth_clip_absence_does_not_disable_eds3(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mv.omit_depth_clip_enable = true;
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.depth_clip_enable && !dev.feats.eds3_depth_clip_enable);
    assert(dev.feats.extended_dynamic_state3 && gm_eds3_is_enabled(&dev));

    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC370u;
    gm_eds3_state_t eds3;
    gm_eds3_reset(&eds3);
    assert(eds3.depth_clip_enable == VK_TRUE);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 8u);
    assert(eds3.dirty_mask == 0u);
    assert(mv.eds3_depth_clip_calls == 0u);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);

    mock_vk_init(&mv);
    mv.omit_eds3_depth_clip_enable = true;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.depth_clip_enable && !dev.feats.eds3_depth_clip_enable);
    assert(dev.feats.extended_dynamic_state3 && gm_eds3_is_enabled(&dev));
    gm_eds3_reset(&eds3);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 8u);
    assert(eds3.dirty_mask == 0u);
    assert(mv.eds3_depth_clip_calls == 0u);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_shader_object_kill_switch(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "0");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.shader_object);
    assert(!gm_so_is_enabled(&dev));
    assert(!gm_eds3_is_enabled(&dev));

    gm_so_mgr_t mgr;
    gm_so_mgr_init(&mgr, &dev);
    const uint32_t spv[4] = { 0x07230203u, 0x00010500u, 1u, 2u };
    gm_so_stage_desc_t d = {
        .stage = GM_SO_STAGE_VERTEX,
        .spirv_words = spv, .spirv_bytes = sizeof(spv),
    };
    VkShaderEXT sh = VK_NULL_HANDLE;
    assert(gm_so_get_or_create_stage(&mgr, &d, &sh, NULL) == VK_ERROR_FEATURE_NOT_PRESENT);
    assert(sh == VK_NULL_HANDLE);

    gm_eds3_state_t eds3;
    gm_eds3_reset(&eds3);
    assert(gm_eds3_flush(&dev, (VkCommandBuffer)(uintptr_t)0xC300u, &eds3) == 0u);
    assert(mv.eds3_polygon_mode_calls == 0u);

    gm_so_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));

    /* WindowServer MUST stay disabled even when GARNET_SHADER_OBJECT=1 is set. */
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "1");
    gm_vk_device_t ws;
    assert(gm_vk_device_open(&ws, &vk, &plat, true) == VK_SUCCESS);
    assert(!ws.feats.shader_object);
    assert(!ws.feats.extended_dynamic_state3);
    assert(!gm_so_is_enabled(&ws));
    assert(!gm_eds3_is_enabled(&ws));
    gm_vk_device_close(&ws);
    assert(mock_vk_assert_no_leaks(&mv));

    /* Missing EDS3 sample_locations_enable feature when VK_EXT_sample_locations is enabled fails closed. */
    mv.omit_eds3_sample_locations = true;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.sample_locations && !dev.feats.eds3_sample_locations_enable);
    assert(!gm_so_is_enabled(&dev));
    gm_vk_device_close(&dev);
    mv.omit_eds3_sample_locations = false;
    assert(mock_vk_assert_no_leaks(&mv));

    mock_vk_destroy(&mv);
}

static void test_shader_object_vertex_input_translation_and_emit(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* 1. Format translation spot checks & unsupported format fail-closed. */
    assert(gm_so_mtl_vertex_format_to_vk(30u) == VK_FORMAT_R32G32B32_SFLOAT);
    assert(gm_so_mtl_vertex_format_to_vk(9u)  == VK_FORMAT_R8G8B8A8_UNORM);
    assert(gm_so_mtl_vertex_format_to_vk(25u) == VK_FORMAT_R16G16_SFLOAT);
    assert(gm_so_mtl_vertex_format_to_vk(41u) == VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    assert(gm_so_mtl_vertex_format_to_vk(0u)  == VK_FORMAT_UNDEFINED);
    assert(gm_so_mtl_vertex_format_to_vk(99u) == VK_FORMAT_UNDEFINED);

    /* 2. Translate per-vertex + per-instance (rate=1) + dynamic stride -> emit vkCmdSetVertexInputEXT. */
    const garnet_vdiv_caps_t no_vdiv = { 0u, 0u, 1u };
    const gm_so_vtx_binding_in_t binds[2] = {
        { .binding = 0u, .buffer_index = 2u, .stride = 32u, .step_function = GARNET_VSTEP_PER_VERTEX, .step_rate = 1u, .dynamic_stride = false },
        { .binding = 1u, .buffer_index = 5u, .stride = GM_SO_STRIDE_DYNAMIC, .step_function = GARNET_VSTEP_PER_INSTANCE, .step_rate = 1u, .dynamic_stride = true },
    };
    const gm_so_vtx_attr_in_t attrs[3] = {
        { .location = 0u, .binding = 0u, .mtl_format = 30u, .vk_format = VK_FORMAT_UNDEFINED, .offset = 0u },
        { .location = 1u, .binding = 0u, .mtl_format = 9u,  .vk_format = VK_FORMAT_UNDEFINED, .offset = 12u },
        { .location = 2u, .binding = 1u, .mtl_format = 0u,  .vk_format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 0u },
    };
    gm_so_vertex_input_t vi;
    assert(gm_so_translate_vertex_input(&dev, binds, 2u, attrs, 3u, &no_vdiv, &vi));
    assert(vi.binding_count == 2u && vi.attr_count == 3u && vi.has_dynamic_stride);
    assert(vi.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX && vi.bindings[0].divisor == 1u);
    assert(vi.bindings[1].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE && vi.bindings[1].divisor == 1u);

    VkViewport vp = { 0.0f, 0.0f, 1280.0f, 720.0f, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { 1280u, 720u } };
    uint32_t runtime_strides[31] = { 0 };
    runtime_strides[5] = 64u;
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC350u;
    assert(gm_so_cmd_emit_mandatory_state_ex(&dev, cmd, 1u, &vp, 1u, &sc,
                                             false, false, VK_SAMPLE_COUNT_1_BIT, 0xFFFFFFFFu,
                                             false, false, &vi, runtime_strides, 31u));
    assert(mv.so_vertex_input_calls == 1u);
    assert(mv.so_depth_bounds_test_enable_calls == 1u && mv.last_so_depth_bounds_test_enable == VK_FALSE);
    assert(mv.so_line_width_calls == 1u && mv.last_so_line_width == 1.0f);
    assert(mv.so_sample_locations_enable_calls == 1u && mv.last_so_sample_locations_enable == VK_FALSE);
    assert(mv.last_so_vtx_binding_count == 2u && mv.last_so_vtx_attr_count == 3u);
    assert(mv.last_so_vtx_bindings[0].stride == 32u);
    assert(mv.last_so_vtx_bindings[1].stride == 64u);
    assert(mv.last_so_vtx_attrs[0].format == VK_FORMAT_R32G32B32_SFLOAT);
    assert(mv.last_so_vtx_attrs[1].format == VK_FORMAT_R8G8B8A8_UNORM && mv.last_so_vtx_attrs[1].offset == 12u);
    assert(mv.last_so_vtx_attrs[2].format == VK_FORMAT_R32G32B32A32_SFLOAT && mv.last_so_vtx_attrs[2].binding == 1u);

    /* 3. Divisor != 1 / CONSTANT fail closed without vdiv_caps, succeed with vdiv_caps. */
    gm_so_vtx_binding_in_t div_bind = {
        .binding = 0u, .buffer_index = 0u, .stride = 16u,
        .step_function = GARNET_VSTEP_PER_INSTANCE, .step_rate = 4u, .dynamic_stride = false,
    };
    const gm_so_vtx_attr_in_t single_attr = {
        .location = 0u, .binding = 0u, .mtl_format = 31u, .vk_format = VK_FORMAT_UNDEFINED, .offset = 0u,
    };
    assert(!gm_so_translate_vertex_input(&dev, &div_bind, 1u, &single_attr, 1u, &no_vdiv, &vi));
    const garnet_vdiv_caps_t full_vdiv = { 1u, 1u, 65535u };
    assert(gm_so_translate_vertex_input(&dev, &div_bind, 1u, &single_attr, 1u, &full_vdiv, &vi));
    assert(vi.bindings[0].divisor == 4u);

    gm_so_vtx_binding_in_t const_bind = div_bind;
    const_bind.step_function = GARNET_VSTEP_CONSTANT;
    const_bind.step_rate = 0u;
    assert(!gm_so_translate_vertex_input(&dev, &const_bind, 1u, &single_attr, 1u, &no_vdiv, &vi));
    assert(gm_so_translate_vertex_input(&dev, &const_bind, 1u, &single_attr, 1u, &full_vdiv, &vi));
    assert(vi.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE && vi.bindings[0].divisor == 0u);

    /* 4. Unsupported step function (PerPatch=3), unsupported format, duplicate binding/location, dangling binding -> fail closed. */
    gm_so_vtx_binding_in_t patch_bind = div_bind;
    patch_bind.step_function = 3u;
    assert(!gm_so_translate_vertex_input(&dev, &patch_bind, 1u, &single_attr, 1u, &full_vdiv, &vi));

    gm_so_vtx_attr_in_t bad_fmt = single_attr;
    bad_fmt.mtl_format = 999u;
    assert(!gm_so_translate_vertex_input(&dev, &div_bind, 1u, &bad_fmt, 1u, &full_vdiv, &vi));

    gm_so_vtx_attr_in_t dangling = single_attr;
    dangling.binding = 7u;
    assert(!gm_so_translate_vertex_input(&dev, &div_bind, 1u, &dangling, 1u, &full_vdiv, &vi));

    gm_so_vtx_binding_in_t dup_binds[2] = { binds[0], binds[0] };
    assert(!gm_so_translate_vertex_input(&dev, dup_binds, 2u, &single_attr, 1u, &no_vdiv, &vi));

    gm_so_vtx_attr_in_t dup_attrs[2] = { single_attr, single_attr };
    assert(!gm_so_translate_vertex_input(&dev, &div_bind, 1u, dup_attrs, 2u, &full_vdiv, &vi));

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_shader_object_cached_posix_env_vs_mock(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_so_is_enabled(&dev) && gm_eds3_is_enabled(&dev));

    /* Mock getenv_fn continues to honor dynamic kill-switch toggling in unit tests. */
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "0");
    assert(!gm_so_is_enabled(&dev) && !gm_eds3_is_enabled(&dev));
    mock_vk_set_env(&mv, "GARNET_SHADER_OBJECT", "1");
    assert(gm_so_is_enabled(&dev) && gm_eds3_is_enabled(&dev));

    /* Real POSIX getenv path (plat.getenv_fn == NULL, as set by gm_platform_posix_default())
     * caches GARNET_SHADER_OBJECT once via pthread_once so per-draw calls skip getenv(). */
    unsetenv("GARNET_SHADER_OBJECT");
    dev.plat.getenv_fn = NULL;
    assert(gm_so_is_enabled(&dev) && gm_eds3_is_enabled(&dev));
    setenv("GARNET_SHADER_OBJECT", "0", 1);
    assert(gm_so_is_enabled(&dev) && gm_eds3_is_enabled(&dev));
    unsetenv("GARNET_SHADER_OBJECT");
    dev.plat.getenv_fn = plat.getenv_fn;

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_eds3_mrt_shrink_and_variant_resync(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_eds3_is_enabled(&dev));

    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC360u;
    gm_eds3_state_t eds3;
    gm_eds3_reset(&eds3);

    /* 1. Bind a 2-attachment MRT PSO (att 0 writeMask=0, att 1 writeMask=RG with blend). */
    VkPipelineColorBlendAttachmentState mrt2[2] = {
        {
            .blendEnable = VK_FALSE,
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ZERO,
            .colorBlendOp = VK_BLEND_OP_ADD,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
            .alphaBlendOp = VK_BLEND_OP_ADD,
            .colorWriteMask = 0u,
        },
        {
            .blendEnable = VK_TRUE,
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .colorBlendOp = VK_BLEND_OP_MAX,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .alphaBlendOp = VK_BLEND_OP_MAX,
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT,
        },
    };
    gm_eds3_sync_from_pipeline(&eds3, 2u, 2u, mrt2, VK_SAMPLE_COUNT_1_BIT, 0xFFFFFFFFu, false);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 9u);
    assert(eds3.color_attachment_count == 2u);
    assert(eds3.color_write_mask[0] == 0u);
    assert(eds3.color_write_mask[1] == (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT));
    assert(eds3.color_blend_enable[1] == VK_TRUE);

    /* 2. Switch to a 1-attachment PSO inside the same 2-attachment MRT pass: att 1 must be
     * explicitly cleared to blendEnable=FALSE and writeMask=0 instead of staying stale. */
    VkPipelineColorBlendAttachmentState single1[1] = {
        {
            .blendEnable = VK_TRUE,
            .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            .colorBlendOp = VK_BLEND_OP_ADD,
            .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
            .alphaBlendOp = VK_BLEND_OP_ADD,
            .colorWriteMask = 0xFu,
        },
    };
    gm_eds3_sync_from_pipeline(&eds3, 2u, 1u, single1, VK_SAMPLE_COUNT_1_BIT, 0xFFFFFFFFu, false);
    assert(eds3.color_attachment_count == 2u);
    assert(eds3.color_blend_enable[0] == VK_TRUE && eds3.color_write_mask[0] == 0xFu);
    assert(eds3.color_blend_enable[1] == VK_FALSE && eds3.color_write_mask[1] == 0u);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 3u);
    assert(mv.eds3_blend_en_calls == 2u && mv.eds3_blend_eq_calls == 2u && mv.eds3_write_mask_calls == 2u);

    /* 3. Simulate a v5 runtime variant swap or PM4 reset + re-sync: all dirty EDS3 state
     * (including polygon mode, depth clamp, and new PSO blend/sample mask) re-emits cleanly. */
    gm_eds3_reset(&eds3);
    gm_eds3_set_polygon_mode(&eds3, VK_POLYGON_MODE_LINE);
    gm_eds3_set_depth_clamp(&eds3, true);
    gm_eds3_sync_from_pipeline(&eds3, 2u, 2u, mrt2, VK_SAMPLE_COUNT_4_BIT, 0xAu, true);
    assert(gm_eds3_flush(&dev, cmd, &eds3) == 9u);
    assert(eds3.polygon_mode == VK_POLYGON_MODE_LINE && eds3.depth_clamp_enable == VK_TRUE);
    assert(eds3.rasterization_samples == VK_SAMPLE_COUNT_4_BIT);
    assert(eds3.sample_mask[0] == 0xAu && eds3.alpha_to_coverage_enable == VK_TRUE);
    assert(eds3.color_write_mask[0] == 0u && eds3.color_write_mask[1] == 0x3u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_per_stage_lifecycle_and_binary_cache();
    test_lru_eviction_and_eds3_dirty_tracking();
    test_shader_object_kill_switch();
    test_shader_object_vertex_input_translation_and_emit();
    test_shader_object_cached_posix_env_vs_mock();
    test_eds3_mrt_shrink_and_variant_resync();
    test_eds3_depth_clip_absence_does_not_disable_eds3();
    puts("PASS test-core-shader-object");
    return 0;
}
