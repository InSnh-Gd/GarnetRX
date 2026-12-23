/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m4a_features.cpp - Host ASan+UBSan regression & randomized fuzz
 * suite for pure-native GFX12 runtime modules:
 *  1. gm_native_mesh_tess: dynamic per-SE ring layout across all 6 RDNA 4 SKUs,
 *     Metal 512 -> GFX12 NGG 256 split planner, PM4 emitters & strict validator
 *  2. gm_native_tile: MTLTileRenderPipelineDescriptor & imageblock 64 KiB LDS
 *     budget planner, PARTIAL_TG_EN=0 dispatch PM4 & gm_native_hazard barriers
 *  3. gm_native_sparse_prt: 16/64 KiB SW_64KB_2D/3D tile geometry & mip-tail
 *     calculator, atomic AMDGPU_VA_OP_{MAP,REPLACE,CLEAR}+PRT batch planner &
 *     GL2/UTCL2 VM-invalidate hazard flags.
 */
#include "native/gm_native_mesh_tess.h"
#include "native/gm_native_sparse_prt.h"
#include "native/gm_native_tile.h"
#include "rdna4_emu_types.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

#define EXPECT(cond, msg)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));                 \
            ++g_fail;                                                                              \
            return;                                                                                \
        }                                                                                          \
    } while (0)

struct SplitMix64 {
    uint64_t state;
    explicit SplitMix64(uint64_t seed) : state(seed) {}

    uint64_t next_u64() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31u);
    }

    uint32_t next_u32() { return static_cast<uint32_t>(next_u64()); }
    uint32_t range(uint32_t lo, uint32_t hi) {
        return lo + (next_u32() % (hi - lo + 1u));
    }
};

gm_native_gpu_profile_t profile_from_emu_sku(rdna4_sku_id_t sku_id) {
    const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
    gm_native_gpu_profile_t prof = {};
    if (!sku)
        return prof;
    const uint32_t gc_ver = (static_cast<uint32_t>(sku->gc_major) << 16u) |
                            (static_cast<uint32_t>(sku->gc_minor) << 8u) |
                            static_cast<uint32_t>(sku->gc_rev);
    gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total);
    return prof;
}

/* =========================================================================
 * 1. Mesh & Tessellation Tests
 * ========================================================================= */

void test_mesh_tess_rings_all_6_skus() {
    using namespace gm::native;
    uint32_t navi44_tf_bytes = 0u;
    uint32_t navi48_tf_bytes = 0u;
    uint32_t navi44_offchip = 0u;
    uint32_t navi48_offchip = 0u;

    for (int s = 0; s < RDNA4_SKU_COUNT; ++s) {
        const auto sku_id = static_cast<rdna4_sku_id_t>(s);
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(sku_id);
        EXPECT(sku != nullptr, "emu SKU profile must exist");
        gm_native_gpu_profile_t prof = profile_from_emu_sku(sku_id);
        EXPECT(prof.is_gfx12, "SKU profile must be GFX12");

        MeshTessRingLayoutRequest req{};
        req.task_ring_entries = 1024u;
        req.max_payload_bytes = 16384u;
        req.small_bar = sku->small_bar;
        req.vram_total_bytes = sku->vram_total_bytes;

        MeshTessRingLayout lay{};
        std::string err;
        EXPECT(derive_mesh_tess_ring_layout(&prof, req, lay, &err) == MeshTessStatus::Ok,
               "derive_mesh_tess_ring_layout must succeed across all 6 RDNA 4 SKUs");
        EXPECT(lay.valid, "ring layout valid");
        EXPECT(lay.num_se == sku->num_se, "ring layout num_se matches SKU");
        EXPECT(lay.num_cu == sku->num_cu_total, "ring layout num_cu matches SKU");
        EXPECT(lay.ge_rings.valid, "GE rings valid");
        EXPECT(lay.tess_factor_total_bytes == lay.tess_factor_bytes_per_se * sku->num_se,
               "tess factor ring scales linearly with SKU SE count");
        EXPECT(lay.tess_factor_ring_size_reg == lay.tess_factor_bytes_per_se / 4u,
               "VGT_TF_RING_SIZE matches per-SE dwords");
        EXPECT(lay.task_payload_ring_bytes == 1024ull * 16384ull,
               "task payload ring matches entries * 16 KiB");
        EXPECT((lay.task_payload_ring_offset & (kMeshRingAlignBytes - 1ull)) == 0ull,
               "task payload ring 64 KiB aligned");
        EXPECT((lay.tess_offchip_offset & (kMeshRingAlignBytes - 1ull)) == 0ull,
               "tess offchip ring 64 KiB aligned");

        if (sku->is_navi48) {
            navi48_tf_bytes = lay.tess_factor_total_bytes;
            navi48_offchip = lay.tess_offchip_buffers;
        } else {
            navi44_tf_bytes = lay.tess_factor_total_bytes;
            navi44_offchip = lay.tess_offchip_buffers;
        }
    }

    EXPECT(navi44_tf_bytes > 0u && navi48_tf_bytes == navi44_tf_bytes * 2u,
           "Navi 48 (4 SE) tess factor ring must be 2x Navi 44 (2 SE)");
    EXPECT(navi48_offchip == navi44_offchip * 2u,
           "Navi 48 (64 CU) offchip buffers must scale dynamically vs Navi 44 (32 CU)");

    /* Fail-closed checks on bad ring requests / non-GFX12 profile. */
    gm_native_gpu_profile_t bad_prof{};
    MeshTessRingLayoutRequest req{};
    MeshTessRingLayout lay{};
    EXPECT(derive_mesh_tess_ring_layout(&bad_prof, req, lay) == MeshTessStatus::UnsupportedGpu,
           "non-GFX12 profile rejected");

    gm_native_gpu_profile_t ok_prof = profile_from_emu_sku(RDNA4_SKU_NAVI44_FULL_BAR);
    req.task_ring_entries = 1000u; /* Not power of 2 */
    EXPECT(derive_mesh_tess_ring_layout(&ok_prof, req, lay) == MeshTessStatus::InvalidArg,
           "non-pow2 task_ring_entries rejected");
    req.task_ring_entries = 1024u;
    req.max_payload_bytes = 16384u + 16u; /* > 16 KiB */
    EXPECT(derive_mesh_tess_ring_layout(&ok_prof, req, lay) == MeshTessStatus::PayloadOverflow,
           "payload > 16 KiB rejected");
    req.max_payload_bytes = 24u; /* Not 16B aligned */
    EXPECT(derive_mesh_tess_ring_layout(&ok_prof, req, lay) == MeshTessStatus::PayloadOverflow,
           "misaligned payload rejected");

    ++g_pass;
}

