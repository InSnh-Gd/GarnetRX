/*
 * test-core-desc-buffer.c - ASan+UBSan host unit tests for gm_desc_buffer.{h,c}:
 * VK_EXT_descriptor_buffer GPU-VA ring allocator, vkGetDescriptorEXT direct writes,
 * alignment enforcement, wraparound protection against overwriting live GPU frames,
 * automatic fallback to legacy Set-0/Set-1 on kill-switch / missing ext / OOM / ring full.
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_desc_buffer.h"

typedef struct {
    PFN_vkAllocateMemory orig;
    uint32_t             types[16];
    uint32_t             count;
    uint32_t             fail_from_index; /* 1-based allocateMemory call index; 0 = no failure */
} db_alloc_trace_t;

static db_alloc_trace_t g_db_alloc_trace;

static VKAPI_ATTR VkResult VKAPI_CALL db_traced_alloc_mem(VkDevice dev,
                                                          const VkMemoryAllocateInfo *ai,
                                                          const VkAllocationCallbacks *ac,
                                                          VkDeviceMemory *out) {
    if (g_db_alloc_trace.count < 16u) {
        g_db_alloc_trace.types[g_db_alloc_trace.count] = ai->memoryTypeIndex;
    }
    g_db_alloc_trace.count++;
    if (g_db_alloc_trace.fail_from_index != 0u &&
        g_db_alloc_trace.count >= g_db_alloc_trace.fail_from_index) {
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return g_db_alloc_trace.orig(dev, ai, ac, out);
}

static void test_desc_buffer_alloc_write_and_bind(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    /* Default-ON for non-WS without setting GARNET_DESC_BUFFER=1. */
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_db_is_enabled(&dev));

    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
    assert(mgr.mode == GM_DB_MODE_DESCRIPTOR_BUFFER);
    assert(mgr.res_ring.capacity == 4096u);
    assert(mgr.smp_ring.capacity == 1024u);
    assert(mgr.res_ring.offset_alignment == 64u);
    assert(gm_db_descriptor_size(&mgr, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) == 16u);
    assert(gm_db_descriptor_size(&mgr, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) == 32u);
    assert(gm_db_descriptor_size(&mgr, VK_DESCRIPTOR_TYPE_SAMPLER) == 16u);

    /* Unaligned size request (80 bytes) aligns up to 128 bytes (2 * 64). */
    gm_db_slice_t rslice, sslice;
    assert(gm_db_alloc_resource_slice(&mgr, 80u, &rslice));
    assert(rslice.offset == 0u && rslice.size == 128u);
    assert((rslice.offset % 64u) == 0u);
    assert(rslice.gpu_va == mgr.res_ring.gpu_va);

    assert(gm_db_alloc_sampler_slice(&mgr, 16u, &sslice));
    assert(sslice.offset == 0u && sslice.size == 64u);
    assert(sslice.is_sampler);

    /* Direct raw descriptor writes via vkGetDescriptorEXT straight into mapped memory. */
    const VkDeviceAddress buf_va = UINT64_C(0x200001000);
    assert(gm_db_write_buffer_desc(&mgr, &rslice, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   buf_va, 4096u, VK_FORMAT_UNDEFINED));
    assert(gm_db_write_image_desc(&mgr, &rslice, 32u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                  (VkImageView)(uintptr_t)0x7777u,
                                  VK_IMAGE_LAYOUT_GENERAL, VK_NULL_HANDLE));
    assert(gm_db_write_sampler_desc(&mgr, &sslice, 0u, (VkSampler)(uintptr_t)0x8888u));
    assert(mv.get_desc_calls == 3u);

    /* Verify raw descriptor payload landed directly in mapped ring memory. */
    assert(rslice.cpu_ptr[0] == (uint8_t)VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    assert(rslice.cpu_ptr[1] == 0xD8u);
    VkDeviceAddress stored_va = 0u;
    memcpy(&stored_va, rslice.cpu_ptr + 4u, 8u);
    assert(stored_va == buf_va);
    assert(rslice.cpu_ptr[32] == (uint8_t)VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    assert(sslice.cpu_ptr[0] == (uint8_t)VK_DESCRIPTOR_TYPE_SAMPLER);

    /* Bounds checks and ring-type safety checks. */
    assert(!gm_db_write_buffer_desc(&mgr, &rslice, 120u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                    buf_va, 4096u, VK_FORMAT_UNDEFINED)); /* OOB: 120+16 > 128 */
    assert(!gm_db_write_buffer_desc(&mgr, &sslice, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                    buf_va, 4096u, VK_FORMAT_UNDEFINED)); /* wrong ring */
    assert(!gm_db_write_sampler_desc(&mgr, &rslice, 0u, (VkSampler)(uintptr_t)0x8888u)); /* wrong ring */

    /* Bind rings & set descriptor buffer offsets. */
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC400u;
    VkPipelineLayout layout = (VkPipelineLayout)(uintptr_t)0x5100u;
    assert(gm_db_cmd_bind_rings(&mgr, cmd));
    assert(mv.bind_desc_buf_calls == 1u);
    assert(mv.last_desc_buf_addrs[0] == mgr.res_ring.gpu_va);
    assert(mv.last_desc_buf_addrs[1] == mgr.smp_ring.gpu_va);

    const uint32_t indices[2] = { 0u, 1u };
    const VkDeviceSize offsets[2] = { rslice.offset, sslice.offset };
    assert(gm_db_cmd_set_offsets(&mgr, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 layout, 0u, 2u, indices, offsets));
    assert(mv.set_desc_offset_calls == 1u && mv.last_desc_set_count == 2u);

    /* Reject unaligned or out-of-range offsets. */
    const VkDeviceSize bad_offsets[2] = { 16u, 0u };
    assert(!gm_db_cmd_set_offsets(&mgr, cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                  layout, 0u, 2u, indices, bad_offsets));

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_ring_wraparound_protection_and_stress(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Small 512-byte resource ring (8 x 64-byte aligned slots) to test exact wraparound. */
    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 512u, 256u) == VK_SUCCESS);
    assert(mgr.res_ring.capacity == 512u);

    /* Frame 1 consumes 384 bytes [0..384). */
    gm_db_slice_t s1;
    assert(gm_db_alloc_resource_slice(&mgr, 384u, &s1));
    assert(s1.offset == 0u && s1.size == 384u);
    assert(gm_db_select_draw_path(&mgr, true) == GM_DB_MODE_DESCRIPTOR_BUFFER);
    assert(gm_db_end_frame(&mgr, 1u));

    /* Frame 2 requests 256 bytes: only 128 bytes left at tail, and [0..384) is still live!
     * MUST fail wraparound safely and route draw to GM_DB_MODE_LEGACY_FALLBACK! */
    gm_db_slice_t s2;
    assert(!gm_db_alloc_resource_slice(&mgr, 256u, &s2));
    assert(mgr.res_ring.overflow_fallbacks == 1u);
    assert(mgr.res_ring.wrap_count == 0u);
    assert(gm_db_select_draw_path(&mgr, false) == GM_DB_MODE_LEGACY_FALLBACK);
    assert(mgr.legacy_fallback_draws == 1u);

    /* Reclaim Frame 1 -> Frame 2 can now wrap cleanly to offset 0! */
    gm_db_reclaim(&mgr, 1u);
    assert(mgr.res_ring.in_use == 0u && mgr.res_ring.tail == 384u && mgr.res_ring.head == 384u);
    assert(gm_db_alloc_resource_slice(&mgr, 256u, &s2));
    assert(s2.offset == 0u && s2.size == 256u);
    assert(mgr.res_ring.wrap_count == 1u);
    assert(gm_db_end_frame(&mgr, 2u));
    gm_db_reclaim(&mgr, 2u);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.head == mgr.res_ring.tail);

    /* 500-frame pipelined ring stress (2 frames in flight at all times). */
    for (uint64_t frame = 3u; frame <= 502u; ++frame) {
        if (frame >= 5u) gm_db_reclaim(&mgr, frame - 2u);
        gm_db_slice_t sl;
        assert(gm_db_alloc_resource_slice(&mgr, 192u, &sl));
        assert((sl.offset % 64u) == 0u);
        assert(sl.offset + sl.size <= mgr.res_ring.capacity);
        assert(gm_db_write_buffer_desc(&mgr, &sl, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                       UINT64_C(0x300000000) + frame * 64u, 256u,
                                       VK_FORMAT_UNDEFINED));
        assert(gm_db_end_frame(&mgr, frame));
        /* Verify ring cursor invariant: head == (tail + in_use) % capacity. */
        assert(mgr.res_ring.head == (mgr.res_ring.tail + mgr.res_ring.in_use) % mgr.res_ring.capacity);
        assert(mgr.res_ring.in_use <= mgr.res_ring.capacity);
    }
    gm_db_reclaim(&mgr, 502u);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.wrap_count > 100u);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_automatic_legacy_fallbacks(void) {
    /* 1. GARNET_DESC_BUFFER=0 kill-switch forces legacy Set-0/Set-1 fallback. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "0");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(!dev.feats.descriptor_buffer);
        assert(!gm_db_is_enabled(&dev));

        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        gm_db_slice_t sl;
        assert(!gm_db_alloc_resource_slice(&mgr, 64u, &sl));
        assert(gm_db_select_draw_path(&mgr, true) == GM_DB_MODE_LEGACY_FALLBACK);
        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 2. Hardware missing VK_EXT_descriptor_buffer fails closed to legacy fallback. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mv.enable_all_v14_features = false;
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(!gm_db_is_enabled(&dev));
        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 3. OOM during 2nd ring (sampler ring) cleans up 1st ring with ZERO handle leaks! */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        g_db_alloc_trace.orig = vk.allocate_memory;
        g_db_alloc_trace.count = 0u;
        g_db_alloc_trace.fail_from_index = 2u; /* 1st alloc (res_ring) succeeds; 2nd (smp_ring) + GTT retry OOM */
        dev.vk.allocate_memory = db_traced_alloc_mem;
        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        assert(g_db_alloc_trace.count == 3u); /* res_ring VRAM, smp_ring VRAM, smp_ring GTT retry */
        assert(mgr.res_ring.buffer == VK_NULL_HANDLE && mgr.smp_ring.buffer == VK_NULL_HANDLE);
        g_db_alloc_trace.fail_from_index = 0u;
        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }
}

