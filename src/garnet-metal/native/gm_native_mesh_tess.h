/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mesh_tess.h - Pure-native AMD GFX12 (RDNA 4) Task/Mesh &
 * Tessellation ring geometry planner, Metal 512-primitive -> GFX12 NGG
 * 256-primitive split/emulation planner, GFX12 PM4 emitters
 * (DISPATCH_TASKMESH_GFX, DISPATCH_MESH_INDIRECT_MULTI, DISPATCH_MESH_DIRECT,
 * VGT_TF_PARAM, GE_MAX_OUTPUT_PER_SUBGROUP, tess factor & offchip rings),
 * and strict fail-closed PM4 stream validator.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MESH_TESS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MESH_TESS_H

#include "gm_native_compute_pure.h"
#include "gm_native_gfx_pure.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

/* ---- GFX12 Task/Mesh & Tessellation Hardware Limits & Constants ---- */

inline constexpr uint32_t kMeshMetalMaxOutputPrimitives      = 512u;
inline constexpr uint32_t kMeshMetalMaxOutputVertices        = 512u;
inline constexpr uint32_t kMeshGfx12NggMaxOutputPrimitives   = 256u;
inline constexpr uint32_t kMeshGfx12NggMaxOutputVertices     = 256u;
inline constexpr uint32_t kMeshGfx12MaxThreadgroupThreads    = 256u;        /* Max NGG mesh WG invocations */
inline constexpr uint32_t kMeshMaxPayloadBytes               = 16384u; /* 16 KiB Metal object->mesh payload cap */
inline constexpr uint32_t kMeshPayloadAlignBytes             = 16u;
inline constexpr uint32_t kMeshMaxThreadgroupThreads         = 1024u;
inline constexpr uint32_t kMeshMaxGridDimAxis                = 65535u;
inline constexpr uint64_t kMeshMaxTotalThreadgroups          = 16777216ull; /* 2^24 threadgroups */
inline constexpr uint32_t kMeshTaskControlBlockBytes         = 36u;         /* 9 DWORDs (Mesa ac_task_info) */
inline constexpr uint32_t kMeshTaskDrawRingAlignBytes        = 256u;
inline constexpr uint32_t kMeshTaskDrawEntryBytes            = 16u;         /* {x, y, z, ready} */
inline constexpr uint32_t kMeshTaskRingMinEntries            = 64u;
inline constexpr uint32_t kMeshTaskRingDefaultEntries        = 1024u;
inline constexpr uint32_t kMeshTaskRingMaxEntries            = 16384u;
inline constexpr uint32_t kMeshRingAlignBytes                = 65536u;      /* 64 KiB ring alignment */
inline constexpr uint32_t kMeshIndirectStructMinStrideBytes  = 12u;         /* 3 x uint32_t {x, y, z} */
inline constexpr uint32_t kMeshIndirectMaxDrawCount          = 65536u;
inline constexpr uint32_t kMeshSplitEmulationScratchBytes    = 4096u;       /* LDS scratch for 2-pass NGG split */

inline constexpr uint32_t kTessMaxControlPoints              = 32u;
inline constexpr uint32_t kTessMinPatchCount                 = 1u;
inline constexpr uint32_t kTessMaxPatchCount                 = 64u;
inline constexpr float    kTessMaxFactorLimit                = 64.0f;
inline constexpr uint32_t kTessFactorRingBytesPerSe          = 65536u;      /* 64 KiB per SE */
inline constexpr uint32_t kTessFactorRingMaxTotalBytes       = 1048576u;    /* 1 MiB hardware cap */
inline constexpr uint32_t kTessOffchipBlockDwords            = 4096u;       /* 16 KiB per offchip buffer */
inline constexpr uint32_t kTessOffchipBlockBytes             = kTessOffchipBlockDwords * 4u;
inline constexpr uint32_t kTessOffchipMaxBuffers             = 512u;
inline constexpr uint32_t kTessRingBaseAlignBytes            = 256u;

/* ---- Exact GFX12 PM4 Type-3 Mesh/Task Opcodes (Mesa sid.h / gfx12) ---- */