void test_mesh_512_to_256_split_and_bounds() {
    using namespace gm::native;
    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI48_16G_FULL_BAR);

    /* Case A: <= 256 primitives & <= 256 vertices -> native single-pass NGG (split_factor == 1). */
    MeshDispatchPlanRequest req{};
    req.has_object_stage = true;
    req.object_threads[0] = 32u; req.object_threads[1] = 1u; req.object_threads[2] = 1u;
    req.mesh_threads[0] = 128u;  req.mesh_threads[1] = 1u;   req.mesh_threads[2] = 1u;
    req.grid_dims[0] = 64u;      req.grid_dims[1] = 4u;      req.grid_dims[2] = 1u;
    req.payload_bytes = 16384u;
    req.max_output_vertices = 256u;
    req.max_output_primitives = 256u;
    req.mesh_lds_bytes = 32768u;
    req.topology = MeshOutputTopology::Triangle;

    MeshDispatchPlan plan{};
    EXPECT(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok, "256/256 plan succeeds");
    EXPECT(plan.split_factor == 1u && !plan.uses_ngg_split_emulation, "256/256 uses single pass");
    EXPECT(plan.hw_max_prims_per_subgroup == 256u && plan.hw_max_verts_per_subgroup == 256u,
           "hw caps exact 256");
    EXPECT(plan.ge_max_output_per_subgroup == 256u, "GE_MAX_OUTPUT_PER_SUBGROUP == 256");

    /* Case B: Metal 512 primitives / 256 verts -> 2-pass GFX12 NGG split (each pass <= 256). */
    req.max_output_primitives = 512u;
    req.max_output_vertices = 256u;
    EXPECT(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok, "512 prim / 256 vert split succeeds");
    EXPECT(plan.split_factor == 2u && plan.uses_ngg_split_emulation, "512 prim activates 2-pass split");
    EXPECT(plan.subpasses[0].prim_count == 256u && plan.subpasses[1].prim_count == 256u,
           "512 prims split into 256 + 256");
    EXPECT(plan.subpasses[0].vert_count == 256u && plan.subpasses[1].vert_count == 256u,
           "256 verts stay intact in both primitive subpasses");
    EXPECT(plan.hw_max_prims_per_subgroup <= 256u && plan.hw_max_verts_per_subgroup <= 256u,
           "each subpass strictly <= 256");
    EXPECT(plan.ge_max_output_per_subgroup <= 256u, "GE_MAX_OUTPUT_PER_SUBGROUP <= 256");
    EXPECT(plan.total_mesh_lds_bytes == 32768u + kMeshSplitEmulationScratchBytes,
           "split emulation accounts for LDS scratch");

    /* Case C: Boundary 257 primitives (odd split -> 129 + 128). */
    req.max_output_primitives = 257u;
    req.max_output_vertices = 256u;
    EXPECT(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok, "257 prim split succeeds");
    EXPECT(plan.split_factor == 2u, "257 prim requires split_factor == 2");
    EXPECT(plan.subpasses[0].prim_count + plan.subpasses[1].prim_count == 257u,
           "odd split preserves total primitive count");

    /* Fail-closed bounds tests. */
    MeshDispatchPlanRequest bad = req;
    bad.max_output_primitives = 513u;
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::PrimitiveCountOverflow,
           "513 prims rejected fail-closed");

    bad = req;
    bad.max_output_vertices = 513u;
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::VertexCountOverflow,
           "513 verts rejected fail-closed");

    bad = req;
    bad.payload_bytes = 16384u + 16u;
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::PayloadOverflow,
           "payload > 16 KiB rejected fail-closed");

    bad = req;
    bad.mesh_threads[0] = 32u; bad.mesh_threads[1] = 33u; bad.mesh_threads[2] = 1u; /* 1056 > 1024 */
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::ThreadgroupOutOfBounds,
           "mesh threadgroup > 1024 rejected fail-closed");

    bad = req;
    bad.object_threads[0] = 64u; bad.object_threads[1] = 32u; bad.object_threads[2] = 1u; /* 2048 */
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::ThreadgroupOutOfBounds,
           "object threadgroup > 1024 rejected fail-closed");

    bad = req;
    bad.grid_dims[0] = 65536u;
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::GridOutOfBounds,
           "grid axis > 65535 rejected fail-closed");

    bad = req;
    bad.mesh_lds_bytes = 65536u; /* + 4 KiB split scratch > 64 KiB */
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::LdsBudgetExceeded,
           "mesh LDS + split scratch > 64 KiB rejected fail-closed");

    bad = req;
    bad.max_output_vertices = 2u; /* Triangle needs >= 3 verts */
    bad.max_output_primitives = 1u;
    EXPECT(plan_mesh_dispatch(&prof, bad, plan) == MeshTessStatus::InvalidTopology,
           "triangle mesh with <3 verts rejected fail-closed");

    ++g_pass;
}

void test_mesh_tess_pm4_emit_and_validate() {
    using namespace gm::native;
    gm_native_gpu_profile_t prof = profile_from_emu_sku(RDNA4_SKU_NAVI48_32G_FULL_BAR);

    MeshTessRingLayoutRequest rreq{};
    MeshTessRingLayout rings{};
    EXPECT(derive_mesh_tess_ring_layout(&prof, rreq, rings) == MeshTessStatus::Ok, "rings ok");

    TessPipelineConfig tcfg{};
    tcfg.domain = TessDomain::Quad;
    tcfg.partition_mode = TessPartitionMode::FractionalEven;
    tcfg.output_winding = TessOutputWinding::TriangleCcw;
    tcfg.input_control_points = 4u;
    tcfg.output_control_points = 4u;
    tcfg.min_tess_factor = 1.0f;
    tcfg.max_tess_factor = 32.0f;
    TessEncodedRegs tregs{};
    EXPECT(encode_tess_pipeline_regs(&prof, tcfg, tregs) == MeshTessStatus::Ok, "tess encode ok");

    /* Fail-closed tess config tests */
    TessPipelineConfig bad_tcfg = tcfg;
    bad_tcfg.domain = TessDomain::Isoline;
    bad_tcfg.output_winding = TessOutputWinding::TriangleCw;
    TessEncodedRegs dummy_regs{};
    EXPECT(encode_tess_pipeline_regs(&prof, bad_tcfg, dummy_regs) == MeshTessStatus::InvalidTessConfig,
           "isoline + triangle winding rejected");
    bad_tcfg = tcfg;
    bad_tcfg.max_tess_factor = 65.0f;
    EXPECT(encode_tess_pipeline_regs(&prof, bad_tcfg, dummy_regs) == MeshTessStatus::InvalidTessConfig,
           "tess factor > 64 rejected");

    MeshDispatchPlanRequest mreq{};
    mreq.has_object_stage = true;
    mreq.object_threads[0] = 32u; mreq.object_threads[1] = 1u; mreq.object_threads[2] = 1u;
    mreq.mesh_threads[0] = 64u;   mreq.mesh_threads[1] = 1u;   mreq.mesh_threads[2] = 1u;
    mreq.grid_dims[0] = 16u;      mreq.grid_dims[1] = 8u;      mreq.grid_dims[2] = 1u;
    mreq.payload_bytes = 4096u;
    mreq.max_output_vertices = 256u;
    mreq.max_output_primitives = 400u; /* split_factor = 2 */
    mreq.topology = MeshOutputTopology::Triangle;
    MeshDispatchPlan mplan{};
    EXPECT(plan_mesh_dispatch(&prof, mreq, mplan) == MeshTessStatus::Ok, "mesh plan ok");
    EXPECT(mplan.split_factor == 2u, "400 prims => split_factor 2");

    std::vector<uint32_t> ib_buf(1024u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    EXPECT(gm_native_gfx_ib_chain_add_chunk(&chain, ib_buf.data(), 0x0000000100000000ull,
                                            static_cast<uint32_t>(ib_buf.size())),
           "add IB chunk");

    /* Emit tess ring setup + tess pipeline + mesh state + taskmesh + direct + indirect multi. */
    EXPECT(emit_tess_ring_setup_pm4(&chain, rings, 0x0000000200000000ull) == MeshTessStatus::Ok,
           "emit tess rings ok");
    EXPECT(emit_tess_pipeline_pm4(&chain, tregs) == MeshTessStatus::Ok, "emit tess pipeline ok");
    EXPECT(emit_mesh_state_pm4(&chain, mplan) == MeshTessStatus::Ok, "emit mesh state ok");

    MeshTaskGfxDispatchDesc tdesc{};
    tdesc.ring_entry_user_sgpr = 2u;
    tdesc.xyz_dim_user_sgpr = 3u;
    EXPECT(emit_dispatch_taskmesh_gfx_pm4(&chain, mplan, tdesc) == MeshTessStatus::Ok,
           "emit DISPATCH_TASKMESH_GFX ok");

    EXPECT(emit_dispatch_mesh_direct_pm4(&chain, mplan) == MeshTessStatus::Ok,
           "emit DISPATCH_MESH_DIRECT ok");

    MeshIndirectMultiDesc idesc{};
    idesc.indirect_buffer_va = 0x0000000300000000ull;
    idesc.data_offset = 16u;
    idesc.draw_count = 128u;
    idesc.stride_bytes = 16u;
    idesc.draw_index_enable = true;
    idesc.count_indirect_enable = true;
    idesc.count_buffer_va = 0x0000000300010000ull;
    EXPECT(emit_dispatch_mesh_indirect_multi_pm4(&chain, mplan, idesc) == MeshTessStatus::Ok,
           "emit DISPATCH_MESH_INDIRECT_MULTI ok");

    const uint32_t len_dw = chain.chunks[0].len_dw;
    EXPECT(len_dw > 0u, "emitted non-empty PM4 stream");

    MeshTessPm4ValidationResult val = validate_mesh_tess_pm4(ib_buf.data(), len_dw);
    EXPECT(val.valid && val.status == MeshTessStatus::Ok, "PM4 stream passes strict validator");
    EXPECT(val.saw_vgt_tf_param && val.last_vgt_tf_param == tregs.vgt_tf_param, "VGT_TF_PARAM parsed");
    EXPECT(val.saw_ge_max_output && val.last_ge_max_output <= 256u, "GE_MAX_OUTPUT <= 256");
    EXPECT(val.saw_vgt_tf_ring_size && val.last_vgt_tf_ring_size == rings.tess_factor_ring_size_reg,
           "VGT_TF_RING_SIZE parsed");
    EXPECT(val.saw_vgt_tf_memory_base && val.saw_vgt_hs_offchip_param, "tess ring base/offchip parsed");
    EXPECT(val.taskmesh_gfx_pkts == 2u, "2-pass split emitted 2 DISPATCH_TASKMESH_GFX packets");
    EXPECT(val.mesh_direct_pkts == 2u, "2-pass split emitted 2 DISPATCH_MESH_DIRECT packets");
    EXPECT(val.mesh_indirect_multi_pkts == 2u && val.set_base_pkts == 2u,
           "2-pass split emitted 2 SET_BASE + DISPATCH_MESH_INDIRECT_MULTI pairs");

    /* Negative PM4 validator tampering checks:
     * 1. Tamper GE_MAX_OUTPUT_PER_SUBGROUP to 300 (> 256) -> rejected fail-closed. */
    std::vector<uint32_t> bad_ib = {
        gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, 1u),
        gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP),
        300u,
    };
    EXPECT(validate_mesh_tess_pm4(bad_ib.data(), static_cast<uint32_t>(bad_ib.size())).status ==
           MeshTessStatus::PrimitiveCountOverflow,
           "validator rejects GE_MAX_OUTPUT_PER_SUBGROUP > 256");

    /* 2. Inject SPIR-V magic constructed dynamically (never literal in test rodata) -> rejected. */
    const volatile uint32_t spv_xor = 0x5A5A5A5Au;
    std::vector<uint32_t> spv_ib(ib_buf.begin(), ib_buf.begin() + len_dw);
    spv_ib.push_back(0x5D795859u ^ spv_xor);
    EXPECT(validate_mesh_tess_pm4(spv_ib.data(), static_cast<uint32_t>(spv_ib.size())).status ==
           MeshTessStatus::ForbiddenSpirvMagic,
           "validator rejects forbidden SPIR-V magic");

    /* 3. Misaligned tess_factor_ring_va & non-canonical indirect VA rejected. */
    EXPECT(emit_tess_ring_setup_pm4(&chain, rings, 0x0000000200000040ull) == MeshTessStatus::MisalignedAddress,
           "misaligned tess ring VA rejected");
    MeshIndirectMultiDesc bad_idesc = idesc;
    bad_idesc.indirect_buffer_va = 0x00FF000000000000ull; /* Non-canonical 48-bit */
    EXPECT(emit_dispatch_mesh_indirect_multi_pm4(&chain, mplan, bad_idesc) ==
           MeshTessStatus::NonCanonicalAddress,
           "non-canonical indirect VA rejected");

    ++g_pass;
}

