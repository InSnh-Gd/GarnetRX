#include "garnet_mtl4_pure.h"
#include "garnet_mtl4_indirect_spv.h"

#include <assert.h>
#include <stdio.h>

static void test_reset_does_not_recycle_live_buffers(void) {
    rdna4mtl4_allocator allocator = {0};
    rdna4mtl4_command first = {0}, second = {0};
    assert(!rdna4mtl4_command_submit(&first));
    assert(rdna4mtl4_command_begin(&first, &allocator));
    assert(!rdna4mtl4_command_begin(&first, &allocator));
    assert(!rdna4mtl4_allocator_reset(&allocator));
    assert(!rdna4mtl4_command_submit(&first));
    assert(rdna4mtl4_command_end(&first));
    assert(rdna4mtl4_command_begin(&second, &allocator));
    assert(rdna4mtl4_command_end(&second));
    assert(rdna4mtl4_command_submit(&first));
    assert(rdna4mtl4_command_submit(&second));
    assert(!rdna4mtl4_command_discard(&first));
    assert(!rdna4mtl4_allocator_reset(&allocator));
    assert(rdna4mtl4_command_retire(&second));
    assert(!rdna4mtl4_command_retire(&second));
    assert(!rdna4mtl4_allocator_reset(&allocator));
    assert(rdna4mtl4_command_retire(&first));
    assert(rdna4mtl4_allocator_reset(&allocator));
    assert(rdna4mtl4_command_begin(&first, &allocator));
    assert(rdna4mtl4_command_discard(&first));
    assert(rdna4mtl4_allocator_reset(&allocator));
}

static void test_reset_invalidates_old_recordings_only_in_its_pool(void) {
    rdna4mtl4_allocator allocator = {0}, unrelated = {0};
    rdna4mtl4_command stale = {0}, other = {0};
    assert(rdna4mtl4_command_begin(&stale, &allocator));
    assert(rdna4mtl4_command_end(&stale));
    assert(rdna4mtl4_command_begin(&other, &unrelated));
    assert(rdna4mtl4_command_end(&other));
    assert(rdna4mtl4_allocator_reset(&allocator));
    assert(!rdna4mtl4_command_submit(&stale));
    assert(rdna4mtl4_command_submit(&other));
    assert(rdna4mtl4_command_begin(&stale, &allocator));
    assert(rdna4mtl4_command_end(&stale));
    assert(rdna4mtl4_command_submit(&stale));
    assert(rdna4mtl4_command_retire(&stale));
    assert(rdna4mtl4_command_retire(&other));
}

static void test_one_command_buffer_records_every_frame_in_flight(void) {
    enum { FRAMES = 3 };
    rdna4mtl4_allocator allocators[FRAMES] = {{0}};
    rdna4mtl4_command command = {0}, submissions[FRAMES] = {{0}};
    for (int frame = 0; frame < FRAMES; ++frame) {
        assert(rdna4mtl4_command_begin(&command, &allocators[frame]));
        assert(!rdna4mtl4_command_detach(&command, &submissions[frame]));
        assert(rdna4mtl4_command_end(&command));
        assert(rdna4mtl4_command_submit(&command));
        assert(rdna4mtl4_command_detach(&command, &submissions[frame]));
        // The same recording cannot be committed twice.
        assert(!rdna4mtl4_command_submit(&command));
        assert(!rdna4mtl4_command_detach(&command, &submissions[frame]));
    }
    for (int frame = 0; frame < FRAMES; ++frame) {
        assert(!rdna4mtl4_allocator_reset(&allocators[frame]));
        assert(rdna4mtl4_command_retire(&submissions[frame]));
        assert(rdna4mtl4_allocator_reset(&allocators[frame]));
        assert(rdna4mtl4_command_begin(&command, &allocators[frame]));
        assert(rdna4mtl4_command_discard(&command));
    }
}

static void test_address_range_must_fit_one_registered_buffer(void) {
    const VkBuffer first = (VkBuffer)(uintptr_t)1, second = (VkBuffer)(uintptr_t)2;
    const VkDeviceAddress base = UINT64_C(0x100000000);
    rdna4mtl4_bda_entry entries[2];
    garnet_bda_map_t map = {.entries = entries, .capacity = 2};
    VkBuffer buffer;
    VkDeviceSize offset;
    assert(rdna4mtl4_bda_insert(&map, base + 16, 8, second));
    assert(!rdna4mtl4_bda_insert(&map, base + 8, 9, first));
    assert(!rdna4mtl4_bda_insert(&map, UINT64_MAX - 3, 5, first));
    assert(rdna4mtl4_bda_insert(&map, base, 16, first));
    assert(!rdna4mtl4_bda_insert(&map, base + 32, 8, first));
    assert(rdna4mtl4_bda_lookup(&map, base + 11, 5, &buffer, &offset) && buffer == first && offset == 11);
    assert(!rdna4mtl4_bda_lookup(&map, base + 11, 6, &buffer, &offset));
    assert(rdna4mtl4_bda_lookup(&map, base + 16, 8, &buffer, &offset) && buffer == second && offset == 0);
    assert(!rdna4mtl4_bda_lookup(&map, base + 24, 1, &buffer, &offset));
    assert(!rdna4mtl4_bda_lookup(&map, base, 0, &buffer, &offset));
    assert(!rdna4mtl4_bda_remove(&map, base, second));
    assert(rdna4mtl4_bda_remove(&map, base, first));
    assert(!rdna4mtl4_bda_lookup(&map, base + 11, 5, &buffer, &offset));
    assert(rdna4mtl4_bda_insert(&map, base + 32, 8, first));
    assert(rdna4mtl4_bda_lookup(&map, base + 23, 1, &buffer, &offset) && buffer == second && offset == 7);
}