inline constexpr uint32_t kPm4OpDispatchMeshIndirectMulti    = 0x4Cu; /* 9 DW (header + 8 payload) */
inline constexpr uint32_t kPm4OpDispatchTaskmeshGfx          = 0x4Du; /* 4 DW (header + 3 payload) */
inline constexpr uint32_t kPm4OpDispatchMeshDirect           = 0x4Eu; /* 5 DW (header + 4 payload) */

/* ---- Exact GFX12 Tessellation & NGG Mesh Register Addresses ---- */

/* Context registers (0x028000..0x02FFFF) */
inline constexpr uint32_t kRegVgtLsHsConfig                  = 0x00028B58u;
inline constexpr uint32_t kRegVgtTfParam                     = 0x00028AA4u;
inline constexpr uint32_t kRegVgtGsInstanceCnt               = 0x00028B3Cu;
inline constexpr uint32_t kRegVgtGsMaxVertOut                = 0x00028B38u;

/* SH registers (0x00B000..0x00BFFF) */
inline constexpr uint32_t kRegSpiShaderGsMeshletDim          = 0x0000B2B0u;
inline constexpr uint32_t kRegSpiShaderGsMeshletExpAlloc     = 0x0000B2B4u;
inline constexpr uint32_t kRegSpiShaderGsMeshletCtrl         = 0x0000B2B8u;

/* Uconfig registers (0x030000..0x03FFFF) */
inline constexpr uint32_t kRegVgtTfRingSize                  = 0x00030938u;
inline constexpr uint32_t kRegVgtHsOffchipParam              = 0x0003093Cu;
inline constexpr uint32_t kRegVgtTfMemoryBase                = 0x00030940u;
inline constexpr uint32_t kRegVgtTfMemoryBaseHi              = 0x0003099Cu;
inline constexpr uint32_t kRegGeCntl                         = 0x0003096Cu;
inline constexpr uint32_t kRegVgtPrimitiveIdEn               = 0x00030988u;

/* GFX12 VGT_SHADER_STAGES_EN (0x028A98) bitfields */
inline constexpr uint32_t kVgtStagesHsEn                     = (1u << 2);
inline constexpr uint32_t kVgtStagesGsEn                     = (1u << 5);
inline constexpr uint32_t kVgtStagesGsFastLaunch             = (1u << 19);
inline constexpr uint32_t kVgtStagesHsW32En                  = (1u << 21);
inline constexpr uint32_t kVgtStagesGsW32En                  = (1u << 22);
inline constexpr uint32_t kVgtStagesNggWaveIdEn              = (1u << 24);
inline constexpr uint32_t kVgtStagesPrimgenPassthruNoMsg     = (1u << 26);

/* GFX12 VGT_TF_PARAM (0x028AA4) bitfields (verified against Mesa gfx12.json) */
inline constexpr uint32_t kVgtTfTypeIsoline                  = 0u;
inline constexpr uint32_t kVgtTfTypeTri                      = 1u;
inline constexpr uint32_t kVgtTfTypeQuad                     = 2u;

inline constexpr uint32_t kVgtTfPartInteger                  = 0u;
inline constexpr uint32_t kVgtTfPartPow2                     = 1u;
inline constexpr uint32_t kVgtTfPartFracOdd                  = 2u;
inline constexpr uint32_t kVgtTfPartFracEven                 = 3u;

inline constexpr uint32_t kVgtTfTopoPoint                    = 0u;
inline constexpr uint32_t kVgtTfTopoLine                     = 1u;
inline constexpr uint32_t kVgtTfTopoTriangleCw               = 2u;
inline constexpr uint32_t kVgtTfTopoTriangleCcw              = 3u;

inline constexpr uint32_t kVgtTfDistModeTrapezoids           = 3u;

/* GFX12 DISPATCH_TASKMESH_GFX DW1 flags */
inline constexpr uint32_t kMeshTaskBottomOfPipeTsAfterDrawEn = (1u << 27);
inline constexpr uint32_t kMeshTaskLinearDispatchEn          = (1u << 28);
inline constexpr uint32_t kMeshTaskMode1En                   = (1u << 29);
inline constexpr uint32_t kMeshTaskXyzDimEn                  = (1u << 30);
inline constexpr uint32_t kMeshTaskThreadTraceMarkerEn       = (1u << 31);