/* =========================================================================
 * 2. Tile & Imageblock Tests
 * ========================================================================= */

void test_tile_imageblock_budget_and_validation() {
    using namespace gm::native;
    TileImageblockLayout lay{};

    /* Valid 16x16, 32x16, 32x32 combinations. */
    EXPECT(plan_tile_imageblock_layout(16u, 16u, 1u, 16u, 4096u, lay) == TileStatus::Ok,
           "16x16 1x 16B/sample + 4KiB tgmem ok");
    EXPECT(lay.tile_imageblock_bytes == 4096u && lay.total_lds_bytes == 8192u && lay.lds_blocks == 16u,
           "16x16 LDS accounting exact");

    /* Imageblock stride alignment: 12 bytes -> aligned up to 16 bytes. */
    EXPECT(plan_tile_imageblock_layout(32u, 16u, 2u, 12u, 0u, lay) == TileStatus::Ok,
           "32x16 2x 12B->16B ok");
    EXPECT(lay.aligned_bytes_per_sample == 16u && lay.tile_imageblock_bytes == 16384u,
           "stride aligned up to 16B");

    /* Exact 64 KiB boundary: 32x32 * 4x * 16B = 65536 B (exact fit with 0 tgmem). */
    EXPECT(plan_tile_imageblock_layout(32u, 32u, 4u, 16u, 0u, lay) == TileStatus::Ok,
           "exact 65536 B LDS budget passes");
    EXPECT(lay.total_lds_bytes == 65536u && lay.lds_blocks == 128u, "128 LDS blocks exact");

    /* 64 KiB + 16 B overflow -> MUST fail closed! */
    EXPECT(plan_tile_imageblock_layout(32u, 32u, 4u, 16u, 16u, lay) == TileStatus::LdsBudgetExceeded,
           "65536 + 16 B exceeds GFX12 64 KiB LDS budget fail-closed");

    /* 32x32 * 8x * 16B = 131072 B -> MUST fail closed! */
    EXPECT(plan_tile_imageblock_layout(32u, 32u, 8u, 16u, 0u, lay) == TileStatus::LdsBudgetExceeded,
           "128 KiB imageblock rejected fail-closed");

    /* Illegal tile dimensions rejected fail-closed. */
    EXPECT(plan_tile_imageblock_layout(8u, 8u, 1u, 16u, 0u, lay) == TileStatus::InvalidTileSize,
           "8x8 tile rejected");
    EXPECT(plan_tile_imageblock_layout(16u, 32u, 1u, 16u, 0u, lay) == TileStatus::InvalidTileSize,
           "16x32 tile rejected");
    EXPECT(plan_tile_imageblock_layout(64u, 64u, 1u, 16u, 0u, lay) == TileStatus::InvalidTileSize,
           "64x64 tile rejected");
    EXPECT(plan_tile_imageblock_layout(0u, 16u, 1u, 16u, 0u, lay) == TileStatus::InvalidTileSize,
           "0x16 tile rejected");

    /* Illegal sample counts & unaligned threadgroup memory rejected fail-closed. */
    EXPECT(plan_tile_imageblock_layout(16u, 16u, 0u, 16u, 0u, lay) == TileStatus::InvalidSampleCount,
           "0 samples rejected");
    EXPECT(plan_tile_imageblock_layout(16u, 16u, 3u, 16u, 0u, lay) == TileStatus::InvalidSampleCount,
           "3 samples rejected");
    EXPECT(plan_tile_imageblock_layout(16u, 16u, 16u, 16u, 0u, lay) == TileStatus::InvalidSampleCount,
           "16 samples rejected");
    EXPECT(plan_tile_imageblock_layout(16u, 16u, 1u, 16u, 24u, lay) == TileStatus::InvalidImageblockLayout,
           "unaligned threadgroup_memory_bytes rejected");

    ++g_pass;
}