static void test_barrier_scopes_cover_compute_copy_and_render_writes(void) {
    VkMemoryBarrier2 barrier;
    assert(rdna4mtl4_barrier((1ull << 27) | (1ull << 28), 1ull << 1, 1, 0, &barrier));
    assert(barrier.sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    assert((barrier.srcStageMask & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0);
    assert((barrier.srcStageMask & VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT) != 0);
    assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
    assert(barrier.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
}

static void test_execution_barrier_and_unavailable_stages(void) {
    VkMemoryBarrier2 barrier;
    assert(rdna4mtl4_barrier(INT64_MAX, 1ull << 27, 0, 0, &barrier));
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    assert(barrier.srcAccessMask == 0 && barrier.dstAccessMask == 0);
    const VkPipelineStageFlags2 mesh = VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    const VkPipelineStageFlags2 task = VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
    const VkPipelineStageFlags2 accel = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    // MTLStageResourceState (1<<26) and MTLStageMachineLearning (1<<30) are supported; MTLStageTile (1<<2) and unknown bits stay rejected.
    assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_RESOURCE_STATE, RDNA4MTL4_STAGE_DISPATCH, 1, 0, &barrier));
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_MACHINE_LEARNING, RDNA4MTL4_STAGE_DISPATCH, 1, 0, &barrier));
    assert(barrier.srcStageMask == (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT));
    assert(!rdna4mtl4_barrier(1ull << 2, 1ull << 27, 1, 0, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 31, 1ull << 27, 1, 0, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 27, 1ull << 29, 1, mesh | task, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 27, (1ull << 3) | (1ull << 4), 1, mesh, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 27, 1ull << 28, 4, 0, &barrier));
    assert(rdna4mtl4_barrier(1ull << 29, (1ull << 3) | (1ull << 4), 2, mesh | task | accel, &barrier));
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) != 0);
    assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
}

static void test_argument_table_keeps_binding_banks_and_bounds(void) {
    rdna4mtl4_arguments table;
    rdna4mtl4_binding binding;
    assert(!rdna4mtl4_arguments_init(&table, 32, 128, 16, false, false));
    assert(!rdna4mtl4_arguments_init(&table, 31, 129, 16, false, false));
    assert(!rdna4mtl4_arguments_init(&table, 31, 128, 17, false, false));
    assert(rdna4mtl4_arguments_init(&table, 31, 128, 16, false, true));
    assert(rdna4mtl4_argument_write(&table, 30, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, 0x2000, 32}));
    assert(rdna4mtl4_argument_write(&table, 127, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0x44, 0}));
    assert(rdna4mtl4_argument_write(&table, 15, (rdna4mtl4_binding){RDNA4MTL4_SAMPLER, 0x55, 0}));
    assert(!rdna4mtl4_argument_write(&table, 31, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS, 0x3000, 0}));
    assert(!rdna4mtl4_argument_write(&table, 128, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0x66, 0}));
    assert(!rdna4mtl4_argument_write(&table, 16, (rdna4mtl4_binding){RDNA4MTL4_SAMPLER, 0x77, 0}));
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 30, &binding));
    assert(binding.kind == RDNA4MTL4_ADDRESS_STRIDED && binding.value == 0x2000 && binding.stride == 32);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 127, &binding) && binding.value == 0x44);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_SAMPLER, 15, &binding) && binding.value == 0x55);
    assert(rdna4mtl4_argument_write(&table, 30, (rdna4mtl4_binding){RDNA4MTL4_BUFFER_RESOURCE, 0x99, 0}));
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 30, &binding));
    assert(binding.kind == RDNA4MTL4_BUFFER_RESOURCE && binding.value == 0x99 && binding.stride == 0);
}

static void test_argument_table_distinguishes_unset_from_explicit_nil(void) {
    rdna4mtl4_arguments table;
    rdna4mtl4_binding binding;
    assert(rdna4mtl4_arguments_init(&table, 1, 1, 0, false, false));
    assert(table.generation == 1);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 0, &binding) && binding.kind == RDNA4MTL4_UNSET);
    assert(rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0, 0}));
    assert(table.generation == 2);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 0, &binding) && binding.kind == RDNA4MTL4_NIL);
    assert(!rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, 0x2000, 0}));
    assert(table.generation == 2);
    table.generation = UINT64_MAX;
    assert(rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS, 0x2000, 0}));
    assert(table.generation == 1);
    assert(rdna4mtl4_arguments_init(&table, 1, 1, 0, true, false));
    assert(table.generation == 1);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 0, &binding) && binding.kind == RDNA4MTL4_NIL);
    assert(!rdna4mtl4_argument_read(&table, RDNA4MTL4_SAMPLER, 0, &binding));
}

static void test_narrow_compute_barrier_mask_table(void) {
    VkMemoryBarrier2 barrier;
    const VkPipelineStageFlags2 narrowDstStage =
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    const VkAccessFlags2 narrowDstAccess =
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
        VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;

    assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH,
                             RDNA4MTL4_VISIBILITY_DEVICE, 0, &barrier));
    assert(barrier.sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    assert(barrier.srcAccessMask == VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    assert(barrier.dstStageMask == narrowDstStage);
    assert(barrier.dstAccessMask == narrowDstAccess);

    // Execution-only Dispatch->Dispatch stays access-free.
    assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH, 0, 0, &barrier));
    assert(barrier.srcStageMask == narrowDstStage && barrier.dstStageMask == narrowDstStage);
    assert(barrier.srcAccessMask == 0 && barrier.dstAccessMask == 0);

    // Resource-alias visibility keeps full memory accesses even for Dispatch->Dispatch.
    const uint64_t broadVis[] = {
        RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS,
        RDNA4MTL4_VISIBILITY_DEVICE | RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS,
    };
    for (size_t i = 0; i < sizeof(broadVis) / sizeof(broadVis[0]); ++i) {
        assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH, broadVis[i], 0, &barrier));
        assert(barrier.srcStageMask == narrowDstStage && barrier.dstStageMask == narrowDstStage);
        assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
        assert(barrier.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
    }

    // Any non-Dispatch stage in after or before keeps broad memory accesses.
    const struct { uint64_t after, before; } broadPairs[] = {
        {RDNA4MTL4_STAGE_DISPATCH | RDNA4MTL4_STAGE_BLIT, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH | RDNA4MTL4_STAGE_BLIT},
        {RDNA4MTL4_STAGE_BLIT, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_BLIT},
        {RDNA4MTL4_STAGE_VERTEX, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_FRAGMENT},
        {INT64_MAX, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, INT64_MAX},
    };
    for (size_t i = 0; i < sizeof(broadPairs) / sizeof(broadPairs[0]); ++i) {
        assert(rdna4mtl4_barrier(broadPairs[i].after, broadPairs[i].before,
                                 RDNA4MTL4_VISIBILITY_DEVICE, 0, &barrier));
        assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
        assert(barrier.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
    }
}