/* GFX12 DISPATCH_MESH_INDIRECT_MULTI DW2 flags */
inline constexpr uint32_t kMeshIndMultiBottomOfPipeTsAfterDrawEn = (1u << 26);
inline constexpr uint32_t kMeshIndMultiMode1En                   = (1u << 27);
inline constexpr uint32_t kMeshIndMultiXyzDimEn                  = (1u << 28);
inline constexpr uint32_t kMeshIndMultiThreadTraceMarkerEn       = (1u << 29);
inline constexpr uint32_t kMeshIndMultiCountIndirectEn           = (1u << 30);
inline constexpr uint32_t kMeshIndMultiDrawIndexEn               = (1u << 31);

static_assert(((kRegVgtLsHsConfig - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x2D6u,
              "GFX12 VGT_LS_HS_CONFIG offset");
static_assert(((kRegVgtTfParam - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x2A9u,
              "GFX12 VGT_TF_PARAM offset");
static_assert(((kRegVgtTfRingSize - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x24Eu,
              "GFX12 VGT_TF_RING_SIZE offset");
static_assert(((kRegVgtHsOffchipParam - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x24Fu,
              "GFX12 VGT_HS_OFFCHIP_PARAM offset");
static_assert(((kRegVgtTfMemoryBase - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x250u,
              "GFX12 VGT_TF_MEMORY_BASE offset");
static_assert(((kRegVgtTfMemoryBaseHi - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x267u,
              "GFX12 VGT_TF_MEMORY_BASE_HI offset");
static_assert(((kRegVgtGsInstanceCnt - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x2CFu,
              "GFX12 VGT_GS_INSTANCE_CNT offset");
static_assert(((kRegVgtGsMaxVertOut - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x2CEu,
              "GFX12 VGT_GS_MAX_VERT_OUT offset");
static_assert(((kRegGeCntl - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x25Bu,
              "GFX12 GE_CNTL offset");
static_assert(((kRegVgtPrimitiveIdEn - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x262u,
              "GFX12 VGT_PRIMITIVEID_EN offset");
static_assert(((kRegSpiShaderGsMeshletDim - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0xACu,
              "GFX12 SPI_SHADER_GS_MESHLET_DIM offset");
static_assert(((kRegSpiShaderGsMeshletExpAlloc - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0xADu,
              "GFX12 SPI_SHADER_GS_MESHLET_EXP_ALLOC offset");
static_assert(((kRegSpiShaderGsMeshletCtrl - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0xAEu,
              "GFX12 SPI_SHADER_GS_MESHLET_CTRL offset");

/* ---- Status & Enumerations ---- */

enum class MeshTessStatus : uint8_t {
    Ok                     = 0u,
    InvalidArg             = 1u,
    UnsupportedGpu         = 2u,
    ThreadgroupOutOfBounds = 3u,
    GridOutOfBounds        = 4u,
    PayloadOverflow        = 5u,
    VertexCountOverflow    = 6u,
    PrimitiveCountOverflow = 7u,
    LdsBudgetExceeded      = 8u,
    InvalidTopology        = 9u,
    InvalidTessConfig      = 10u,
    MisalignedAddress      = 11u,
    NonCanonicalAddress    = 12u,
    IbOverflow             = 13u,
    MalformedPm4           = 14u,
    ForbiddenSpirvMagic    = 15u,
};

const char *mesh_tess_status_name(MeshTessStatus status);

enum class MeshOutputTopology : uint8_t {
    Point    = 0u,
    Line     = 1u,
    Triangle = 2u,
};

enum class TessDomain : uint8_t {
    Quad    = 0u,
    Tri     = 1u,
    Isoline = 2u,
};

enum class TessPartitionMode : uint8_t {
    Integer        = 0u,
    Pow2           = 1u,
    FractionalOdd  = 2u,
    FractionalEven = 3u,
};

enum class TessOutputWinding : uint8_t {
    Point       = 0u,
    Line        = 1u,
    TriangleCw  = 2u,
    TriangleCcw = 3u,
};

/* ---- Dynamic Per-SE Ring Layout (Derived from ac_gpu_info / RDNA 4 SKU) ---- */

struct MeshTessRingLayoutRequest {
    uint32_t task_ring_entries      = kMeshTaskRingDefaultEntries; /* Power of 2 in [64..16384] */
    uint32_t max_payload_bytes      = kMeshMaxPayloadBytes;        /* 16..16384, 16B aligned */
    bool     small_bar              = false;                       /* Caps optional host-mapped mirror overhead */
    uint64_t vram_total_bytes       = 0ull;                        /* Optional SKU VRAM budget hint (0 = default) */
};

struct MeshTessRingLayout {
    bool     valid                      = false;
    uint32_t gc_version                 = 0u;
    uint32_t num_se                     = 0u;
    uint32_t max_se                     = 0u;
    uint32_t num_cu                     = 0u;

    /* GE Attribute / Pos / Prim rings (via gm_native_gfx_derive_ge_rings) */
    gm_native_gfx12_ge_ring_layout_t ge_rings = {};

    /* Task/Mesh rings (ACE -> GFX) */
    uint32_t task_ring_entries          = 0u;
    uint32_t task_draw_ring_offset      = 0u;
    uint32_t task_draw_ring_bytes       = 0u;
    uint32_t task_payload_stride_bytes  = 0u;
    uint64_t task_payload_ring_offset   = 0ull;
    uint64_t task_payload_ring_bytes    = 0ull;
    uint64_t task_control_block_offset  = 0ull;
    uint32_t task_control_block_bytes   = 0u;
    uint64_t task_total_ring_bytes      = 0ull;

    /* Tessellation factor & offchip rings (per-SE scaled) */
    uint32_t tess_factor_bytes_per_se   = 0u;
    uint32_t tess_factor_total_bytes    = 0u;
    uint32_t tess_factor_ring_size_reg  = 0u; /* VGT_TF_RING_SIZE register value (in dwords) */
    uint32_t tess_offchip_buffers       = 0u;
    uint32_t tess_offchip_block_bytes   = 0u;
    uint64_t tess_offchip_offset        = 0ull;
    uint64_t tess_offchip_total_bytes   = 0ull;
    uint32_t vgt_hs_offchip_param_reg   = 0u; /* VGT_HS_OFFCHIP_PARAM register value */
    uint32_t vgt_tess_distribution_reg  = 0u; /* VGT_TESS_DISTRIBUTION register value */
    uint64_t tess_total_ring_bytes      = 0ull;
};

/* Derive Task/Mesh & Tessellation ring sizing strictly from runtime GPU profile. */
MeshTessStatus derive_mesh_tess_ring_layout(const gm_native_gpu_profile_t *prof,
                                            const MeshTessRingLayoutRequest &req,
                                            MeshTessRingLayout &out_layout,
                                            std::string *out_error = nullptr);

/* ---- Metal 512-Primitive -> GFX12 NGG 256-Primitive Split/Emulation Planner ---- */

struct MeshDispatchPlanRequest {
    bool               has_object_stage             = false;
    uint32_t           object_threads[3]            = {0u, 0u, 0u};
    uint32_t           mesh_threads[3]              = {32u, 1u, 1u};
    uint32_t           grid_dims[3]                 = {1u, 1u, 1u};
    uint32_t           payload_bytes                = 0u;
    uint32_t           max_output_vertices          = 0u;
    uint32_t           max_output_primitives        = 0u;
    uint32_t           mesh_lds_bytes               = 0u;
    MeshOutputTopology topology                     = MeshOutputTopology::Triangle;
    bool               mesh_wave32                  = true;
    bool               mesh_requires_scratch_ring   = false; /* Sets VGT_SHADER_STAGES_EN.NGG_WAVE_ID_EN */
};

struct MeshNggSubpass {
    uint32_t prim_start    = 0u;
    uint32_t prim_count    = 0u; /* Strictly <= 256 */
    uint32_t vert_start    = 0u;
    uint32_t vert_count    = 0u; /* Strictly <= 256 */
    uint32_t ge_max_output_per_subgroup = 0u; /* == vert_count */
    uint32_t ge_ngg_subgrp_cntl         = 0u; /* == prim_count (PRIM_AMP_FACTOR) */
    uint32_t spi_shader_gs_meshlet_exp_alloc = 0u; /* vert_count | (prim_count << 9) */
};

struct MeshDispatchPlan {
    bool               valid                        = false;
    bool               uses_task_stage              = false;
    bool               uses_ngg_split_emulation     = false;
    uint32_t           split_factor                 = 1u; /* 1 (<=256) or 2 (257..512) */
    MeshNggSubpass     subpasses[2]                 = {};
    uint32_t           hw_max_verts_per_subgroup    = 0u; /* Strictly <= 256 */
    uint32_t           hw_max_prims_per_subgroup    = 0u; /* Strictly <= 256 */
    uint32_t           total_mesh_lds_bytes         = 0u; /* Strictly <= 65536 */
    uint32_t           effective_grid_dims[3]       = {};
    uint32_t           vgt_gs_out_prim_type         = 0u;
    uint32_t           ge_max_output_per_subgroup   = 0u;
    uint32_t           ge_ngg_subgrp_cntl           = 0u;
    uint32_t           vgt_shader_stages_en         = 0u;
    uint32_t           vgt_gs_instance_cnt          = 0u;
    uint32_t           vgt_gs_max_vert_out          = 0u;
    uint32_t           spi_shader_gs_meshlet_dim    = 0u;
    uint32_t           spi_shader_gs_meshlet_exp_alloc = 0u;
    uint32_t           spi_shader_gs_meshlet_ctrl   = 0u;
    uint32_t           ge_cntl                      = 0u;
    uint32_t           vgt_primitiveid_en           = 0u;
};

/* Plan Metal task/mesh execution on GFX12 NGG, splitting >256 up to 512 into 2 subpasses. */
MeshTessStatus plan_mesh_dispatch(const gm_native_gpu_profile_t *prof,
                                  const MeshDispatchPlanRequest &req,
                                  MeshDispatchPlan &out_plan,
                                  std::string *out_error = nullptr);

/* ---- Tessellation Pipeline Configuration & Register Encoding ---- */

struct TessPipelineConfig {
    TessDomain        domain                 = TessDomain::Tri;
    TessPartitionMode partition_mode         = TessPartitionMode::Integer;
    TessOutputWinding output_winding         = TessOutputWinding::TriangleCcw;
    uint32_t          input_control_points   = 3u;   /* 1..32 */
    uint32_t          output_control_points  = 3u;   /* 1..32 */
    uint32_t          patches_per_tg         = 0u;   /* 0 => auto-derived from SKU & CP count */
    float             min_tess_factor        = 1.0f; /* 1.0 .. 64.0 */
    float             max_tess_factor        = 64.0f;/* min .. 64.0 */
    uint32_t          hs_lds_bytes           = 0u;   /* Strictly <= 65536 */
    bool              hs_wave32              = true;
    bool              gs_wave32              = true;
};

struct TessEncodedRegs {
    bool     valid                   = false;
    uint32_t vgt_tf_param            = 0u;
    uint32_t vgt_ls_hs_config        = 0u;
    uint32_t vgt_hos_min_tess_level  = 0u;
    uint32_t vgt_hos_max_tess_level  = 0u;
    uint32_t vgt_shader_stages_en    = 0u;
    uint32_t ge_max_output_per_subgrp= 0u;
    uint32_t patches_per_tg          = 0u;
    uint32_t input_control_points    = 0u; /* GFX12 VGT_PRIMITIVE_TYPE[11:6] */
};

MeshTessStatus encode_tess_pipeline_regs(const gm_native_gpu_profile_t *prof,
                                         const TessPipelineConfig &cfg,
                                         TessEncodedRegs &out_regs,
                                         std::string *out_error = nullptr);

/* ---- GFX12 Mesh & Tessellation PM4 Emitters ---- */

struct MeshTaskGfxDispatchDesc {
    uint32_t ring_entry_user_sgpr = 0u; /* SH user SGPR index (0..15) relative to GS_USER_DATA_0 */
    uint32_t xyz_dim_user_sgpr    = 1u; /* SH user SGPR index (0..15) for mesh grid xyz */
    bool     linear_dispatch_en   = false;
    bool     disable_xyz_dim      = false;
};

struct MeshIndirectMultiDesc {
    uint64_t indirect_buffer_va   = 0ull; /* 4B aligned, canonical 48-bit */
    uint32_t data_offset          = 0u;   /* 4B aligned offset from indirect_buffer_va */
    uint32_t draw_count           = 0u;   /* 1..65536 */
    uint32_t stride_bytes         = kMeshIndirectStructMinStrideBytes; /* >= 12, 4B aligned */
    uint32_t xyz_dim_user_sgpr    = 1u;   /* 0..15 */
    uint32_t draw_index_user_sgpr = 2u;   /* 0..15 */
    bool     disable_xyz_dim      = false;
    bool     draw_index_enable    = false;
    bool     count_indirect_enable= false;
    uint64_t count_buffer_va      = 0ull; /* Required & 4B aligned when count_indirect_enable */
};

/* Emit tessellation factor ring & offchip ring setup PM4 into a GFX IB chain. */
MeshTessStatus emit_tess_ring_setup_pm4(gm_native_gfx_ib_chain_t *chain,
                                        const MeshTessRingLayout &rings,
                                        uint64_t tess_factor_ring_va,
                                        std::string *out_error = nullptr);

/* Emit tessellation pipeline state (VGT_TF_PARAM, VGT_LS_HS_CONFIG, HOS limits, GE_MAX_OUTPUT). */
MeshTessStatus emit_tess_pipeline_pm4(gm_native_gfx_ib_chain_t *chain,
                                      const TessEncodedRegs &regs,
                                      std::string *out_error = nullptr);

/* Emit mesh NGG state (GE_MAX_OUTPUT_PER_SUBGROUP, GE_NGG_SUBGRP_CNTL, VGT_GS_OUT_PRIM_TYPE, STAGES). */
MeshTessStatus emit_mesh_state_pm4(gm_native_gfx_ib_chain_t *chain,
                                   const MeshDispatchPlan &plan,
                                   std::string *out_error = nullptr);

/* Emit per-subpass state so split windows run with their own primitive/vertex caps. */
MeshTessStatus emit_mesh_subpass_state_pm4(gm_native_gfx_ib_chain_t *chain,
                                           const MeshDispatchPlan &plan,
                                           uint32_t subpass_index,
                                           std::string *out_error = nullptr);

/* Single-pass emitters for GFX runner loops (emit subpass state + pass shader outside). */
MeshTessStatus emit_dispatch_taskmesh_gfx_pass_pm4(gm_native_gfx_ib_chain_t *chain,
                                                   const MeshDispatchPlan &plan,
                                                   uint32_t subpass_index,
                                                   const MeshTaskGfxDispatchDesc &desc,
                                                   std::string *out_error = nullptr);
MeshTessStatus emit_dispatch_mesh_direct_pass_pm4(gm_native_gfx_ib_chain_t *chain,
                                                  const MeshDispatchPlan &plan,
                                                  uint32_t subpass_index,
                                                  std::string *out_error = nullptr);
MeshTessStatus emit_dispatch_mesh_indirect_multi_pass_pm4(gm_native_gfx_ib_chain_t *chain,
                                                          const MeshDispatchPlan &plan,
                                                          uint32_t subpass_index,
                                                          const MeshIndirectMultiDesc &desc,
                                                          std::string *out_error = nullptr);

/* Emit PKT3_DISPATCH_TASKMESH_GFX (0x4D) for ACE->GFX task/mesh handoff. */
MeshTessStatus emit_dispatch_taskmesh_gfx_pm4(gm_native_gfx_ib_chain_t *chain,
                                              const MeshDispatchPlan &plan,
                                              const MeshTaskGfxDispatchDesc &desc,
                                              std::string *out_error = nullptr);

/* Emit PKT3_DISPATCH_MESH_DIRECT (0x4E) (emitting per-subpass state when split_factor > 1). */
MeshTessStatus emit_dispatch_mesh_direct_pm4(gm_native_gfx_ib_chain_t *chain,
                                             const MeshDispatchPlan &plan,
                                             std::string *out_error = nullptr);

/* Emit SET_BASE + PKT3_DISPATCH_MESH_INDIRECT_MULTI (0x4C). */
MeshTessStatus emit_dispatch_mesh_indirect_multi_pm4(gm_native_gfx_ib_chain_t *chain,
                                                     const MeshDispatchPlan &plan,
                                                     const MeshIndirectMultiDesc &desc,
                                                     std::string *out_error = nullptr);

/* ---- Strict PM4 Validator for Mesh & Tessellation Streams ---- */

struct MeshTessPm4ValidationResult {
    bool           valid                        = false;
    MeshTessStatus status                       = MeshTessStatus::Ok;
    uint32_t       packets_parsed               = 0u;
    uint32_t       taskmesh_gfx_pkts            = 0u;
    uint32_t       mesh_indirect_multi_pkts     = 0u;
    uint32_t       mesh_direct_pkts             = 0u;
    uint32_t       set_base_pkts                = 0u;
    bool           saw_vgt_tf_param             = false;
    uint32_t       last_vgt_tf_param            = 0u;
    bool           saw_ge_max_output            = false;
    uint32_t       last_ge_max_output           = 0u;
    bool           saw_vgt_tf_ring_size         = false;
    uint32_t       last_vgt_tf_ring_size        = 0u;
    bool           saw_vgt_tf_memory_base       = false;
    uint32_t       last_vgt_tf_memory_base      = 0u;
    bool           saw_vgt_hs_offchip_param     = false;
    uint32_t       last_vgt_hs_offchip_param    = 0u;
    std::string    error;
};

/*
 * Decision 4 opt-in gate for pure-native Tessellation runtime wiring:
 * - Default OFF until live RX 9060 XT verification passes.
 * - Requires exact GARNET_NATIVE_TESS="1".
 * - WindowServer is always disabled.
 */
bool native_tess_enabled(const char *env_override = nullptr);
bool native_tess_ready(bool is_windowserver, const char *env_override = nullptr);

struct TessDescriptorValidationInput {
    uint64_t max_tess_factor        = 16u; /* Must be 1..64 */
    uint32_t factor_format          = 0u;  /* 0=Half (matches Metal MTLTessellationFactorFormatHalf) */
    uint32_t cp_index_type          = 0u;  /* 0=None, 1=UInt16, 2=UInt32 */
    uint32_t step_function          = 0u;  /* 0=Constant, 1=PerPatch, 2=PerInstance, 3=PerPatchAndPerInstance */
    uint32_t winding                = 0u;  /* 0=CW, 1=CCW */
    uint32_t partition_mode         = 0u;  /* 0=Pow2, 1=Integer, 2=FractionalOdd, 3=FractionalEven */
    uint32_t input_control_points   = 0u;  /* 0..32 */
};

MeshTessStatus validate_tess_descriptor_params(const TessDescriptorValidationInput &in,
                                               std::string *out_error = nullptr);

MeshTessStatus validate_tess_factor_scale(float scale, std::string *out_error = nullptr);

/* Effective upper tessellation factor clamp matching Apple M5 semantics:
 * fractional_odd stops at the largest odd integer <= max_tess_factor (e.g. 64 -> 63, 16 -> 15). */
float effective_max_tess_factor(TessPartitionMode mode, float max_tess_factor);

/* Quantize tessellationFactorScale through IEEE-754 binary16 round-to-nearest-even
 * (matching Apple GPU half-precision factor scaling before multiplying patch factors). */
float quantize_tess_factor_scale_fp16(float scale);

MeshTessStatus validate_and_quantize_tess_factor_scale(float scale,
                                                       float &out_fp16_scale,
                                                       std::string *out_error = nullptr);

MeshTessStatus validate_tess_factor_buffer_binding(uint64_t gpu_va,
                                                   uint64_t length,
                                                   uint64_t offset,
                                                   uint64_t instance_stride,
                                                   std::string *out_error = nullptr);

struct TessDrawPatchesValidationInput {
    uint64_t control_points_per_patch = 0u;  /* 1..32 */
    uint64_t patch_start              = 0u;
    uint64_t patch_count              = 0u;  /* >= 1 */
    uint64_t instance_count           = 1u;  /* >= 1 */
    uint64_t base_instance            = 0u;
    bool     has_patch_index_buffer   = false;
    uint64_t patch_index_va           = 0ull;
    uint64_t patch_index_len          = 0ull;
    uint64_t patch_index_offset       = 0ull;
    bool     indexed_control_points   = false;
    uint64_t cp_index_va              = 0ull;
    uint64_t cp_index_len             = 0ull;
    uint64_t cp_index_offset          = 0ull;
    uint32_t cp_index_stride          = 0u;  /* 2 (UInt16) or 4 (UInt32) when indexed */
};

MeshTessStatus validate_draw_patches_args(const TessDrawPatchesValidationInput &in,
                                          std::string *out_error = nullptr);

MeshTessPm4ValidationResult validate_mesh_tess_pm4(const uint32_t *dwords, uint32_t len_dw);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MESH_TESS_H */