void test_tile_pm4_emission_hazards_and_all_skus() {
    using namespace gm::native;

    for (int s = 0; s < RDNA4_SKU_COUNT; ++s) {
        gm_native_gpu_profile_t prof = profile_from_emu_sku(static_cast<rdna4_sku_id_t>(s));

        TilePipelineDescriptor desc{};
        desc.tile_width = 32u;
        desc.tile_height = 16u;
        desc.raster_sample_count = 4u;
        desc.imageblock_bytes_per_sample = 16u; /* 32*16*4*16 = 32768 B */
        desc.threadgroup_memory_bytes = 8192u;  /* total = 40960 B = 80 LDS blocks */
        desc.code_va = 0x0000000400010000ull;
        desc.wave_size = 32u;
        desc.num_user_sgprs = 4u;

        TilePipelinePlan plan{};
        EXPECT(plan_tile_pipeline(&prof, desc, plan) == TileStatus::Ok, "tile pipeline plan ok");
        EXPECT(plan.imageblock.total_lds_bytes == 40960u && plan.imageblock.lds_blocks == 80u,
               "40 KiB = 80 LDS blocks");

        /* Pack Stage Binding Table offset 384 and verify metadata. */
        uint8_t st_buf[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES];
        std::memset(st_buf, 0, sizeof(st_buf));
        EXPECT(pack_tile_stage_table_imageblock(st_buf, plan.imageblock) == TileStatus::Ok,
               "stage table imageblock pack ok");
        uint32_t meta[4] = {};
        std::memcpy(meta, st_buf + GM_NATIVE_STAGE_TABLE_IMAGEBLOCK_BASE, sizeof(meta));
        EXPECT(meta[0] == 32u && meta[1] == 16u && meta[2] == 4u && meta[3] == 16u,
               "stage table IMAGEBLOCK_BASE metadata exact");

        std::vector<uint32_t> ib_words(512u, 0u);
        gm_native_compute_ib_t ib{};
        EXPECT(gm_native_ib_init(&ib, ib_words.data(), static_cast<uint32_t>(ib_words.size())),
               "compute IB init");
        gm_native_hazard_tracker_t hazard{};
        gm_native_hazard_init(&hazard, true);
        gm_native_compute_encoder_t enc{};
        EXPECT(gm_native_encoder_init(&enc, &ib, &hazard), "compute encoder init");

        /* Dispatch 1: writes attachment BO 0x1000 (no prior hazard -> 0 barriers). */
        gm_native_bo_access_t acc1 = {0x1000ull, 0ull, 0ull, GM_NATIVE_HAZARD_ACCESS_WRITE};
        TileDispatchRequest dreq{};
        dreq.fb_width = 1920u;
        dreq.fb_height = 1080u;
        dreq.fb_layers = 2u;
        dreq.threads_per_tile[0] = 32u; dreq.threads_per_tile[1] = 16u; dreq.threads_per_tile[2] = 1u;
        dreq.num_user_sgprs = 4u;
        dreq.user_data[0] = 0x1000u;
        dreq.bo_accesses = &acc1;
        dreq.bo_access_count = 1u;

        TileDispatchResult r1{};
        EXPECT(emit_tile_dispatch_pm4(&enc, plan, dreq, r1) == TileStatus::Ok, "dispatch 1 ok");
        EXPECT(r1.tile_groups[0] == 60u && r1.tile_groups[1] == 68u && r1.tile_groups[2] == 2u,
               "1920x1080x2 / 32x16 = 60x68x2 tile groups");
        EXPECT((r1.initiator_word & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u, "PARTIAL_TG_EN == 0");
        EXPECT(!r1.barrier_emitted, "first dispatch has no hazard barrier");

        /* Dispatch 2: reads independent BO 0x2000 (no hazard -> elided). */
        gm_native_bo_access_t acc2 = {0x2000ull, 0ull, 0ull, GM_NATIVE_HAZARD_ACCESS_READ};
        dreq.bo_accesses = &acc2;
        TileDispatchResult r2{};
        EXPECT(emit_tile_dispatch_pm4(&enc, plan, dreq, r2) == TileStatus::Ok, "dispatch 2 ok");
        EXPECT(!r2.barrier_emitted, "independent tile dispatch elides barrier");

        /* Dispatch 3: RAW read of BO 0x1000 -> gm_native_hazard emits L0 coherent barrier (0x180). */
        gm_native_bo_access_t acc3 = {0x1000ull, 0ull, 0ull, GM_NATIVE_HAZARD_ACCESS_READ};
        dreq.bo_accesses = &acc3;
        TileDispatchResult r3{};
        EXPECT(emit_tile_dispatch_pm4(&enc, plan, dreq, r3) == TileStatus::Ok, "dispatch 3 ok");
        EXPECT(r3.barrier_emitted && r3.hazard_action == GM_NATIVE_HAZARD_L0_COHERENT,
               "RAW hazard emits L0 coherent barrier");

        /* Dispatch 4: explicit threadgroup_imageblock barrier forced even without BO conflict. */
        dreq.bo_accesses = &acc2;
        dreq.require_imageblock_barrier = true;
        TileDispatchResult r4{};
        EXPECT(emit_tile_dispatch_pm4(&enc, plan, dreq, r4) == TileStatus::Ok, "dispatch 4 ok");
        EXPECT(r4.barrier_emitted && r4.hazard_action == GM_NATIVE_HAZARD_L0_COHERENT,
               "explicit threadgroup_imageblock barrier emitted");

        /* Fail-closed: PARTIAL_TG_EN request strictly rejected. */
        dreq.partial_tg_requested = true;
        TileDispatchResult rbad{};
        EXPECT(emit_tile_dispatch_pm4(&enc, plan, dreq, rbad) == TileStatus::PartialTgForbidden,
               "PARTIAL_TG_EN request rejected fail-closed");

        /* Validate emitted PM4 stream. */
        TilePm4ValidationResult v = validate_tile_dispatch_pm4(ib_words.data(), ib.len_dw);
        EXPECT(v.valid && v.status == TileStatus::Ok, "tile PM4 stream valid");
        EXPECT(v.dispatch_direct_pkts == 4u, "4 tile DISPATCH_DIRECT packets");
        EXPECT(v.saw_rsrc1 && v.saw_rsrc2 && v.last_lds_blocks == 80u, "RSRC1/2 + 80 LDS blocks verified");
        EXPECT(v.l0_barrier_pkts == 2u, "2 L0 coherent barriers verified");
        EXPECT((v.last_initiator & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u, "validated PARTIAL_TG_EN == 0");
    }

    /* Negative PM4 validator tampering checks:
     * 1. PARTIAL_TG_EN=1 in DISPATCH_DIRECT -> rejected. */
    std::vector<uint32_t> bad_ptg = {
        gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u),
        4u, 4u, 1u,
        GM_NATIVE_DISP_INITIATOR_W32 | GM_NATIVE_DISP_PARTIAL_TG_EN,
    };
    EXPECT(validate_tile_dispatch_pm4(bad_ptg.data(), static_cast<uint32_t>(bad_ptg.size())).status ==
           TileStatus::PartialTgForbidden,
           "validator rejects PARTIAL_TG_EN=1");

    /* 2. LDS_SIZE > 128 blocks in COMPUTE_PGM_RSRC2 -> rejected. */
    std::vector<uint32_t> bad_lds = {
        gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_SET_SH_REG, 1u),
        gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B84C_COMPUTE_PGM_RSRC2),
        (129u << 15u),
    };
    EXPECT(validate_tile_dispatch_pm4(bad_lds.data(), static_cast<uint32_t>(bad_lds.size())).status ==
           TileStatus::LdsBudgetExceeded,
           "validator rejects RSRC2 LDS > 64 KiB");

    ++g_pass;
}

/* =========================================================================
 * 3. Sparse PRT & MTLHeap Page-Table Manager Tests
 * ========================================================================= */