static void test_encoder_family_and_segment_routing(void) {
    // Full 2^7 truth table: only non-WS, asyncOn, compute encoder with zero fallbacks routes to COMPUTE.
    for (int mask = 0; mask < 128; ++mask) {
        const int isWs = (mask >> 0) & 1;
        const int asyncOn = (mask >> 1) & 1;
        const int isRender = (mask >> 2) & 1;
        const int needsGfxOnly = (mask >> 3) & 1;
        const int argPrep = (mask >> 4) & 1;
        const int icbOrRt = (mask >> 5) & 1;
        const int incompatTex = (mask >> 6) & 1;
        const rdna4mtl4_family got = rdna4mtl4_encoder_family(
            isWs, asyncOn, isRender, needsGfxOnly, argPrep, icbOrRt, incompatTex);
        const rdna4mtl4_family expected =
            (!isWs && asyncOn && !isRender && !needsGfxOnly && !argPrep && !icbOrRt && !incompatTex)
                ? RDNA4MTL4_FAM_COMPUTE
                : RDNA4MTL4_FAM_GFX;
        assert(got == expected);
    }

    // Segment cap and reservation: alternating GFX <-> COMPUTE never strands on COMPUTE at cap.
    uint32_t out = 99;
    assert(!rdna4mtl4_segment_next(RDNA4MTL4_FAM_GFX, RDNA4MTL4_FAM_COMPUTE, 0, 0, &out) && out == 0);
    assert(rdna4mtl4_segment_next(RDNA4MTL4_FAM_GFX, RDNA4MTL4_FAM_GFX, 0, RDNA4MTL4_MAX_SEGMENTS, &out) && out == 1);
    assert(!rdna4mtl4_segment_next(RDNA4MTL4_FAM_GFX, RDNA4MTL4_FAM_GFX, 1, RDNA4MTL4_MAX_SEGMENTS, &out) && out == 1);

    // Starting on GFX and alternating hits the reserved GFX slot at nseg=7 and stays GFX thereafter.
    rdna4mtl4_family cur = RDNA4MTL4_FAM_GFX;
    uint32_t nseg = 1;
    for (int step = 0; step < 12; ++step) {
        const rdna4mtl4_family want = (step & 1) ? RDNA4MTL4_FAM_GFX : RDNA4MTL4_FAM_COMPUTE;
        if (rdna4mtl4_segment_next(cur, want, nseg, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            assert(out == nseg + 1);
            nseg = out;
            cur = want;
        } else if (cur != want) {
            assert(cur == RDNA4MTL4_FAM_GFX && nseg >= RDNA4MTL4_MAX_SEGMENTS - 1);
        }
    }
    assert(cur == RDNA4MTL4_FAM_GFX && nseg == RDNA4MTL4_MAX_SEGMENTS - 1);

    // Starting on COMPUTE fills all 8 slots ending on GFX, then stays GFX on overflow.
    cur = RDNA4MTL4_FAM_COMPUTE;
    nseg = 1;
    for (int step = 0; step < 12; ++step) {
        const rdna4mtl4_family want = (step & 1) ? RDNA4MTL4_FAM_COMPUTE : RDNA4MTL4_FAM_GFX;
        if (rdna4mtl4_segment_next(cur, want, nseg, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            nseg = out;
            cur = want;
        } else if (cur != want) {
            assert(cur == RDNA4MTL4_FAM_GFX && nseg == RDNA4MTL4_MAX_SEGMENTS);
        }
    }
    assert(cur == RDNA4MTL4_FAM_GFX && nseg == RDNA4MTL4_MAX_SEGMENTS);

    // Render -> Compute -> Compute -> Render yields 3 segments with timeline waits on both transitions.
    const int isRenderSeq[] = {1, 0, 0, 1};
    rdna4mtl4_family segs[RDNA4MTL4_MAX_SEGMENTS];
    uint32_t count = 0;
    for (size_t i = 0; i < sizeof(isRenderSeq) / sizeof(isRenderSeq[0]); ++i) {
        const rdna4mtl4_family want = rdna4mtl4_encoder_family(0, 1, isRenderSeq[i], 0, 0, 0, 0);
        const rdna4mtl4_family active = count ? segs[count - 1] : RDNA4MTL4_FAM_GFX;
        if (rdna4mtl4_segment_next(active, want, count, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            segs[out - 1] = want;
            count = out;
        }
    }
    assert(count == 3);
    assert(segs[0] == RDNA4MTL4_FAM_GFX && segs[1] == RDNA4MTL4_FAM_COMPUTE && segs[2] == RDNA4MTL4_FAM_GFX);
    garnet_async_qorder_t qorder = {0, 0};
    const garnet_async_submit_order_t s0 = garnet_async_qorder_next(&qorder, segs[0] == RDNA4MTL4_FAM_COMPUTE);
    const garnet_async_submit_order_t s1 = garnet_async_qorder_next(&qorder, segs[1] == RDNA4MTL4_FAM_COMPUTE);
    const garnet_async_submit_order_t s2 = garnet_async_qorder_next(&qorder, segs[2] == RDNA4MTL4_FAM_COMPUTE);
    assert(s0.wait_value == 0u && s0.signal_value == 1u);
    assert(s1.wait_value == 1u && s1.signal_value == 2u);
    assert(s2.wait_value == 2u && s2.signal_value == 3u);

    // WindowServer stays on a single GFX segment with zero cross-queue waits.
    count = 0;
    for (size_t i = 0; i < sizeof(isRenderSeq) / sizeof(isRenderSeq[0]); ++i) {
        const rdna4mtl4_family want = rdna4mtl4_encoder_family(1, 1, isRenderSeq[i], 0, 0, 0, 0);
        const rdna4mtl4_family active = count ? segs[count - 1] : RDNA4MTL4_FAM_GFX;
        if (rdna4mtl4_segment_next(active, want, count, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            segs[out - 1] = want;
            count = out;
        }
    }
    assert(count == 1 && segs[0] == RDNA4MTL4_FAM_GFX);
}

static void test_fence_batch_dependency_plan(void) {
    uint64_t ext[4] = {0};
    size_t ext_count = 99;
    {
        // Same-batch producer -> consumer chain needs no external wait.
        const rdna4mtl4_fence_batch_item items[] = {
            {.wait_offset = 0, .wait_count = 0, .update_offset = 0, .update_count = 1},
            {.wait_offset = 0, .wait_count = 1, .update_offset = 1, .update_count = 1},
            {.wait_offset = 1, .wait_count = 2, .update_offset = 2, .update_count = 0},
        };
        const uint64_t waits[] = {10, 10, 20};
        const uint64_t updates[] = {10, 20};
        assert(rdna4mtl4_fence_batch_plan(items, 3, waits, updates, ext, 4, &ext_count));
        assert(ext_count == 0);
    }
    {
        // External waits deduplicate while earlier same-batch updates drop out.
        const rdna4mtl4_fence_batch_item items[] = {
            {.wait_offset = 0, .wait_count = 1, .update_offset = 0, .update_count = 1},
            {.wait_offset = 1, .wait_count = 3, .update_offset = 1, .update_count = 0},
        };
        const uint64_t waits[] = {99, 10, 99, 100};
        const uint64_t updates[] = {10};
        assert(rdna4mtl4_fence_batch_plan(items, 2, waits, updates, ext, 4, &ext_count));
        assert(ext_count == 2 && ext[0] == 99 && ext[1] == 100);
        // Tight output capacity fails closed.
        assert(!rdna4mtl4_fence_batch_plan(items, 2, waits, updates, ext, 1, &ext_count));
    }
    {
        // Reverse-order same-batch consumer before producer fails closed.
        const rdna4mtl4_fence_batch_item items[] = {
            {.wait_offset = 0, .wait_count = 1, .update_offset = 0, .update_count = 0},
            {.wait_offset = 1, .wait_count = 0, .update_offset = 0, .update_count = 1},
        };
        const uint64_t waits[] = {10};
        const uint64_t updates[] = {10};
        assert(!rdna4mtl4_fence_batch_plan(items, 2, waits, updates, ext, 4, &ext_count));
    }
    {
        // Self-cycle and zero tokens fail closed.
        const rdna4mtl4_fence_batch_item self_cycle[] = {
            {.wait_offset = 0, .wait_count = 1, .update_offset = 0, .update_count = 1},
        };
        const uint64_t tok[] = {7}, zero[] = {0};
        assert(!rdna4mtl4_fence_batch_plan(self_cycle, 1, tok, tok, ext, 4, &ext_count));
        assert(!rdna4mtl4_fence_batch_plan(self_cycle, 1, zero, tok, ext, 4, &ext_count));
    }
    {
        // Checkpoint wait decision: same-CB pending and already-ready checkpoints elide;
        // cross-CB pending enqueues; failed checkpoint fails closed.
        enum { kPending = 0, kReady = 1, kFailed = 2 };
        assert(rdna4mtl4_fence_wait_action(kReady, kPending, kFailed, 0, 10) == RDNA4MTL4_FENCE_WAIT_ELIDE);
        assert(rdna4mtl4_fence_wait_action(kReady, kPending, kFailed, 10, 11) == RDNA4MTL4_FENCE_WAIT_ELIDE);
        assert(rdna4mtl4_fence_wait_action(kPending, kPending, kFailed, 10, 10) == RDNA4MTL4_FENCE_WAIT_ELIDE);
        assert(rdna4mtl4_fence_wait_action(kPending, kPending, kFailed, 10, 11) == RDNA4MTL4_FENCE_WAIT_ENQUEUE);
        assert(rdna4mtl4_fence_wait_action(kPending, kPending, kFailed, 0, 11) == RDNA4MTL4_FENCE_WAIT_ENQUEUE);
        assert(rdna4mtl4_fence_wait_action(kFailed, kPending, kFailed, 10, 10) == RDNA4MTL4_FENCE_WAIT_FAIL);
        assert(rdna4mtl4_fence_wait_action(kFailed, kPending, kFailed, 10, 11) == RDNA4MTL4_FENCE_WAIT_FAIL);
    }
}

static void test_surface_inflight_tracker(void) {
    rdna4mtl4_surface_tracker tracker = {0};
    bool overflowed = true;
    assert(rdna4mtl4_surface_wait_target(&tracker, 0) == 0);
    assert(rdna4mtl4_surface_wait_target(&tracker, 42) == 0);
    assert(rdna4mtl4_surface_is_done(&tracker, 42, 0));
    assert(rdna4mtl4_surface_is_done(&tracker, 0, 99));

    // Zero-only or empty batches do not allocate sequence numbers.
    const uint32_t zeros[] = {0, 0};
    assert(rdna4mtl4_surface_begin(&tracker, NULL, 0, &overflowed) == 0 && !overflowed);
    assert(rdna4mtl4_surface_begin(&tracker, zeros, 2, &overflowed) == 0 && !overflowed);
    assert(tracker.next_seq == 0 && tracker.count == 0);

    // Duplicate IDs deduplicate; distinct surfaces remain independent.
    const uint32_t batch1[] = {42, 0, 42, 77};
    const uint64_t seq1 = rdna4mtl4_surface_begin(&tracker, batch1, 4, &overflowed);
    assert(seq1 == 1 && !overflowed && tracker.count == 2);
    assert(rdna4mtl4_surface_wait_target(&tracker, 42) == 1);
    assert(rdna4mtl4_surface_wait_target(&tracker, 77) == 1);
    assert(rdna4mtl4_surface_wait_target(&tracker, 99) == 0);
    assert(!rdna4mtl4_surface_is_done(&tracker, 42, 1));
    assert(rdna4mtl4_surface_is_done(&tracker, 99, 1));

    // Out-of-order retirement across two batches on the same surface stays pending until both finish.
    const uint32_t batch2[] = {42};
    const uint64_t seq2 = rdna4mtl4_surface_begin(&tracker, batch2, 1, &overflowed);
    assert(seq2 == 2 && !overflowed);
    const uint64_t target = rdna4mtl4_surface_wait_target(&tracker, 42);
    assert(target == 2);

    // A later batch committed after the wait snapshot does not block completion of target=2.
    const uint64_t seq3 = rdna4mtl4_surface_begin(&tracker, batch2, 1, &overflowed);
    assert(seq3 == 3 && !overflowed);
    rdna4mtl4_surface_end(&tracker, seq2, false);
    assert(!rdna4mtl4_surface_is_done(&tracker, 42, target));
    rdna4mtl4_surface_end(&tracker, seq1, false);
    assert(rdna4mtl4_surface_is_done(&tracker, 42, target));
    assert(!rdna4mtl4_surface_is_done(&tracker, 42, seq3));
    rdna4mtl4_surface_end(&tracker, seq3, false);
    assert(rdna4mtl4_surface_is_done(&tracker, 42, seq3));
    assert(tracker.count == 0);

    // Table overflow fails closed conservatively until overflowing batches retire.
    uint64_t seqs[RDNA4MTL4_MAX_SURFACE_INFLIGHT + 2];
    bool ovfs[RDNA4MTL4_MAX_SURFACE_INFLIGHT + 2];
    for (uint32_t i = 0; i < RDNA4MTL4_MAX_SURFACE_INFLIGHT + 2; ++i) {
        const uint32_t sid = 1000u + i;
        seqs[i] = rdna4mtl4_surface_begin(&tracker, &sid, 1, &ovfs[i]);
        assert(seqs[i] > 0);
        assert(ovfs[i] == (i >= RDNA4MTL4_MAX_SURFACE_INFLIGHT));
    }
    const uint32_t overflowSid = 1000u + RDNA4MTL4_MAX_SURFACE_INFLIGHT + 1u;
    const uint64_t ovfTarget = rdna4mtl4_surface_wait_target(&tracker, overflowSid);
    assert(ovfTarget == seqs[RDNA4MTL4_MAX_SURFACE_INFLIGHT + 1u]);
    assert(!rdna4mtl4_surface_is_done(&tracker, overflowSid, ovfTarget));
    // Retiring the newer overflow batch first keeps the older overflow batch blocking.
    rdna4mtl4_surface_end(&tracker, seqs[RDNA4MTL4_MAX_SURFACE_INFLIGHT + 1u], ovfs[RDNA4MTL4_MAX_SURFACE_INFLIGHT + 1u]);
    assert(!rdna4mtl4_surface_is_done(&tracker, overflowSid, ovfTarget));
    rdna4mtl4_surface_end(&tracker, seqs[RDNA4MTL4_MAX_SURFACE_INFLIGHT], ovfs[RDNA4MTL4_MAX_SURFACE_INFLIGHT]);
    assert(rdna4mtl4_surface_is_done(&tracker, overflowSid, ovfTarget));
    for (uint32_t i = 0; i < RDNA4MTL4_MAX_SURFACE_INFLIGHT; ++i)
        rdna4mtl4_surface_end(&tracker, seqs[i], ovfs[i]);
    assert(tracker.count == 0 && tracker.overflow_count == 0 && tracker.overflow_seq == 0);
}

static void test_suspending_resuming_render_pass_chains(void) {
    assert(rdna4mtl4_render_options_valid(0u));
    assert(rdna4mtl4_render_options_valid(RDNA4MTL4_RENDER_OPT_SUSPENDING));
    assert(rdna4mtl4_render_options_valid(RDNA4MTL4_RENDER_OPT_RESUMING));
    assert(rdna4mtl4_render_options_valid(RDNA4MTL4_RENDER_OPT_SUSPENDING | RDNA4MTL4_RENDER_OPT_RESUMING));
    assert(!rdna4mtl4_render_options_valid(1u << 2));

    // Load/store action preservation across chained render encoders.
    assert(rdna4mtl4_render_load_action_adjust(RDNA4MTL4_LOAD_CLEAR, RDNA4MTL4_RENDER_OPT_SUSPENDING) == RDNA4MTL4_LOAD_CLEAR);
    assert(rdna4mtl4_render_load_action_adjust(RDNA4MTL4_LOAD_CLEAR, RDNA4MTL4_RENDER_OPT_RESUMING) == RDNA4MTL4_LOAD_LOAD);
    assert(rdna4mtl4_render_load_action_adjust(RDNA4MTL4_LOAD_DONT_CARE, RDNA4MTL4_RENDER_OPT_RESUMING) == RDNA4MTL4_LOAD_LOAD);
    assert(rdna4mtl4_render_load_action_adjust(RDNA4MTL4_LOAD_LOAD, RDNA4MTL4_RENDER_OPT_RESUMING) == RDNA4MTL4_LOAD_LOAD);
    assert(rdna4mtl4_render_store_action_adjust(RDNA4MTL4_STORE_MULTISAMPLE_RESOLVE, RDNA4MTL4_RENDER_OPT_SUSPENDING) == RDNA4MTL4_STORE_STORE);
    assert(rdna4mtl4_render_store_action_adjust(RDNA4MTL4_STORE_STORE_AND_RESOLVE, RDNA4MTL4_RENDER_OPT_SUSPENDING) == RDNA4MTL4_STORE_STORE);
    assert(rdna4mtl4_render_store_action_adjust(RDNA4MTL4_STORE_DONT_CARE, RDNA4MTL4_RENDER_OPT_SUSPENDING) == RDNA4MTL4_STORE_STORE);
    assert(rdna4mtl4_render_store_action_adjust(RDNA4MTL4_STORE_MULTISAMPLE_RESOLVE, RDNA4MTL4_RENDER_OPT_RESUMING) == RDNA4MTL4_STORE_MULTISAMPLE_RESOLVE);

    // Valid 3-CB chain: Suspending -> (Resuming | Suspending) -> Resuming.
    rdna4mtl4_render_chain_entry chain3[3] = {{0}, {0}, {0}};
    assert(rdna4mtl4_render_chain_record_encoder(&chain3[0], false, 0u, 0u)); // compute before suspending is legal
    assert(rdna4mtl4_render_chain_record_encoder(&chain3[0], true, RDNA4MTL4_RENDER_OPT_SUSPENDING, 0xA11u));
    assert(rdna4mtl4_render_chain_record_encoder(&chain3[1], true,
        RDNA4MTL4_RENDER_OPT_RESUMING | RDNA4MTL4_RENDER_OPT_SUSPENDING, 0xA11u));
    assert(rdna4mtl4_render_chain_record_encoder(&chain3[2], true, RDNA4MTL4_RENDER_OPT_RESUMING, 0xA11u));
    assert(rdna4mtl4_render_chain_record_encoder(&chain3[2], false, 0u, 0u)); // compute after final resuming is legal
    assert(rdna4mtl4_render_chain_validate_batch(chain3, 3));

    // Orphan Resuming or trailing unclosed Suspending fails closed.
    assert(!rdna4mtl4_render_chain_validate_batch(chain3, 2));
    assert(!rdna4mtl4_render_chain_validate_batch(&chain3[2], 1));

    // Mismatched pass signature between Suspending and Resuming fails closed.
    rdna4mtl4_render_chain_entry mismatch[2] = {{0}, {0}};
    assert(rdna4mtl4_render_chain_record_encoder(&mismatch[0], true, RDNA4MTL4_RENDER_OPT_SUSPENDING, 0x111u));
    assert(rdna4mtl4_render_chain_record_encoder(&mismatch[1], true, RDNA4MTL4_RENDER_OPT_RESUMING, 0x222u));
    assert(!rdna4mtl4_render_chain_validate_batch(mismatch, 2));

    // Non-render CB interleaved inside suspended render pass fails closed.
    rdna4mtl4_render_chain_entry interleaved[3] = {{0}, {0}, {0}};
    assert(rdna4mtl4_render_chain_record_encoder(&interleaved[0], true, RDNA4MTL4_RENDER_OPT_SUSPENDING, 0x555u));
    assert(rdna4mtl4_render_chain_record_encoder(&interleaved[1], false, 0u, 0u));
    assert(rdna4mtl4_render_chain_record_encoder(&interleaved[2], true, RDNA4MTL4_RENDER_OPT_RESUMING, 0x555u));
    assert(!rdna4mtl4_render_chain_validate_batch(interleaved, 3));

    // Per-CB ordering violations fail closed.
    rdna4mtl4_render_chain_entry bad = {0};
    assert(rdna4mtl4_render_chain_record_encoder(&bad, true, RDNA4MTL4_RENDER_OPT_SUSPENDING, 0x777u));
    assert(!rdna4mtl4_render_chain_record_encoder(&bad, false, 0u, 0u));
    bad = (rdna4mtl4_render_chain_entry){0};
    assert(rdna4mtl4_render_chain_record_encoder(&bad, false, 0u, 0u));
    assert(!rdna4mtl4_render_chain_record_encoder(&bad, true, RDNA4MTL4_RENDER_OPT_RESUMING, 0x777u));
    bad = (rdna4mtl4_render_chain_entry){0};
    assert(rdna4mtl4_render_chain_record_encoder(&bad, true, RDNA4MTL4_RENDER_OPT_RESUMING, 0x777u));
    assert(!rdna4mtl4_render_chain_record_encoder(&bad, true, RDNA4MTL4_RENDER_OPT_SUSPENDING, 0x888u));
}

typedef struct {
    VkSparseMemoryBind binds[16];
    size_t count;
} test_sparse_bind_log;

static bool test_sparse_bind_collect(const VkSparseMemoryBind *b, void *ctx) {
    test_sparse_bind_log *log = (test_sparse_bind_log *)ctx;
    if (log->count >= 16u) return false;
    log->binds[log->count++] = *b;
    return true;
}

static void test_placement_sparse_buffer_and_page_rules(void) {
    // 64 KiB native = 1, 256 KiB = 4 contiguous 64 KiB pages, 16 KiB cleanly rejected.
    assert(rdna4mtl4_sparse_page_multiplier(RDNA4MTL4_SPARSE_PAGE_DEFAULT) == 1u);
    assert(rdna4mtl4_sparse_page_multiplier(RDNA4MTL4_SPARSE_PAGE_64) == 1u);
    assert(rdna4mtl4_sparse_page_multiplier(RDNA4MTL4_SPARSE_PAGE_256) == 4u);
    assert(rdna4mtl4_sparse_page_multiplier(RDNA4MTL4_SPARSE_PAGE_16) == 0u);
    assert(rdna4mtl4_sparse_page_multiplier(999) == 0u);

    // Texture op validation: heap required on MAP, optional on UNMAP, bounds/overflow checked.
    assert(rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_MAP, 4u, 2u, 6u, true, 1u));
    assert(!rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_MAP, 4u, 3u, 6u, true, 1u));
    assert(!rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_MAP, 1u, 0u, 6u, false, 1u));
    assert(rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_UNMAP, 4u, 99u, 0u, false, 1u));
    assert(rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_MAP, 2u, 1u, 12u, true, 4u));
    assert(!rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_MAP, 2u, 2u, 11u, true, 4u));

    // Sparse buffer init rejects 16 KiB page size and zero length.
    rdna4mtl4_sparse_buf_state b1 = {0}, b2 = {0}, b256 = {0};
    assert(!rdna4mtl4_sparse_buf_init(&b1, 65536u, RDNA4MTL4_SPARSE_PAGE_16));
    assert(!rdna4mtl4_sparse_buf_init(&b1, 0u, RDNA4MTL4_SPARSE_PAGE_64));
    assert(rdna4mtl4_sparse_buf_init(&b1, 8u * 65536u, RDNA4MTL4_SPARSE_PAGE_64));
    assert(rdna4mtl4_sparse_buf_init(&b2, 8u * 65536u, RDNA4MTL4_SPARSE_PAGE_64));
    assert(rdna4mtl4_sparse_buf_init(&b256, 512u * 1024u, RDNA4MTL4_SPARSE_PAGE_256));
    assert(b1.page_count == 8u && b1.page_mult == 1u);
    assert(b256.page_count == 8u && b256.page_mult == 4u);

    // Map tiles [1..4) contiguously -> coalesces into 1 VkSparseMemoryBind of 3 * 64 KiB.
    test_sparse_bind_log log = {0};
    assert(rdna4mtl4_sparse_buf_apply_update(&b1, RDNA4MTL4_SPARSE_MODE_MAP, 1u, 3u, 2u, 16u,
                                             0x1111u, 0u, 1u, test_sparse_bind_collect, &log));
    assert(b1.mapped_pages == 3u && log.count == 1u);
    assert(log.binds[0].resourceOffset == 65536u && log.binds[0].size == 3u * 65536u);
    assert((uint64_t)(uintptr_t)log.binds[0].memory == 0x1111u && log.binds[0].memoryOffset == 2u * 65536u);

    // Copy [0..5) from b1 to b2 at offset 2 -> produces 3 runs: [unmapped 1], [mapped 3], [unmapped 1].
    log.count = 0;
    assert(rdna4mtl4_sparse_buf_apply_copy(&b1, &b2, 0u, 5u, 2u, test_sparse_bind_collect, &log));
    assert(b2.mapped_pages == 3u && log.count == 3u);
    assert(log.binds[0].memory == VK_NULL_HANDLE && log.binds[0].size == 65536u);
    assert((uint64_t)(uintptr_t)log.binds[1].memory == 0x1111u && log.binds[1].resourceOffset == 3u * 65536u &&
           log.binds[1].size == 3u * 65536u && log.binds[1].memoryOffset == 2u * 65536u);
    assert(log.binds[2].memory == VK_NULL_HANDLE && log.binds[2].size == 65536u);

    // Overlapping self-copy b1[1..4) -> b1[2..5) preserves original offsets without clobbering.
    log.count = 0;
    assert(rdna4mtl4_sparse_buf_apply_copy(&b1, &b1, 1u, 3u, 2u, test_sparse_bind_collect, &log));
    assert(b1.mapped_pages == 4u && log.count == 1u);
    assert(b1.pages[2].mem_offset == 2u * 65536u && b1.pages[3].mem_offset == 3u * 65536u &&
           b1.pages[4].mem_offset == 4u * 65536u);

    // Unmap [2..4) decrements mapped_pages and emits VK_NULL_HANDLE.
    log.count = 0;
    assert(rdna4mtl4_sparse_buf_apply_update(&b1, RDNA4MTL4_SPARSE_MODE_UNMAP, 2u, 2u, 0u, 0u,
                                             0u, 0u, 0u, test_sparse_bind_collect, &log));
    assert(b1.mapped_pages == 2u && log.count == 1u && log.binds[0].memory == VK_NULL_HANDLE);

    // Mismatched page-size copy (64 KiB vs 256 KiB) fails closed.
    assert(!rdna4mtl4_sparse_buf_apply_copy(&b1, &b256, 0u, 1u, 0u, test_sparse_bind_collect, &log));

    // 256 KiB logical tile maps 4 contiguous 64 KiB physical pages.
    log.count = 0;
    assert(rdna4mtl4_sparse_buf_apply_update(&b256, RDNA4MTL4_SPARSE_MODE_MAP, 1u, 1u, 1u, 8u,
                                             0x2222u, 0u, 2u, test_sparse_bind_collect, &log));
    assert(b256.mapped_pages == 4u && log.count == 1u);
    assert(log.binds[0].resourceOffset == 256u * 1024u && log.binds[0].size == 256u * 1024u &&
           log.binds[0].memoryOffset == 256u * 1024u);

    // Rollback snapshot restores shadow state identically on simulated vkQueueBindSparse failure.
    rdna4mtl4_sparse_buf_snapshot snap = {0};
    const uint64_t prev_mapped = b1.mapped_pages;
    const rdna4mtl4_sparse_buf_binding prev_p1 = b1.pages[1], prev_p2 = b1.pages[2];
    assert(rdna4mtl4_sparse_buf_snapshot_take(&b1, 1u, 2u, &snap));
    log.count = 0;
    assert(rdna4mtl4_sparse_buf_apply_update(&b1, RDNA4MTL4_SPARSE_MODE_MAP, 1u, 2u, 5u, 16u,
                                             0x9999u, 0u, 9u, test_sparse_bind_collect, &log));
    assert(b1.pages[1].mem_handle == 0x9999u && b1.pages[2].mem_handle == 0x9999u);
    rdna4mtl4_sparse_buf_snapshot_restore(&b1, &snap);
    rdna4mtl4_sparse_buf_snapshot_free(&snap);
    assert(b1.mapped_pages == prev_mapped);
    assert(memcmp(&b1.pages[1], &prev_p1, sizeof(prev_p1)) == 0);
    assert(memcmp(&b1.pages[2], &prev_p2, sizeof(prev_p2)) == 0);

    // Placement-sparse texture map supports arbitrary heaps and chained A -> B -> C copies + unmap.
    rdna4mtl4_sparse_tex_placement texA = {0}, texB = {0}, texC = {0};
    assert(rdna4mtl4_sparse_tex_placement_init(&texA, 8u));
    assert(rdna4mtl4_sparse_tex_placement_init(&texB, 8u));
    assert(rdna4mtl4_sparse_tex_placement_init(&texC, 8u));
    const rdna4mtl4_sparse_buf_binding h1 = {.mem_handle = 0xAAA1u, .mem_offset = 65536u, .heap_tag = 1u, .mapped = 1u};
    const rdna4mtl4_sparse_buf_binding h2 = {.mem_handle = 0xBBB2u, .mem_offset = 131072u, .heap_tag = 2u, .mapped = 1u};
    assert(rdna4mtl4_sparse_tex_placement_set(&texA, 0u, h1));
    assert(rdna4mtl4_sparse_tex_placement_set(&texA, 1u, h2));
    assert(texA.mapped_count == 2u);
    // Copy A[0..2) -> B[2..4) -> C[4..6) across distinct backing heaps.
    for (uint64_t i = 0; i < 2u; ++i) {
        rdna4mtl4_sparse_buf_binding b = {0};
        assert(rdna4mtl4_sparse_tex_placement_get(&texA, i, &b));
        assert(rdna4mtl4_sparse_tex_placement_set(&texB, 2u + i, b));
    }
    assert(texB.mapped_count == 2u);
    for (uint64_t i = 0; i < 2u; ++i) {
        rdna4mtl4_sparse_buf_binding b = {0};
        assert(rdna4mtl4_sparse_tex_placement_get(&texB, 2u + i, &b));
        assert(rdna4mtl4_sparse_tex_placement_set(&texC, 4u + i, b));
    }
    assert(texC.mapped_count == 2u);
    rdna4mtl4_sparse_buf_binding outC = {0};
    assert(rdna4mtl4_sparse_tex_placement_get(&texC, 4u, &outC) && outC.mem_handle == 0xAAA1u && outC.mem_offset == 65536u);
    assert(rdna4mtl4_sparse_tex_placement_get(&texC, 5u, &outC) && outC.mem_handle == 0xBBB2u && outC.mem_offset == 131072u);
    // Unmap clears binding and decrements mapped_count cleanly.
    assert(rdna4mtl4_sparse_tex_placement_set(&texC, 4u, (rdna4mtl4_sparse_buf_binding){0}));
    assert(texC.mapped_count == 1u && !rdna4mtl4_sparse_tex_placement_get(&texC, 4u, &outC));
    assert(!rdna4mtl4_sparse_tex_placement_set(&texC, 8u, h1));
    rdna4mtl4_sparse_tex_placement_destroy(&texA);
    rdna4mtl4_sparse_tex_placement_destroy(&texB);
    rdna4mtl4_sparse_tex_placement_destroy(&texC);

    rdna4mtl4_sparse_buf_destroy(&b1);
    rdna4mtl4_sparse_buf_destroy(&b2);
    rdna4mtl4_sparse_buf_destroy(&b256);
}