static void test_smp_ring_classification_combined_and_addr32_hi(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 8192u, 2048u) == VK_SUCCESS);
    assert(mgr.smp_ring_allows_resources);

    /* Classify resource-only, sampler-only, combined, and unsupported sets. */
    const uint32_t res_types[2] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE };
    const uint32_t smp_types[1] = { VK_DESCRIPTOR_TYPE_SAMPLER };
    const uint32_t mix_types[3] = {
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        VK_DESCRIPTOR_TYPE_SAMPLER,
    };
    const uint32_t cis_types[1] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER };
    const uint32_t as_types[2]  = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR };
    const uint32_t txl_types[2] = { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER };

    assert(gm_db_classify_set_types(&mgr, res_types, 2u, false) == GM_DB_SET_RESOURCE_ONLY);
    assert(gm_db_classify_set_types(&mgr, smp_types, 1u, false) == GM_DB_SET_SAMPLER_ONLY);
    assert(gm_db_classify_set_types(&mgr, mix_types, 3u, false) == GM_DB_SET_COMBINED);
    assert(gm_db_classify_set_types(&mgr, cis_types, 1u, false) == GM_DB_SET_COMBINED);
    assert(gm_db_classify_set_types(&mgr, res_types, 2u, true)  == GM_DB_SET_NONE);
    assert(gm_db_classify_set_types(&mgr, as_types,  2u, false) == GM_DB_SET_NONE);
    assert(gm_db_classify_set_types(&mgr, txl_types, 2u, false) == GM_DB_SET_RESOURCE_ONLY);

    /* Uniform and storage texel buffers emit descriptors directly via vkGetDescriptorEXT. */
    gm_db_slice_t txl_slice;
    assert(gm_db_alloc_resource_slice(&mgr, 64u, &txl_slice));
    assert(gm_db_write_buffer_desc(&mgr, &txl_slice, 0u, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                   UINT64_C(0x100040000), 256u, VK_FORMAT_R32G32B32A32_SFLOAT));
    assert(gm_db_write_buffer_desc(&mgr, &txl_slice, 16u, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
                                   UINT64_C(0x100050000), 512u, VK_FORMAT_R32G32B32A32_SFLOAT));
    assert(txl_slice.cpu_ptr[0] == (uint8_t)VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);
    assert(txl_slice.cpu_ptr[16] == (uint8_t)VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);

    /* Combined slice in smp_ring (index 1) supports buffers, images, samplers, and combined image-samplers. */
    gm_db_slice_t cslice;
    assert(gm_db_alloc_combined_slice(&mgr, 192u, &cslice));
    assert(cslice.is_sampler && cslice.allows_resources);
    assert(cslice.gpu_va == mgr.smp_ring.gpu_va);

    assert(gm_db_write_buffer_desc(&mgr, &cslice, 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                   UINT64_C(0x100020000), 1024u, VK_FORMAT_UNDEFINED));
    assert(gm_db_write_image_desc(&mgr, &cslice, 32u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                  (VkImageView)(uintptr_t)0x5555u,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_NULL_HANDLE));
    assert(gm_db_write_sampler_desc(&mgr, &cslice, 64u, (VkSampler)(uintptr_t)0x6666u));
    assert(gm_db_write_image_desc(&mgr, &cslice, 96u, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                  (VkImageView)(uintptr_t)0x5555u,
                                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  (VkSampler)(uintptr_t)0x6666u));
    assert(cslice.cpu_ptr[96] == (uint8_t)VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);

    /* Bind rings must advertise RESOURCE + SAMPLER usage on index 1 when combined sets are allowed. */
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC410u;
    assert(gm_db_cmd_bind_rings(&mgr, cmd));
    assert((mv.last_desc_buf_usages[0] & VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT) != 0u);
    assert((mv.last_desc_buf_usages[1] & VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT) != 0u);
    assert((mv.last_desc_buf_usages[1] & VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT) != 0u);

    /* PM4 address32_hi guard: match succeeds, mismatch and 4 GiB boundary crossing fail closed. */
    const uint32_t hi = (uint32_t)(cslice.gpu_va >> 32);
    assert(gm_db_slice_va_matches_hi(&cslice, hi));
    assert(!gm_db_slice_va_matches_hi(&cslice, hi ^ 1u));
    gm_db_slice_t wrap = cslice;
    wrap.gpu_va = ((uint64_t)hi << 32) | 0xFFFFFFC0ull;
    wrap.size = 128u;
    assert(!gm_db_slice_va_matches_hi(&wrap, hi));

    /* End-frame coalescing beyond GM_DB_MAX_FRAMES_IN_FLIGHT must not leak frame_bytes_accum. */
    for (uint32_t f = 1u; f <= GM_DB_MAX_FRAMES_IN_FLIGHT + 4u; ++f) {
        gm_db_slice_t extra;
        assert(gm_db_alloc_resource_slice(&mgr, 64u, &extra));
        assert(gm_db_end_frame(&mgr, 100ull + f));
    }
    gm_db_reclaim(&mgr, 200ull);
    assert(mgr.res_ring.in_use == 0u && mgr.res_ring.mark_count == 0u && mgr.res_ring.frame_bytes_accum == 0u);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_multicb_concurrent_recording_pin_safety(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* WindowServer MUST stay disabled even if GARNET_DESC_BUFFER=1 is set. */
    {
        mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
        gm_vk_device_t ws;
        assert(gm_vk_device_open(&ws, &vk, &plat, true) == VK_SUCCESS);
        assert(!gm_db_is_enabled(&ws));
        gm_desc_buf_mgr_t wmgr;
        assert(gm_db_mgr_init(&wmgr, &ws, 512u, 256u) == VK_SUCCESS);
        assert(wmgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        assert(gm_db_begin_recording(&wmgr) == 0ull);
        gm_db_mgr_destroy(&wmgr);
        gm_vk_device_close(&ws);
        assert(mock_vk_assert_no_leaks(&mv));
    }

    mock_vk_destroy(&mv);
    mock_vk_init(&mv);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_db_is_enabled(&dev));

    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 512u, 256u) == VK_SUCCESS);

    /* 1. Out-of-order commit & early reclaim hazard:
     * CB1 begins & allocates [0..256), stays unsubmitted while CB2 allocates [256..512),
     * commits serial=1, and retires on GPU. Ring MUST NOT reclaim CB1's [0..256)! */
    uint64_t cb1 = gm_db_begin_recording(&mgr);
    assert(cb1 != 0ull);
    gm_db_slice_t s_cb1;
    assert(gm_db_alloc_resource_slice(&mgr, 256u, &s_cb1));
    assert(s_cb1.offset == 0u && s_cb1.size == 256u);
    memset(s_cb1.cpu_ptr, 0xA1, 256u);

    uint64_t cb2 = gm_db_begin_recording(&mgr);
    assert(cb2 != 0ull && cb2 != cb1);
    gm_db_slice_t s_cb2;
    assert(gm_db_alloc_resource_slice(&mgr, 256u, &s_cb2));
    assert(s_cb2.offset == 256u && s_cb2.size == 256u);
    assert(gm_db_commit_recording(&mgr, cb2, 1ull));

    /* CB2 retires on GPU while CB1 is still recording: reclaim MUST stall at CB1's pin! */
    gm_db_reclaim(&mgr, 1ull);
    assert(mgr.res_ring.in_use == 512u);
    assert(mgr.res_ring.recorder_pin_stalls >= 1u);

    /* CB3 attempting to allocate on the full ring MUST fail closed to legacy fallback
     * rather than overwriting CB1's unsubmitted descriptor bytes! */
    gm_db_slice_t s_cb3;
    assert(!gm_db_alloc_resource_slice(&mgr, 64u, &s_cb3));
    assert(gm_db_select_draw_path(&mgr, false) == GM_DB_MODE_LEGACY_FALLBACK);
    for (size_t i = 0u; i < 256u; ++i) assert(s_cb1.cpu_ptr[i] == 0xA1u);

    /* Now CB1 commits with serial=2: serial=1 reclaim STILL must NOT free CB1's slice! */
    assert(gm_db_commit_recording(&mgr, cb1, 2ull));
    gm_db_reclaim(&mgr, 1ull);
    assert(mgr.res_ring.in_use == 512u);
    assert(!gm_db_alloc_resource_slice(&mgr, 64u, &s_cb3));

    /* Once GPU retires serial=2, all 512B reclaim cleanly and CB3 succeeds! */
    gm_db_reclaim(&mgr, 2ull);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.head == mgr.res_ring.tail);
    assert(gm_db_alloc_resource_slice(&mgr, 64u, &s_cb3));
    assert(gm_db_end_frame(&mgr, 3ull));
    gm_db_reclaim(&mgr, 3ull);
    assert(mgr.res_ring.in_use == 0u);

    /* 2. Aborted recorder with concurrent in-flight CB must not leak or prematurely free. */
    uint64_t ab1 = gm_db_begin_recording(&mgr);
    gm_db_slice_t a1, a2, a3;
    assert(gm_db_alloc_resource_slice(&mgr, 128u, &a1));
    uint64_t ab2 = gm_db_begin_recording(&mgr);
    assert(gm_db_alloc_resource_slice(&mgr, 128u, &a2));
    assert(gm_db_commit_recording(&mgr, ab2, 10ull));
    assert(gm_db_alloc_resource_slice(&mgr, 128u, &a3));
    gm_db_abort_recording(&mgr, ab1);
    assert(mgr.res_ring.in_use == 384u);
    gm_db_reclaim(&mgr, 10ull);
    assert(mgr.res_ring.in_use == 0u && mgr.res_ring.mark_count == 0u);

    /* Immediate reclaim on abort when no GPU marks are in flight. */
    uint64_t solo = gm_db_begin_recording(&mgr);
    assert(gm_db_alloc_resource_slice(&mgr, 128u, &a1));
    assert(mgr.res_ring.in_use == 128u);
    gm_db_abort_recording(&mgr, solo);
    assert(mgr.res_ring.in_use == 0u);

    /* 3. Overflow > GM_DB_MAX_ACTIVE_RECORDERS (70 concurrent CBs) preserves pin safety & full reclaim. */
    uint64_t toks[GM_DB_MAX_ACTIVE_RECORDERS + 6u];
    const uint32_t ntoks = GM_DB_MAX_ACTIVE_RECORDERS + 6u;
    for (uint32_t i = 0u; i < ntoks; ++i) {
        toks[i] = gm_db_begin_recording(&mgr);
        assert(toks[i] != 0ull);
    }
    assert(mgr.active_recorder_count == GM_DB_MAX_ACTIVE_RECORDERS);
    assert(mgr.overflow_recorder_count == 6u);
    assert(gm_db_alloc_resource_slice(&mgr, 192u, &a1));
    assert(gm_db_commit_recording(&mgr, toks[0], 20ull));
    gm_db_reclaim(&mgr, 20ull);
    assert(mgr.res_ring.in_use == 192u); /* Still pinned by remaining recorders including overflow */
    for (uint32_t i = 1u; i < ntoks; ++i) {
        gm_db_abort_recording(&mgr, toks[i]);
    }
    assert(mgr.active_recorder_count == 0u && mgr.overflow_recorder_count == 0u);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.head == (mgr.res_ring.tail + mgr.res_ring.in_use) % mgr.res_ring.capacity);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_pipelined_multiframe_metal4_commit_reclaim(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Small 1024B ring: triple-buffered pipelined Metal 4 frames (each allocating 256B)
     * MUST commit serials on publish and reclaim on GPU retirement without exhausting ring
     * even though Frame N+1 and N+2 begin recording before Frame N retires! */
    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 1024u, 512u) == VK_SUCCESS);
    assert(mgr.mode == GM_DB_MODE_DESCRIPTOR_BUFFER);

    uint64_t pending_ser[3] = { 0ull, 0ull, 0ull };
    uint32_t inflight = 0u;
    uint64_t next_ser = 1ull;

    for (uint32_t frame = 0u; frame < 48u; ++frame) {
        /* If 2 frames already in-flight, retire oldest only AFTER Frame N begins recording
         * (simulates double/triple-buffered Metal 4 where another recorder is ALWAYS active). */
        uint64_t tok = gm_db_begin_recording(&mgr);
        assert(tok != 0ull);

        if (inflight == 2u) {
            gm_db_reclaim(&mgr, pending_ser[0]);
            pending_ser[0] = pending_ser[1];
            inflight = 1u;
        }

        gm_db_slice_t sl;
        assert(gm_db_alloc_resource_slice(&mgr, 256u, &sl));
        memset(sl.cpu_ptr, (int)(frame & 0xFFu), 256u);

        uint64_t ser = next_ser++;
        assert(gm_db_commit_recording(&mgr, tok, ser));
        pending_ser[inflight++] = ser;
    }

    for (uint32_t i = 0u; i < inflight; ++i) {
        gm_db_reclaim(&mgr, pending_ser[i]);
    }
    assert(mgr.active_recorder_count == 0u);
    assert(mgr.res_ring.in_use == 0u);
    assert(mgr.res_ring.mark_count == 0u);
    assert(mgr.res_ring.total_allocated == 48ull * 256ull);
    assert(mgr.res_ring.total_reclaimed == 48ull * 256ull);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_default_smp_ring_sizing_and_clamp(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 0u, 0u) == VK_SUCCESS);
    assert(GM_DB_DEFAULT_SMP_RING_BYTES >= (4u * 1024u * 1024u));
    const VkDeviceSize want_smp =
        (dev.desc_buf_props.maxSamplerDescriptorBufferRange > 0u &&
         dev.desc_buf_props.maxSamplerDescriptorBufferRange < GM_DB_DEFAULT_SMP_RING_BYTES)
            ? dev.desc_buf_props.maxSamplerDescriptorBufferRange
            : GM_DB_DEFAULT_SMP_RING_BYTES;
    assert(mgr.smp_ring.capacity <= want_smp && mgr.smp_ring.capacity > 0u);
    assert(mgr.res_ring.capacity == GM_DB_DEFAULT_RES_RING_BYTES);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_desc_buffer_small_bar_prefers_gtt(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mv.bar0_bytes = 256ull << 20; /* 256 MiB BAR0 vs 16 GiB VRAM -> Small-BAR */
    mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    g_db_alloc_trace.orig = vk.allocate_memory;
    g_db_alloc_trace.count = 0u;
    g_db_alloc_trace.fail_from_index = 0u;
    vk.allocate_memory = db_traced_alloc_mem;

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.bar.full_bar);
    assert(gm_db_is_enabled(&dev));

    g_db_alloc_trace.count = 0u;
    gm_desc_buf_mgr_t mgr;
    assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
    assert(mgr.mode == GM_DB_MODE_DESCRIPTOR_BUFFER);
    assert(g_db_alloc_trace.count == 2u);
    /* Both rings must come from a HOST_VISIBLE|HOST_COHERENT non-DEVICE_LOCAL
     * (GTT) memory type, never visible VRAM. */
    for (uint32_t i = 0u; i < g_db_alloc_trace.count; ++i) {
        const uint32_t idx = g_db_alloc_trace.types[i];
        assert(idx < dev.mem_props.memoryTypeCount);
        const VkMemoryPropertyFlags f = dev.mem_props.memoryTypes[idx].propertyFlags;
        assert((f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
               (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT));
        assert((f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0u);
    }
    assert(g_db_alloc_trace.types[0] == 2u && g_db_alloc_trace.types[1] == 2u);

    gm_db_mgr_destroy(&mgr);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_desc_buffer_full_bar_vram_oom_falls_back_to_gtt(void) {
    /* 1. Full-BAR: first VRAM allocation OOMs once -> retry on GTT succeeds cleanly. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv); /* bar0 16 GiB == VRAM 16 GiB -> Full-BAR */
        mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);
        g_db_alloc_trace.orig = vk.allocate_memory;
        g_db_alloc_trace.count = 0u;
        g_db_alloc_trace.fail_from_index = 0u;
        vk.allocate_memory = db_traced_alloc_mem;

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(dev.bar.full_bar);
        assert(gm_db_is_enabled(&dev));

        g_db_alloc_trace.count = 0u;
        mv.inject_oom_countdown = 1; /* Fail the 1st allocateMemory (res_ring VRAM) once. */
        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_DESCRIPTOR_BUFFER);
        /* [0] res_ring VRAM attempt (OOM), [1] res_ring GTT retry, [2] smp_ring VRAM. */
        assert(g_db_alloc_trace.count == 3u);
        assert(g_db_alloc_trace.types[0] == 1u); /* DEVICE_LOCAL|HOST_VISIBLE */
        assert(g_db_alloc_trace.types[1] == 2u); /* GTT non-DEVICE_LOCAL fallback */
        assert(g_db_alloc_trace.types[2] == 1u); /* smp_ring still prefers VRAM */
        assert(mgr.res_ring.buffer != VK_NULL_HANDLE && mgr.res_ring.memory != VK_NULL_HANDLE);
        assert(mgr.smp_ring.buffer != VK_NULL_HANDLE && mgr.smp_ring.memory != VK_NULL_HANDLE);

        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }

    /* 2. Full-BAR: both VRAM and GTT retry fail -> fail closed to legacy with zero leaks. */
    {
        mock_vk_state_t mv;
        mock_vk_init(&mv);
        mock_vk_set_env(&mv, "GARNET_DESC_BUFFER", "1");
        gm_vk_dispatch_t vk;
        gm_platform_ops_t plat;
        mock_vk_fill_dispatch(&vk);
        mock_vk_fill_platform(&mv, &plat);
        g_db_alloc_trace.orig = vk.allocate_memory;
        g_db_alloc_trace.count = 0u;
        g_db_alloc_trace.fail_from_index = 0u;
        vk.allocate_memory = db_traced_alloc_mem;

        gm_vk_device_t dev;
        assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
        assert(dev.bar.full_bar);
        assert(gm_db_is_enabled(&dev));

        g_db_alloc_trace.count = 0u;
        g_db_alloc_trace.fail_from_index = 1u; /* Fail VRAM attempt and GTT retry. */
        gm_desc_buf_mgr_t mgr;
        assert(gm_db_mgr_init(&mgr, &dev, 4096u, 1024u) == VK_SUCCESS);
        assert(mgr.mode == GM_DB_MODE_LEGACY_FALLBACK);
        assert(g_db_alloc_trace.count == 2u); /* VRAM attempt + one GTT retry */
        assert(mgr.res_ring.buffer == VK_NULL_HANDLE && mgr.res_ring.memory == VK_NULL_HANDLE);
        assert(mgr.smp_ring.buffer == VK_NULL_HANDLE && mgr.smp_ring.memory == VK_NULL_HANDLE);
        g_db_alloc_trace.fail_from_index = 0u;

        gm_db_mgr_destroy(&mgr);
        gm_vk_device_close(&dev);
        assert(mock_vk_assert_no_leaks(&mv));
        mock_vk_destroy(&mv);
    }
}

int main(void) {
    test_desc_buffer_alloc_write_and_bind();
    test_ring_wraparound_protection_and_stress();
    test_automatic_legacy_fallbacks();
    test_smp_ring_classification_combined_and_addr32_hi();
    test_multicb_concurrent_recording_pin_safety();
    test_pipelined_multiframe_metal4_commit_reclaim();
    test_default_smp_ring_sizing_and_clamp();
    test_desc_buffer_small_bar_prefers_gtt();
    test_desc_buffer_full_bar_vram_oom_falls_back_to_gtt();
    puts("PASS test-core-desc-buffer");
    return 0;
}