void test_sparse_prt_geometry_and_mip_tail() {
    using namespace gm::native;

    /* 64 KiB RGBA8 2D 1024x1024 with 11 mips:
     * tile = 128x128x1 -> mip0: 8x8=64, mip1(512): 4x4=16, mip2(256): 2x2=4, mip3(128): 1x1=1,
     * mip4(64 < 128): firstMipInTail = 4! */
    SparseTextureDesc d64{};
    d64.texture_type = TextureType::Tex2D;
    d64.pixel_format = PixelFormat::RGBA8Unorm;
    d64.page_size = SparsePageSize::Size64KiB;
    d64.width = 1024u; d64.height = 1024u; d64.depth = 1u;
    d64.mipmap_levels = 11u; d64.array_length = 1u; d64.sample_count = 1u;

    SparseTextureLayout l64{};
    EXPECT(compute_sparse_texture_layout(d64, l64) == SparsePrtStatus::Ok, "64K RGBA8 layout ok");
    EXPECT(l64.tile_width_px == 128u && l64.tile_height_px == 128u && l64.tile_depth_px == 1u,
           "64K RGBA8 tile is 128x128x1");
    EXPECT(l64.swizzle_mode == kAddr3_64KB_2D, "SW_64KB_2D swizzle mode");
    EXPECT(l64.first_mip_in_tail == 4u, "firstMipInTail == 4");
    EXPECT(l64.levels[0].tile_count == 64u && l64.levels[1].tile_count == 16u &&
           l64.levels[2].tile_count == 4u && l64.levels[3].tile_count == 1u,
           "per-level tile counts exact");
    EXPECT(l64.tiles_per_slice == 85u && l64.total_addressable_tiles == 85u, "85 non-tail tiles");
    EXPECT(l64.tail_size_in_bytes == 65536u && l64.tail_pages_per_slice == 1u, "mip tail == 1x64 KiB page");

    /* 16 KiB RGBA8 2D 1024x1024 with 11 mips:
     * tile = 64x64x1 -> mip0..4 non-tail, mip5(32 < 64) -> firstMipInTail = 5! */
    SparseTextureDesc d16 = d64;
    d16.page_size = SparsePageSize::Size16KiB;
    SparseTextureLayout l16{};
    EXPECT(compute_sparse_texture_layout(d16, l16) == SparsePrtStatus::Ok, "16K RGBA8 layout ok");
    EXPECT(l16.tile_width_px == 64u && l16.tile_height_px == 64u && l16.tile_depth_px == 1u,
           "16K RGBA8 tile is 64x64x1");
    EXPECT(l16.first_mip_in_tail == 5u, "16K firstMipInTail == 5");
    EXPECT(l16.tail_size_in_bytes == 16384u && l16.tail_pages_per_slice == 1u, "16K tail == 1x16 KiB");

    /* BC7 64 KiB (256x256x1 pixels = 64x64 blocks * 16B = 64 KiB) & 16 KiB (128x128x1). */
    SparseTextureDesc dbc = d64;
    dbc.pixel_format = PixelFormat::BC7_RGBAUnorm;
    SparseTextureLayout lbc{};
    EXPECT(compute_sparse_texture_layout(dbc, lbc) == SparsePrtStatus::Ok, "64K BC7 layout ok");
    EXPECT(lbc.tile_width_px == 256u && lbc.tile_height_px == 256u && lbc.first_mip_in_tail == 3u,
           "BC7 64K tile 256x256, firstMipInTail == 3");

    /* 3D R32Float 64 KiB (32x32x16) and 16 KiB (16x32x8). */
    SparseTextureDesc d3d{};
    d3d.texture_type = TextureType::Tex3D;
    d3d.pixel_format = PixelFormat::R32Float;
    d3d.page_size = SparsePageSize::Size64KiB;
    d3d.width = 128u; d3d.height = 128u; d3d.depth = 64u;
    d3d.mipmap_levels = 4u; d3d.array_length = 1u; d3d.sample_count = 1u;
    SparseTextureLayout l3d{};
    EXPECT(compute_sparse_texture_layout(d3d, l3d) == SparsePrtStatus::Ok, "3D 64K layout ok");
    EXPECT(l3d.swizzle_mode == kAddr3_64KB_3D && l3d.tile_width_px == 32u &&
           l3d.tile_height_px == 32u && l3d.tile_depth_px == 16u && l3d.first_mip_in_tail == 3u,
           "3D 64K geometry exact");

    /* Fail-closed checks: unsupported page size, BC + MSAA, 1D sparse. */
    SparseTextureDesc bad = d64;
    bad.page_size = SparsePageSize::Invalid;
    EXPECT(compute_sparse_texture_layout(bad, l64) == SparsePrtStatus::UnsupportedPageSize,
           "invalid page size rejected");
    bad = dbc;
    bad.texture_type = TextureType::Tex2DMultisample;
    bad.mipmap_levels = 1u;
    bad.sample_count = 4u;
    EXPECT(compute_sparse_texture_layout(bad, l64) == SparsePrtStatus::UnsupportedFormat,
           "BC + MSAA rejected");
    bad = d64;
    bad.texture_type = TextureType::Tex1D;
    EXPECT(compute_sparse_texture_layout(bad, l64) == SparsePrtStatus::UnsupportedTexture,
           "1D sparse texture rejected");

    ++g_pass;
}