static void test_indirect_threads_dispatch_helper(void) {
    uint32_t groups[3] = {0};
    const rdna4mtl4_dispatch_threads_indirect_args aligned = {{64, 32, 8}, {16, 8, 4}};
    assert(rdna4mtl4_indirect_threads_to_groups(&aligned, groups));
    assert(groups[0] == 4u && groups[1] == 4u && groups[2] == 2u);

    const rdna4mtl4_dispatch_threads_indirect_args unaligned = {{65, 1, 0}, {16, 8, 1}};
    assert(rdna4mtl4_indirect_threads_to_groups(&unaligned, groups));
    assert(groups[0] == 5u && groups[1] == 1u && groups[2] == 0u);

    const rdna4mtl4_dispatch_threads_indirect_args zero_local = {{64, 32, 1}, {16, 0, 1}};
    assert(!rdna4mtl4_indirect_threads_to_groups(&zero_local, groups));

    const rdna4mtl4_dispatch_threads_indirect_args max_grid = {{UINT32_MAX, UINT32_MAX, 1u}, {1u, 64u, 32u}};
    assert(rdna4mtl4_indirect_threads_to_groups(&max_grid, groups));
    assert(groups[0] == UINT32_MAX && groups[1] == 67108864u && groups[2] == 1u);

    /* Private indirect dispatch 1-thread compute helper shader ABI + SPIR-V 1.6 magic. */
    assert(sizeof(rdna4mtl4_indirect_threads_pc_t) == 32u);
    assert(offsetof(rdna4mtl4_indirect_threads_pc_t, src_addr) == 0u);
    assert(offsetof(rdna4mtl4_indirect_threads_pc_t, dst_addr) == 8u);
    assert(offsetof(rdna4mtl4_indirect_threads_pc_t, local_override) == 16u);
    assert(sizeof(rdna4mtl4_spv_indirect_threads) / sizeof(uint32_t) > 16u);
    assert(rdna4mtl4_spv_indirect_threads[0] == 0x07230203u);
    assert(rdna4mtl4_spv_indirect_threads[1] == 0x00010600u);
}