void test_sparse_prt_page_table_ops_and_atomicity() {
    using namespace gm::native;

    SparseTextureDesc desc{};
    desc.texture_type = TextureType::Tex2DArray;
    desc.pixel_format = PixelFormat::RGBA8Unorm;
    desc.page_size = SparsePageSize::Size64KiB;
    desc.width = 512u; desc.height = 512u; desc.depth = 1u;
    desc.mipmap_levels = 5u; /* mip0: 4x4=16, mip1: 2x2=4, mip2: 1x1=1, mip3..4 in tail */
    desc.array_length = 2u;
    desc.sample_count = 1u;

    NativeSparsePageTableManager mgr;
    NativeVmVaOp init_op{};
    SparseVmHazardFlags init_haz{};
    const uint64_t va_base = 0x0000000800000000ull;
    const uint32_t heap_bo = 42u;
    const uint64_t heap_bytes = 32ull * 65536ull; /* 32 physical 64 KiB pages */

    EXPECT(mgr.init(desc, va_base, heap_bo, heap_bytes, init_op, init_haz) == SparsePrtStatus::Ok,
           "sparse manager init ok");
    EXPECT(init_op.operation == kAmdgpuVaOpMap && init_op.bo_handle == 0u &&
           init_op.vm_flags == kVmFlagPrt && init_op.va_address == va_base &&
           init_op.map_size == mgr.layout().total_virtual_bytes,
           "init emits full-range AMDGPU_VA_OP_MAP + AMDGPU_VM_PAGE_PRT");
    EXPECT(init_haz.vm_invalidation_required && init_haz.utcl2_invalidate_required &&
           init_haz.gl2_invalidate_required && init_haz.gcr_cntl == GM_NATIVE_GCR_CNTL_HOST_VISIBLE,
           "init emits GL2/UTCL2 VM-invalidate hazard flags");

    /* Map 2x2 tile block in mip 0, slice 0 -> coalesced AMDGPU_VA_OP_REPLACE ops. */
    SparseTileUpdateRequest map_req{};
    map_req.mode = SparseMapMode::Map;
    map_req.mip_level = 0u; map_req.slice = 0u;
    map_req.origin_x = 1u; map_req.origin_y = 0u; map_req.origin_z = 0u;
    map_req.width = 2u; map_req.height = 2u; map_req.depth = 1u;

    SparseBatchPlanResult r_map = mgr.plan_and_apply_batch(&map_req, 1u);
    EXPECT(r_map.valid && r_map.status == SparsePrtStatus::Ok, "map 2x2 ok");
    EXPECT(r_map.tiles_mapped == 4u && mgr.mapped_tile_count() == 4u && mgr.heap_allocated_pages() == 4u,
           "4 tiles & 4 physical pages tracked");
    EXPECT(!r_map.va_ops.empty() && r_map.va_ops[0].operation == kAmdgpuVaOpReplace &&
           r_map.va_ops[0].bo_handle == heap_bo,
           "map emits AMDGPU_VA_OP_REPLACE bound to heap BO");
    EXPECT(r_map.hazard_flags.vm_invalidation_required &&
           r_map.hazard_flags.utcl2_invalidate_required &&
           r_map.hazard_flags.gl2_invalidate_required,
           "map sets GL2/UTCL2 VM-invalidate hazard flags");

    /* Idempotent re-map of same region produces 0 VA ops and no VM invalidation. */
    SparseBatchPlanResult r_idem = mgr.plan_and_apply_batch(&map_req, 1u);
    EXPECT(r_idem.valid && r_idem.va_ops.empty() && !r_idem.hazard_flags.vm_invalidation_required,
           "idempotent re-map is zero-op");

    /* Unmap 2x1 sub-region -> AMDGPU_VA_OP_CLEAR + AMDGPU_VA_OP_MAP(PRT). */
    SparseTileUpdateRequest unmap_req = map_req;
    unmap_req.mode = SparseMapMode::Unmap;
    unmap_req.height = 1u;
    SparseBatchPlanResult r_unmap = mgr.plan_and_apply_batch(&unmap_req, 1u);
    EXPECT(r_unmap.valid && r_unmap.tiles_unmapped == 2u && mgr.mapped_tile_count() == 2u &&
           mgr.heap_allocated_pages() == 2u,
           "unmap releases 2 physical pages");
    bool saw_clear = false;
    bool saw_prt = false;
    for (const auto &op : r_unmap.va_ops) {
        if (op.operation == kAmdgpuVaOpClear) saw_clear = true;
        if (op.operation == kAmdgpuVaOpMap && op.vm_flags == kVmFlagPrt) saw_prt = true;
    }
    EXPECT(saw_clear && saw_prt, "unmap emits AMDGPU_VA_OP_CLEAR + AMDGPU_VA_OP_MAP(PRT)");

    /* A valid first request must roll back when a later request aliases a live page. */
    const uint64_t before_alias_mapped = mgr.mapped_tile_count();
    const uint32_t before_alias_alloc = mgr.heap_allocated_pages();
    SparseTileState unmapped_before{};
    SparseTileState mapped_before{};
    EXPECT(mgr.query_tile_state(0u, 0u, 0u, 0u, 0u, unmapped_before) && !unmapped_before.mapped,
           "alias rollback baseline: first tile unmapped");
    EXPECT(mgr.query_tile_state(0u, 0u, 1u, 1u, 0u, mapped_before) && mapped_before.mapped,
           "alias rollback baseline: second tile mapped");

    SparseTileUpdateRequest alias_batch[2] = {};
    alias_batch[0] = map_req;
    alias_batch[0].origin_x = 0u;
    alias_batch[0].origin_y = 0u;
    alias_batch[0].width = 1u;
    alias_batch[0].height = 1u;
    alias_batch[0].use_explicit_heap_offset = true;
    alias_batch[0].explicit_heap_offset = 20ull * 65536ull;
    alias_batch[1] = alias_batch[0];
    alias_batch[1].origin_x = 1u;
    alias_batch[1].origin_y = 1u;
    alias_batch[1].explicit_heap_offset = 3ull * 65536ull;
    SparseBatchPlanResult r_alias = mgr.plan_and_apply_batch(alias_batch, 2u);
    EXPECT(!r_alias.valid && r_alias.status == SparsePrtStatus::PhysicalPageConflict,
           "live physical-page alias rejected");
    SparseTileState unmapped_after{};
    SparseTileState mapped_after{};
    EXPECT(mgr.heap_allocated_pages() == before_alias_alloc &&
           mgr.mapped_tile_count() == before_alias_mapped &&
           mgr.query_tile_state(0u, 0u, 0u, 0u, 0u, unmapped_after) && !unmapped_after.mapped &&
           mgr.query_tile_state(0u, 0u, 1u, 1u, 0u, mapped_after) &&
           mapped_after.heap_page_index == mapped_before.heap_page_index,
           "alias failure rolls back the entire batch");

    /* Repeating an explicit mapping is a no-op and never consumes another page. */
    SparseBatchPlanResult r_dup_map = mgr.plan_and_apply_batch(&alias_batch[0], 1u);
    const uint32_t after_dup_map_pages = mgr.heap_allocated_pages();
    const uint64_t after_dup_map_tiles = mgr.mapped_tile_count();
    EXPECT(r_dup_map.valid && r_dup_map.tiles_mapped == 1u && !r_dup_map.va_ops.empty(),
           "explicit mapping succeeds once");
    SparseBatchPlanResult r_dup_noop = mgr.plan_and_apply_batch(&alias_batch[0], 1u);
    EXPECT(r_dup_noop.valid && r_dup_noop.tiles_mapped == 0u && r_dup_noop.va_ops.empty() &&
           mgr.heap_allocated_pages() == after_dup_map_pages &&
           mgr.mapped_tile_count() == after_dup_map_tiles,
           "duplicate explicit mapping is idempotent");
    alias_batch[0].mode = SparseMapMode::Unmap;
    alias_batch[0].use_explicit_heap_offset = false;
    EXPECT(mgr.plan_and_apply_batch(&alias_batch[0], 1u).valid &&
           mgr.heap_allocated_pages() == before_alias_alloc,
           "duplicate mapping cleanup restores heap page count");

    /* Mip-tail explicit map/unmap + per-tile mip-tail rejection. */
    SparseTileUpdateRequest tail_tile_req{};
    tail_tile_req.mode = SparseMapMode::Map;
    tail_tile_req.mip_level = 3u; /* firstMipInTail == 3 */
    tail_tile_req.slice = 0u;
    tail_tile_req.width = 1u; tail_tile_req.height = 1u; tail_tile_req.depth = 1u;
    EXPECT(mgr.plan_and_apply_batch(&tail_tile_req, 1u).status == SparsePrtStatus::MipInTail,
           "per-tile update in mip tail rejected fail-closed");

    SparseBatchPlanResult r_tmap = mgr.map_mip_tail(0u);
    EXPECT(r_tmap.valid && mgr.is_mip_tail_mapped(0u) && mgr.heap_allocated_pages() == 3u,
           "explicit map_mip_tail succeeds");
    SparseBatchPlanResult r_tunmap = mgr.unmap_mip_tail(0u);
    EXPECT(r_tunmap.valid && !mgr.is_mip_tail_mapped(0u) && mgr.heap_allocated_pages() == 2u,
           "explicit unmap_mip_tail succeeds");

    /* Atomic rollback check: batch where req[0] is valid and req[1] is OOB must mutate NOTHING. */
    const uint64_t before_mapped = mgr.mapped_tile_count();
    const uint32_t before_alloc = mgr.heap_allocated_pages();
    SparseTileUpdateRequest atomic_batch[2] = {};
    atomic_batch[0].mode = SparseMapMode::Map;
    atomic_batch[0].mip_level = 1u; atomic_batch[0].slice = 1u;
    atomic_batch[0].width = 2u; atomic_batch[0].height = 2u; atomic_batch[0].depth = 1u;
    atomic_batch[1].mode = SparseMapMode::Map;
    atomic_batch[1].mip_level = 0u; atomic_batch[1].slice = 0u;
    atomic_batch[1].origin_x = 3u; atomic_batch[1].width = 2u; /* 3 + 2 > 4 OOB */
    atomic_batch[1].height = 1u; atomic_batch[1].depth = 1u;

    SparseBatchPlanResult r_fail = mgr.plan_and_apply_batch(atomic_batch, 2u);
    EXPECT(!r_fail.valid && r_fail.status == SparsePrtStatus::OutOfBounds, "OOB batch rejected");
    EXPECT(mgr.mapped_tile_count() == before_mapped && mgr.heap_allocated_pages() == before_alloc,
           "failed batch rolls back with zero partial state mutation");

    /* Unaligned / heap-overflow / explicit physical conflict fail-closed checks. */
    SparseTileUpdateRequest bad_align = atomic_batch[0];
    bad_align.use_explicit_heap_offset = true;
    bad_align.explicit_heap_offset = 4096ull; /* Not 64 KiB aligned */
    EXPECT(mgr.plan_and_apply_batch(&bad_align, 1u).status == SparsePrtStatus::MisalignedAddress,
           "misaligned explicit_heap_offset rejected");

    SparseTileUpdateRequest bad_ovf = atomic_batch[0];
    bad_ovf.use_explicit_heap_offset = true;
    bad_ovf.explicit_heap_offset = 30ull * 65536ull; /* Needs 4 pages, only 2 left */
    EXPECT(mgr.plan_and_apply_batch(&bad_ovf, 1u).status == SparsePrtStatus::HeapOverflow,
           "heap overflow rejected");

    /* Emit GL2/UTCL2 VM-invalidate barriers into GFX & Compute IBs and verify GCR_CNTL. */
    std::vector<uint32_t> gfx_buf(128u, 0u);
    gm_native_gfx_ib_chain_t gchain{};
    gm_native_gfx_ib_chain_init(&gchain, 64u);
    EXPECT(gm_native_gfx_ib_chain_add_chunk(&gchain, gfx_buf.data(), 0x0000000900000000ull, 128u),
           "gfx chunk");
    gm_native_hazard_tracker_t haz{};
    gm_native_hazard_init(&haz, true);
    EXPECT(emit_sparse_vm_invalidate_gfx(&gchain, &haz, r_map.hazard_flags) == SparsePrtStatus::Ok,
           "emit sparse VM invalidate GFX barrier ok");
    EXPECT(gchain.host_barriers_emitted == 1u && haz.device_barriers == 1u,
           "GFX host barrier + hazard tracker updated");

    std::vector<uint32_t> cmp_buf(128u, 0u);
    gm_native_compute_ib_t cib{};
    EXPECT(gm_native_ib_init(&cib, cmp_buf.data(), 128u), "compute IB");
    EXPECT(emit_sparse_vm_invalidate_compute(&cib, &haz, r_map.hazard_flags) == SparsePrtStatus::Ok,
           "emit sparse VM invalidate compute barrier ok");
    EXPECT(cib.host_barriers_emitted == 1u && haz.device_barriers == 2u,
           "compute host barrier + hazard tracker updated");

    /* Shadow-copy batch planning leaves live page-table state untouched until VM ioctl commits. */
    const uint64_t live_mapped = mgr.mapped_tile_count();
    const uint32_t live_pages = mgr.heap_allocated_pages();
    NativeSparsePageTableManager shadow = mgr;
    SparseBatchPlanResult r_shadow = shadow.plan_and_apply_batch(&atomic_batch[0], 1u);
    EXPECT(r_shadow.valid && !r_shadow.va_ops.empty() && r_shadow.hazard_flags.vm_invalidation_required,
           "shadow batch plan emits VA ops and VM invalidate flags");
    EXPECT(shadow.mapped_tile_count() == live_mapped + 4u &&
           shadow.heap_allocated_pages() == live_pages + 4u,
           "shadow copy reflects planned mapping");
    EXPECT(mgr.mapped_tile_count() == live_mapped && mgr.heap_allocated_pages() == live_pages,
           "live page table remains unchanged when deferred VM ioctl is not committed");

    ++g_pass;
}