static void test_ext_wait_list_and_ioaccel_publish_policy(void) {
    /* 1. External timeline wait deduplication, max-value coalescing, stage ORing, and overflow. */
    rdna4mtl4_ext_wait_list wl;
    memset(&wl, 0, sizeof(wl));
    /* Zero/null entries are ignored without occupying slots. */
    assert(rdna4mtl4_ext_wait_add(&wl, VK_NULL_HANDLE, 5ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, false));
    assert(rdna4mtl4_ext_wait_add(&wl, (VkSemaphore)(uintptr_t)0x101u, 0ull, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, false));
    assert(wl.count == 0u);

    const VkSemaphore s1 = (VkSemaphore)(uintptr_t)0x101u;
    const VkSemaphore s2 = (VkSemaphore)(uintptr_t)0x202u;
    assert(rdna4mtl4_ext_wait_add(&wl, s1, 4ull, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, false));
    assert(rdna4mtl4_ext_wait_add(&wl, s1, 2ull, VK_PIPELINE_STAGE_TRANSFER_BIT, false));
    assert(rdna4mtl4_ext_wait_add(&wl, s1, 9ull, 0u, false));
    assert(wl.count == 1u);
    assert(wl.sems[0] == s1 && wl.vals[0] == 9ull);
    assert((wl.stages[0] & VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT) != 0u);
    assert((wl.stages[0] & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0u);
    assert((wl.stages[0] & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0u);

    /* Compute queue wait stage strips graphics-only bits and falls back to compute|transfer if emptied. */
    assert(rdna4mtl4_ext_wait_add(&wl, s2, 3ull,
                                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  true));
    assert(wl.count == 2u);
    assert(wl.stages[1] == (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT));

    /* Fill to exact RDNA4MTL4_MAX_EXT_WAITS capacity, then verify distinct overflow returns false
     * while updating an already-present semaphore still succeeds. */
    for (uint32_t i = wl.count; i < RDNA4MTL4_MAX_EXT_WAITS; ++i) {
        const VkSemaphore si = (VkSemaphore)(uintptr_t)(0x1000u + i);
        assert(rdna4mtl4_ext_wait_add(&wl, si, (uint64_t)(i + 1u), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, false));
    }
    assert(wl.count == RDNA4MTL4_MAX_EXT_WAITS);
    assert(rdna4mtl4_ext_wait_add(&wl, s1, 12ull, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, false));
    assert(wl.vals[0] == 12ull);
    assert(!rdna4mtl4_ext_wait_add(&wl, (VkSemaphore)(uintptr_t)0x9999u, 1ull,
                                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, false));

    /* 2. Metal 4 IOAccel shared-VRAM write publish state transitions (submit vs retire fallback). */
    /* Normal path with exported queue timeline syncobj: publish at submit, skip redundant retire publish. */
    assert(rdna4mtl4_ioaccel_publish_on_submit(true, false, 42u, 7ull));
    assert(!rdna4mtl4_ioaccel_publish_on_submit(true, true, 42u, 7ull));
    assert(!rdna4mtl4_ioaccel_publish_on_retire(true, true, true));

    /* Fallback path without timeline syncobj (or if submit publish failed): skip submit, publish on ok retire. */
    assert(!rdna4mtl4_ioaccel_publish_on_submit(true, false, 0u, 7ull));
    assert(!rdna4mtl4_ioaccel_publish_on_submit(true, false, 42u, 0ull));
    assert(rdna4mtl4_ioaccel_publish_on_retire(true, false, true));
    /* Faulted recording never publishes dirty write to kernel. */
    assert(!rdna4mtl4_ioaccel_publish_on_retire(true, false, false));
    /* No written ioaccel_vram textures: never publishes. */
    assert(!rdna4mtl4_ioaccel_publish_on_submit(false, false, 42u, 7ull));
    assert(!rdna4mtl4_ioaccel_publish_on_retire(false, false, true));
}

static void test_fault_stops_queue(void) {
    assert(!rdna4mtl4_fault_stops_queue(VK_SUCCESS, true));
    assert(rdna4mtl4_fault_stops_queue(VK_ERROR_DEVICE_LOST, false));
    assert(rdna4mtl4_fault_stops_queue(VK_ERROR_DEVICE_LOST, true));
    assert(!rdna4mtl4_fault_stops_queue(VK_TIMEOUT, false));
    assert(!rdna4mtl4_fault_stops_queue(VK_ERROR_UNKNOWN, false));
    assert(!rdna4mtl4_fault_stops_queue(VK_ERROR_OUT_OF_HOST_MEMORY, true));
    assert(!rdna4mtl4_fault_stops_queue(VK_ERROR_OUT_OF_DEVICE_MEMORY, true));
    assert(rdna4mtl4_fault_stops_queue(VK_ERROR_UNKNOWN, true));
}

int main(void) {
    test_fault_stops_queue();
    test_reset_does_not_recycle_live_buffers();
    test_reset_invalidates_old_recordings_only_in_its_pool();
    test_one_command_buffer_records_every_frame_in_flight();
    test_address_range_must_fit_one_registered_buffer();
    test_barrier_scopes_cover_compute_copy_and_render_writes();
    test_execution_barrier_and_unavailable_stages();
    test_argument_table_keeps_binding_banks_and_bounds();
    test_argument_table_distinguishes_unset_from_explicit_nil();
    test_narrow_compute_barrier_mask_table();
    test_encoder_family_and_segment_routing();
    test_fence_batch_dependency_plan();
    test_surface_inflight_tracker();
    test_suspending_resuming_render_pass_chains();
    test_placement_sparse_buffer_and_page_rules();
    test_indirect_threads_dispatch_helper();
    test_ext_wait_list_and_ioaccel_publish_policy();
    puts("Metal 4 allocator, address lookup, stage barriers, segment routing, argument tables, batch fences, surface tracking, Suspending/Resuming chains, placement-sparse, indirect dispatch, and IOAccel sync/publish passed");
    return 0;
}