void test_sparse_tail_duplicate_and_conflict() {
    using namespace gm::native;

    struct PageCase {
        SparsePageSize page_size;
        uint64_t page_bytes;
    };
    static constexpr PageCase kCases[] = {
        {SparsePageSize::Size16KiB, 16384ull},
        {SparsePageSize::Size64KiB, 65536ull},
    };
    for (const PageCase &page_case : kCases) {
        SparseTextureDesc desc{};
        desc.texture_type = TextureType::Tex2D;
        desc.pixel_format = PixelFormat::RGBA8Unorm;
        desc.page_size = page_case.page_size;
        desc.width = 512u;
        desc.height = 512u;
        desc.mipmap_levels = 5u;

        NativeSparsePageTableManager mgr;
        NativeVmVaOp init_op{};
        SparseVmHazardFlags init_hazard{};
        EXPECT(mgr.init(desc, 0x0000000C00000000ull, 11u, 16ull * page_case.page_bytes,
                        init_op, init_hazard) == SparsePrtStatus::Ok,
               "mip-tail conflict test initializes");

        const uint64_t target_offset = 4ull * page_case.page_bytes;
        SparseBatchPlanResult mapped = mgr.map_mip_tail(0u, true, target_offset);
        EXPECT(mapped.valid && mgr.is_mip_tail_mapped(0u) && mgr.heap_allocated_pages() == 1u,
               "explicit mip tail maps at requested page");
        SparseBatchPlanResult duplicate = mgr.map_mip_tail(0u, true, target_offset);
        EXPECT(duplicate.valid && duplicate.va_ops.empty() && mgr.heap_allocated_pages() == 1u,
               "duplicate explicit mip-tail mapping is idempotent");
        SparseBatchPlanResult automatic = mgr.map_mip_tail(0u);
        EXPECT(automatic.valid && automatic.va_ops.empty() && mgr.heap_allocated_pages() == 1u,
               "automatic duplicate mip-tail mapping is idempotent");
        SparseBatchPlanResult misaligned = mgr.map_mip_tail(0u, true, 4096ull);
        EXPECT(misaligned.status == SparsePrtStatus::MisalignedAddress &&
               mgr.is_mip_tail_mapped(0u) && mgr.heap_allocated_pages() == 1u,
               "repeated mip-tail mapping rejects a misaligned target");
        SparseBatchPlanResult conflict =
            mgr.map_mip_tail(0u, true, target_offset + page_case.page_bytes);
        EXPECT(conflict.status == SparsePrtStatus::PhysicalPageConflict &&
               mgr.is_mip_tail_mapped(0u) && mgr.heap_allocated_pages() == 1u,
               "repeated mip-tail mapping rejects a conflicting heap offset");
        SparseBatchPlanResult unmapped = mgr.unmap_mip_tail(0u);
        EXPECT(unmapped.valid && !mgr.is_mip_tail_mapped(0u) && mgr.heap_allocated_pages() == 0u,
               "mip tail unmaps after rejected duplicate mappings");
    }

    ++g_pass;
}

/* =========================================================================
 * 4. Randomized Fuzzing (Sparse PRT + Mesh + Tile Bounds)
 * ========================================================================= */

void test_fuzz_sparse_prt_and_mesh_tile_bounds() {
    using namespace gm::native;
    SplitMix64 rng(0x4D34415F46555A5Aull);

    /* A. Fuzz Sparse PRT page-table manager (2,000 random batches, 16K & 64K) */
    for (int page_mode = 0; page_mode < 2; ++page_mode) {
        SparseTextureDesc desc{};
        desc.texture_type = TextureType::Tex2DArray;
        desc.pixel_format = (page_mode == 0) ? PixelFormat::RGBA8Unorm : PixelFormat::RGBA16Float;
        desc.page_size = (page_mode == 0) ? SparsePageSize::Size64KiB : SparsePageSize::Size16KiB;
        desc.width = 512u; desc.height = 512u; desc.depth = 1u;
        desc.mipmap_levels = 5u; desc.array_length = 2u; desc.sample_count = 1u;

        NativeSparsePageTableManager mgr;
        NativeVmVaOp init_op{};
        SparseVmHazardFlags init_haz{};
        const uint32_t heap_pages = 24u;
        const uint64_t pbytes = (page_mode == 0) ? kSparsePageSize64KiB : kSparsePageSize16KiB;
        EXPECT(mgr.init(desc, 0x0000000A00000000ull, 7u, heap_pages * pbytes, init_op, init_haz) ==
               SparsePrtStatus::Ok,
               "fuzz sparse mgr init");

        for (uint32_t iter = 0u; iter < 1000u; ++iter) {
            const uint32_t batch_n = rng.range(1u, 4u);
            std::vector<SparseTileUpdateRequest> batch(batch_n);
            for (uint32_t b = 0u; b < batch_n; ++b) {
                SparseTileUpdateRequest &r = batch[b];
                r.mode = (rng.next_u32() & 1u) ? SparseMapMode::Map : SparseMapMode::Unmap;
                /* Intentionally generate both valid & OOB/mip-tail coords. */
                r.mip_level = rng.range(0u, desc.mipmap_levels + 1u);
                r.slice = rng.range(0u, desc.array_length);
                r.origin_x = rng.range(0u, 8u);
                r.origin_y = rng.range(0u, 8u);
                r.origin_z = 0u;
                r.width = rng.range(0u, 4u);
                r.height = rng.range(0u, 4u);
                r.depth = 1u;
                if (r.mode == SparseMapMode::Map && (rng.next_u32() % 4u) == 0u) {
                    r.use_explicit_heap_offset = true;
                    r.explicit_heap_offset = static_cast<uint64_t>(rng.range(0u, heap_pages + 2u)) * pbytes;
                }
            }

            const uint64_t pre_mapped = mgr.mapped_tile_count();
            const uint32_t pre_alloc = mgr.heap_allocated_pages();
            SparseBatchPlanResult out = mgr.plan_and_apply_batch(batch.data(), batch.size());
            if (!out.valid) {
                /* Strict atomic rollback invariant. */
                EXPECT(mgr.mapped_tile_count() == pre_mapped && mgr.heap_allocated_pages() == pre_alloc,
                       "fuzz: failed sparse batch must not mutate state");
            } else {
                EXPECT(mgr.heap_allocated_pages() + mgr.heap_free_pages() == mgr.heap_total_pages(),
                       "fuzz: heap page conservation");
                EXPECT(mgr.heap_allocated_pages() <= mgr.heap_total_pages(),
                       "fuzz: heap never overflows");
                EXPECT(out.va_ops.empty() == !out.hazard_flags.vm_invalidation_required,
                       "fuzz: VM invalidate flag iff ops emitted");
                for (const auto &op : out.va_ops) {
                    EXPECT(op.map_size > 0ull && (op.map_size % pbytes) == 0ull,
                           "fuzz: VA op size aligned");
                    EXPECT((op.va_address % pbytes) == 0ull && is_canonical_gpu_va(op.va_address),
                           "fuzz: VA op address aligned & canonical");
                    if (op.operation == kAmdgpuVaOpReplace) {
                        EXPECT(op.bo_handle == 7u && op.offset_in_bo + op.map_size <= heap_pages * pbytes,
                               "fuzz: REPLACE op stays strictly within heap bounds");
                    }
                }
            }
        }
    }

    /* B. Fuzz Mesh dispatch planner + PM4 emission across all 6 RDNA 4 SKUs (1,500 iterations). */
    std::vector<uint32_t> mib(256u, 0u);
    for (uint32_t iter = 0u; iter < 1500u; ++iter) {
        gm_native_gpu_profile_t prof =
            profile_from_emu_sku(static_cast<rdna4_sku_id_t>(iter % RDNA4_SKU_COUNT));

        MeshDispatchPlanRequest req{};
        req.has_object_stage = (rng.next_u32() & 1u) != 0u;
        req.object_threads[0] = rng.range(0u, 64u);
        req.object_threads[1] = rng.range(1u, 20u);
        req.object_threads[2] = 1u;
        req.mesh_threads[0] = rng.range(0u, 64u);
        req.mesh_threads[1] = rng.range(1u, 20u);
        req.mesh_threads[2] = 1u;
        req.grid_dims[0] = rng.range(0u, 70000u);
        req.grid_dims[1] = rng.range(1u, 4u);
        req.grid_dims[2] = 1u;
        req.payload_bytes = req.has_object_stage ? (rng.range(0u, 1200u) * 16u) : 0u;
        req.max_output_vertices = rng.range(0u, 600u);
        req.max_output_primitives = rng.range(0u, 600u);
        req.mesh_lds_bytes = rng.range(0u, 70000u);
        req.topology = static_cast<MeshOutputTopology>(rng.range(0u, 2u));

        MeshDispatchPlan plan{};
        const MeshTessStatus st = plan_mesh_dispatch(&prof, req, plan);
        if (st == MeshTessStatus::Ok) {
            EXPECT(plan.hw_max_prims_per_subgroup <= 256u && plan.hw_max_verts_per_subgroup <= 256u,
                   "fuzz mesh: NGG subgroup cap <= 256");
            EXPECT(plan.total_mesh_lds_bytes <= GM_NATIVE_GFX12_MAX_LDS_BYTES,
                   "fuzz mesh: LDS <= 64 KiB");
            EXPECT(plan.split_factor == 1u || plan.split_factor == 2u, "fuzz mesh: split_factor 1 or 2");
            gm_native_gfx_ib_chain_t chain{};
            gm_native_gfx_ib_chain_init(&chain, 64u);
            gm_native_gfx_ib_chain_add_chunk(&chain, mib.data(), 0x0000000B00000000ull, 256u);
            EXPECT(emit_mesh_state_pm4(&chain, plan) == MeshTessStatus::Ok, "fuzz mesh state PM4");
            EXPECT(emit_dispatch_mesh_direct_pm4(&chain, plan) == MeshTessStatus::Ok, "fuzz mesh direct PM4");
            EXPECT(validate_mesh_tess_pm4(mib.data(), chain.chunks[0].len_dw).valid,
                   "fuzz mesh: emitted PM4 validates");
        }
    }

    /* C. Fuzz Tile & Imageblock planner + PM4 emission across all 6 RDNA 4 SKUs (1,500 iterations). */
    static constexpr uint32_t kTileDims[] = {0u, 8u, 16u, 24u, 32u, 64u};
    static constexpr uint32_t kSamples[]  = {0u, 1u, 2u, 3u, 4u, 8u, 16u};
    std::vector<uint32_t> tib(256u, 0u);
    for (uint32_t iter = 0u; iter < 1500u; ++iter) {
        gm_native_gpu_profile_t prof =
            profile_from_emu_sku(static_cast<rdna4_sku_id_t>(iter % RDNA4_SKU_COUNT));

        TilePipelineDescriptor desc{};
        desc.tile_width = kTileDims[rng.range(0u, 5u)];
        desc.tile_height = kTileDims[rng.range(0u, 5u)];
        desc.raster_sample_count = kSamples[rng.range(0u, 6u)];
        desc.imageblock_bytes_per_sample = rng.range(0u, 64u);
        desc.threadgroup_memory_bytes = rng.range(0u, 4096u) * 16u;
        desc.code_va = 0x0000000C00010000ull;
        desc.wave_size = (rng.next_u32() & 1u) ? 32u : 64u;
        desc.num_user_sgprs = rng.range(2u, 16u);

        TilePipelinePlan plan{};
        const TileStatus st = plan_tile_pipeline(&prof, desc, plan);
        if (st == TileStatus::Ok) {
            EXPECT((desc.tile_width == 16u && desc.tile_height == 16u) ||
                   (desc.tile_width == 32u && desc.tile_height == 16u) ||
                   (desc.tile_width == 32u && desc.tile_height == 32u),
                   "fuzz tile: only legal tile dims pass");
            EXPECT(plan.imageblock.total_lds_bytes <= 65536u && plan.imageblock.lds_blocks <= 128u,
                   "fuzz tile: LDS <= 64 KiB");

            gm_native_compute_ib_t ib{};
            gm_native_ib_init(&ib, tib.data(), 256u);
            gm_native_compute_encoder_t enc{};
            gm_native_encoder_init(&enc, &ib, nullptr);

            TileDispatchRequest dreq{};
            dreq.fb_width = rng.range(1u, 4096u);
            dreq.fb_height = rng.range(1u, 4096u);
            dreq.fb_layers = rng.range(1u, 4u);
            dreq.threads_per_tile[0] = desc.tile_width;
            dreq.threads_per_tile[1] = desc.tile_height;
            dreq.threads_per_tile[2] = 1u;
            dreq.num_user_sgprs = desc.num_user_sgprs;
            TileDispatchResult dres{};
            EXPECT(emit_tile_dispatch_pm4(&enc, plan, dreq, dres) == TileStatus::Ok, "fuzz tile emit");
            EXPECT((dres.initiator_word & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u,
                   "fuzz tile: PARTIAL_TG_EN == 0");
            EXPECT(validate_tile_dispatch_pm4(tib.data(), ib.len_dw).valid,
                   "fuzz tile: emitted PM4 validates");
        }
    }

    ++g_pass;
}

} // namespace

int main() {
    test_mesh_tess_rings_all_6_skus();
    test_mesh_512_to_256_split_and_bounds();
    test_mesh_tess_pm4_emit_and_validate();
    test_tile_imageblock_budget_and_validation();
    test_tile_pm4_emission_hazards_and_all_skus();
    test_sparse_prt_geometry_and_mip_tail();
    test_sparse_prt_page_table_ops_and_atomicity();
    test_sparse_tail_duplicate_and_conflict();
    test_fuzz_sparse_prt_and_mesh_tile_bounds();

    std::printf("test_native_m4a_features: pass=%d fail=%d\n", g_pass, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
