/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_rt_bvh8.h - Pure-native GFX12 (RDNA 4) Hardware Ray Tracing BVH8
 * Acceleration Structure host orchestrator, exact memory sizing planner,
 * dual single-level HW-stack vs MLAS software-stack traversal selector,
 * Class A/B GMNIRB1 Wave64 shader bundle selector, and ordered GFX12 PM4
 * compute dispatch + GL2/barrier stream planner.
 *
 * Architectural invariants:
 *  - Zero runtime SPIR-V, zero Vulkan headers/dependencies, zero libvtn.
 *  - Fail-closed on unsupported geometry/instance counts, arithmetic overflow,
 *    unaligned or non-canonical GPU VAs, overlapping scratch/AS memory,
 *    missing/non-Wave64 GMNIRB1 entries, and invalid MLAS stack depth.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_RT_BVH8_H
#define GARNET_METAL_NATIVE_GM_NATIVE_RT_BVH8_H

#include "gm_native_compute_pure.h"
#include "gm_native_nir_bundle.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

/* ---- GFX12 BVH8 hardware constants (exact match with Mesa GFX12 BVH8 ABI) ---- */
inline constexpr uint32_t kNativeRtBvh8NodeBytes            = 128u;
inline constexpr uint32_t kNativeRtBvh8InstanceLeafBytes    = 256u; /* 128B node + 128B user data */
inline constexpr uint32_t kNativeRtBvh8HeaderBytes          = 184u; /* radv_accel_struct_header_gfx12 */
inline constexpr uint32_t kNativeRtBvh8IrHeaderBytes        = 128u; /* aligned vk_ir_header (>=108B) */
inline constexpr uint32_t kNativeRtBvh8IrBoxNodeBytes       = 40u;  /* vk_ir_box_node */
inline constexpr uint32_t kNativeRtBvh8IrTriangleNodeBytes  = 68u;  /* vk_ir_triangle_node */
inline constexpr uint32_t kNativeRtBvh8IrTriangleQuadBytes  = 84u;  /* triangle + quad payload */
inline constexpr uint32_t kNativeRtBvh8IrAabbNodeBytes      = 32u;  /* vk_ir_aabb_node */
inline constexpr uint32_t kNativeRtBvh8IrInstanceNodeBytes  = 104u; /* vk_ir_instance_node */
inline constexpr uint32_t kNativeRtBvh8Key32PairBytes       = 8u;   /* key32_id_pair */
inline constexpr uint32_t kNativeRtBvh8Key64PairBytes       = 12u;  /* key64_id_pair */
inline constexpr uint32_t kNativeRtBvh8MortonReadyBytes     = 8u;   /* morton_ready_count */
inline constexpr uint32_t kNativeRtBvh8PrefixPartBytes      = 8u;   /* vk_prefix_scan_partition */
inline constexpr uint32_t kNativeRtBvh8LbvhNodeInfoBytes    = 16u;  /* lbvh_node_info */
inline constexpr uint32_t kNativeRtBvh8TriEncodeTaskBytes   = 68u;  /* radv_triangle_encode_task */
inline constexpr uint32_t kNativeRtBvh8GeomDataBytes        = 48u;  /* vk_bvh_geometry_data */
inline constexpr uint32_t kNativeRtBvh8AabbBytes            = 24u;  /* vk_aabb */
inline constexpr uint32_t kNativeRtBvh8HwInstInputBytes     = 64u;  /* 3x4 + custom/mask + sbt/flags + bda */

inline constexpr uint32_t kNativeRtAsAlignBytes             = 256u;
inline constexpr uint32_t kNativeRtScratchAlignBytes        = 256u;
inline constexpr uint32_t kNativeRtBvhOffsetAlignBytes      = 128u;
inline constexpr uint32_t kNativeRtMortonWorkgroupSize      = 512u;
inline constexpr uint32_t kNativeRtMortonKvsPerThread       = 2u;
inline constexpr uint32_t kNativeRtPlocWorkgroupSize        = 1024u;
inline constexpr uint32_t kNativeRtPairTriWorkgroupSize     = 256u;
inline constexpr uint32_t kNativeRtWave64SubgroupSize       = 64u;

/* ---- GFX12 hardware traversal stack & MLAS software stack constants ---- */
inline constexpr uint32_t kNativeRtMaxMlasDepth             = 3u;
inline constexpr uint32_t kNativeRtHwStackEntriesSingleRq   = 16u;
inline constexpr uint32_t kNativeRtHwStackEntriesMultiRq    = 8u;
inline constexpr uint32_t kNativeRtHwStackMaxBaseDwords     = 16384u; /* GFX12 14-bit base (<<15) */
inline constexpr uint32_t kNativeRtHwStackStrideThreads     = 32u;
inline constexpr uint32_t kNativeRtSwScratchStackEntries    = 76u;    /* MAX_SCRATCH_STACK_ENTRY_COUNT */
inline constexpr uint32_t kNativeRtMlasLevelStateBytes      = 52u;    /* per-level saved ray/AS state */

/* ---- Metal curves & motion sidecar constants ---- */
inline constexpr uint32_t kNativeRtCurveSegmentSidecarBytes = 64u;    /* 4 x vec4 (pos + radius) */
inline constexpr uint32_t kNativeRtMotionGeomHeaderBytes    = 48u;    /* 'RTMG' header */
inline constexpr uint32_t kNativeRtMotionTriStrideBytes     = 36u;    /* 3 x vec3 */
inline constexpr uint32_t kNativeRtMotionAabbStrideBytes    = 24u;    /* min_xyz, max_xyz */
inline constexpr uint32_t kNativeRtMotionCurveStrideBytes   = 64u;    /* 4 x vec4 */
inline constexpr uint32_t kNativeRtMotionTlasHeaderBytes    = 32u;    /* 'RTMT' header */
inline constexpr uint32_t kNativeRtMotionTlasInstBytes      = 64u;    /* per motion instance */

/* ---- Hard upper bounds (fail-closed limits matching GFX12 BVH8 32-bit offsets) ---- */
inline constexpr uint32_t kNativeRtMaxGeometries            = 65536u;
inline constexpr uint32_t kNativeRtMaxPrimitives            = (1u << 24); /* 16M primitives per AS */
inline constexpr uint32_t kNativeRtMaxInstances             = (1u << 22); /* 4M instances per TLAS */
inline constexpr uint32_t kNativeRtMaxMotionKeyframes       = 1024u;
inline constexpr uint32_t kNativeRtMaxCurveSubSplits        = 8u;

/* Dedicated Class B kind code for GFX12 BVH8 RT bundles (distinct from FSR3 ClassB_Fx). */
inline constexpr Gmnirb1ShaderKind kGmnirb1KindClassBRtBvh8 = static_cast<Gmnirb1ShaderKind>(6u);

/* ---- Exact GFX12 BVH8 header layout mirror (zero Vulkan dependency) ---- */
struct NativeRtBvh8Aabb {
    float min_xyz[3];
    float max_xyz[3];
};

struct NativeRtBvh8BoxChild {
    uint32_t dword0;
    uint32_t dword1;
    uint32_t dword2;
};

struct NativeRtBvh8AccelHeader {
    uint32_t            bvh_offset;
    uint32_t            root_flags;
    NativeRtBvh8Aabb    aabb;
    uint64_t            compacted_size;
    uint64_t            serialization_size;
    uint32_t            copy_dispatch_size[3];
    uint32_t            padding1;
    uint64_t            size;
    uint32_t            geometry_type;
    uint32_t            geometry_count;
    uint64_t            leaf_nodes_offset;
    uint64_t            primitive_count;
    uint64_t            instance_count;
    uint32_t            leaf_node_offsets_offset;
    uint32_t            build_flags;
    uint32_t            type;
    uint32_t            padding2;
    uint32_t            update_dispatch_size[3];
    uint32_t            instance_child_count_exponents;
    NativeRtBvh8BoxChild instance_children[4];
};
static_assert(sizeof(NativeRtBvh8Aabb) == kNativeRtBvh8AabbBytes, "BVH8 AABB size");
static_assert(sizeof(NativeRtBvh8AccelHeader) == kNativeRtBvh8HeaderBytes,
              "GFX12 BVH8 header must match Mesa 184-byte layout");

/* ---- Status codes ---- */
enum class NativeRtBvh8Status : uint8_t {
    Ok                        = 0u,
    InvalidArg                = 1u,
    UnsupportedGeometryKind   = 2u,
    UnsupportedCountOrLimit   = 3u,
    ArithmeticOverflow        = 4u,
    MisalignedVa              = 5u,
    NonCanonicalVa            = 6u,
    OverlappingMemoryRange    = 7u,
    BufferTooSmall            = 8u,
    InvalidCurveConfig        = 9u,
    InvalidMotionConfig       = 10u,
    InvalidInstanceConfig     = 11u,
    UnsupportedMlasDepth      = 12u,
    BundleNotLoaded           = 13u,
    BundleEntryMissing        = 14u,
    BundleEntryWrongKind      = 15u,
    BundleWave64Violation     = 16u,
    InvalidGpuProfile         = 17u,
    Pm4EmitFailed             = 18u,
};

const char *native_rt_bvh8_status_name(NativeRtBvh8Status status);

/* ---- Acceleration structure & geometry enums ---- */
enum class NativeRtAsLevel : uint8_t {
    Blas  = 0u, /* Bottom-level acceleration structure */
    Tlas  = 1u, /* Top-level acceleration structure */
    Mdlas = 2u, /* Mid-level acceleration structure (MLAS) */
};

enum class NativeRtGeometryKind : uint8_t {
    Triangles       = 0u,
    Aabbs           = 1u,
    Curves          = 2u,
    MotionTriangles = 3u,
    MotionAabbs     = 4u,
    MotionCurves    = 5u,
    Instances       = 6u,
};

enum class NativeRtBuildMode : uint8_t {
    Build   = 0u,
    Refit   = 1u, /* Update existing BVH8 in-place or out-of-place */
    Compact = 2u, /* Compact copy using compacted_size header */
};

enum class NativeRtInternalBuilder : uint8_t {
    Lbvh   = 0u, /* Fast build / small leaf count (<= 4) */
    Ploc   = 1u, /* High-quality BLAS build */
    Hploc  = 2u, /* High-quality TLAS/MDLAS instance build (64-bit Morton keys) */
    Update = 3u, /* In-place / out-of-place GFX12 BVH8 refit */
};

enum NativeRtUsageFlags : uint32_t {
    NATIVE_RT_USAGE_NONE                    = 0u,
    NATIVE_RT_USAGE_ALLOW_REFIT             = 1u << 0,
    NATIVE_RT_USAGE_PREFER_FAST_BUILD       = 1u << 1,
    NATIVE_RT_USAGE_EXTENDED_LIMITS         = 1u << 2,
    NATIVE_RT_USAGE_PREFER_FAST_TRACE       = 1u << 3,
    NATIVE_RT_USAGE_MINIMIZE_MEMORY         = 1u << 4,
    NATIVE_RT_USAGE_ALLOW_COMPACTION        = 1u << 5,
    NATIVE_RT_USAGE_ALLOW_DATA_ACCESS       = 1u << 6,
    NATIVE_RT_USAGE_KNOWN_MASK              = (1u << 7) - 1u,
};

enum class NativeRtCurveType : uint8_t {
    Round = 0u,
    Flat  = 1u,
};

enum class NativeRtCurveBasis : uint8_t {
    BSpline    = 0u,
    CatmullRom = 1u,
    Linear     = 2u,
    Bezier     = 3u,
};

enum class NativeRtMotionBorderMode : uint8_t {
    Clamp  = 0u,
    Vanish = 1u,
};

enum class NativeRtInstanceDescFormat : uint8_t {
    Default        = 0u, /* 64 bytes */
    UserId         = 1u, /* 68 bytes */
    Motion         = 2u, /* 44 bytes */
    Indirect       = 3u, /* 72 bytes */
    IndirectMotion = 4u, /* 48 bytes */
};

enum class NativeRtMatrixLayout : uint8_t {
    ColumnMajor = 0u, /* Metal default packed_float4x3 -> needs transpose */
    RowMajor    = 1u,
};

/* ---- Geometry / instance descriptor inputs ---- */
struct NativeRtCurveSpec {
    NativeRtCurveType  curve_type = NativeRtCurveType::Round;
    NativeRtCurveBasis basis = NativeRtCurveBasis::BSpline;
    uint32_t           segment_control_point_count = 4u;
    uint32_t           sub_splits = 1u; /* 1..8 AABB subdivisions per curve segment */
    uint32_t           control_point_count = 0u;
    uint32_t           control_point_stride = 12u;
    uint32_t           radius_stride = 4u;
};

struct NativeRtMotionSpec {
    uint32_t                 keyframe_count = 1u;
    float                    start_time = 0.0f;
    float                    end_time = 1.0f;
    NativeRtMotionBorderMode start_border = NativeRtMotionBorderMode::Clamp;
    NativeRtMotionBorderMode end_border = NativeRtMotionBorderMode::Clamp;
};

struct NativeRtGeometryDesc {
    NativeRtGeometryKind kind = NativeRtGeometryKind::Triangles;
    uint32_t             primitive_count = 0u;
    uint32_t             vertex_stride = 12u;
    uint32_t             index_bytes = 0u; /* 0 = non-indexed, 2 = uint16, 4 = uint32 */
    bool                 opaque = true;
    bool                 has_transform = false;
    uint64_t             data_va = 0ull;       /* vertices / AABBs / curve CPs / motion table */
    uint64_t             index_va = 0ull;      /* optional index buffer VA */
    uint64_t             transform_va = 0ull;  /* optional 3x4 transform VA (16B aligned) */
    uint64_t             aux_va = 0ull;        /* curve radius VA or motion keyframe addr VA */
    NativeRtCurveSpec    curve = {};
    NativeRtMotionSpec   motion = {};
};

struct NativeRtInstanceDesc {
    uint32_t                   instance_count = 0u;
    NativeRtInstanceDescFormat format = NativeRtInstanceDescFormat::Default;
    NativeRtMatrixLayout       matrix_layout = NativeRtMatrixLayout::ColumnMajor;
    uint32_t                   stride_bytes = 64u;
    bool                       has_motion_transforms = false;
    uint32_t                   motion_transform_count = 0u;
    uint64_t                   instances_va = 0ull;
    uint64_t                   blas_table_va = 0ull;
    uint32_t                   blas_table_count = 0u;
    uint64_t                   motion_transforms_va = 0ull;
};

struct NativeRtBvh8BuildRequest {
    NativeRtAsLevel                   level = NativeRtAsLevel::Blas;
    NativeRtBuildMode                 mode = NativeRtBuildMode::Build;
    uint32_t                          usage_flags = NATIVE_RT_USAGE_NONE;
    bool                              require_va_validation = false;
    bool                              in_place_refit = false;
    uint64_t                          src_as_va = 0ull;
    uint64_t                          dst_as_va = 0ull;
    uint64_t                          dst_as_capacity = 0ull;
    uint64_t                          scratch_va = 0ull;
    uint64_t                          scratch_capacity = 0ull;
    uint64_t                          sidecar_va = 0ull;
    uint64_t                          sidecar_capacity = 0ull;
    std::vector<NativeRtGeometryDesc> geometries;
    NativeRtInstanceDesc              instances = {};
};

/* ---- Exact GFX12 BVH8 memory sizing & layout output ---- */
struct NativeRtBvh8MemoryPlan {
    NativeRtAsLevel         level = NativeRtAsLevel::Blas;
    NativeRtInternalBuilder builder = NativeRtInternalBuilder::Lbvh;
    bool                    u64_morton_keys = false;
    bool                    pair_compress_triangles = false;
    bool                    batch_compress_triangles = false;
    bool                    write_leaf_node_offsets = false;
    bool                    needs_instance_transpose = false;
    bool                    needs_curve_expansion = false;
    bool                    needs_motion_expansion = false;

    uint32_t                total_leaf_count = 0u;
    uint32_t                hw_leaf_count = 0u;
    uint32_t                ir_internal_node_count = 0u;
    uint32_t                hw_internal_node_count = 0u;

    /* Acceleration structure layout offsets (within dst AS buffer) */
    uint64_t                header_bytes = 0ull;
    uint64_t                leaf_node_offsets_offset = 0ull;
    uint64_t                bvh_offset = 0ull;
    uint64_t                leaf_nodes_offset = 0ull;
    uint64_t                internal_nodes_offset = 0ull;
    uint64_t                result_bytes = 0ull;          /* 256B aligned total AS bytes */
    uint64_t                compacted_min_bytes = 0ull;   /* 256B aligned minimum compacted bound */

    /* Build scratch layout offsets (within build scratch buffer) */
    uint64_t                scratch_header_offset = 0ull;
    uint64_t                scratch_sort_buf0_offset = 0ull;
    uint64_t                scratch_sort_buf1_offset = 0ull;
    uint64_t                scratch_sort_internal_offset = 0ull;
    uint64_t                scratch_hploc_ranges_offset = 0ull;
    uint64_t                scratch_encode_offset = 0ull;
    uint64_t                scratch_ir_offset = 0ull;
    uint64_t                scratch_ir_internal_offset = 0ull;
    uint64_t                scratch_instance_staging_offset = 0ull;
    uint64_t                scratch_aux_aabb_offset = 0ull;
    uint64_t                build_scratch_bytes = 0ull;   /* 256B aligned build scratch */

    /* Update/Refit scratch layout offsets */
    uint64_t                update_geom_data_offset = 0ull;
    uint64_t                update_bounds_offset = 0ull;
    uint64_t                update_ready_count_offset = 0ull;
    uint64_t                update_scratch_bytes = 0ull;  /* 256B aligned refit scratch */

    /* Sidecar storage for curve segments / motion keyframes (0 for static tri/aabb/inst) */
    uint64_t                sidecar_bytes = 0ull;

    /* Dispatch dimension helpers */
    uint32_t                morton_sort_dispatch_groups = 0u;
    uint32_t                morton_sort_passes = 0u;
};

/* ---- Dual Traversal Stack Selector: Single-level HW Stack vs MLAS Software Stack ---- */
enum class NativeRtTraversalStackKind : uint8_t {
    HwBvhStackRtnLds = 0u, /* GFX12 ds_bvh_stack_rtn in LDS (single-level TLAS->BLAS only) */
    SwSharedLdsStack = 1u, /* Software ring stack in LDS (single-level fallback or MLAS small) */
    MlasSoftwareStack = 2u,/* MLAS multi-level software stack in scratch + per-level state */
    SwScratchStack   = 3u, /* Single-level scratch software stack (non-compute / array / LDS full) */
};

struct NativeRtTraversalStackRequest {
    bool     is_compute_stage = true;
    bool     ray_query_is_array = false;
    bool     allow_multi_level = false;
    uint32_t max_instance_depth = 1u;   /* 1 = TLAS->BLAS; 2..3 = MLAS */
    uint32_t active_ray_queries = 1u;   /* Number of concurrent ray queries per thread */
    uint32_t workgroup_size[3] = {64u, 1u, 1u};
    uint32_t wave_size = 64u;           /* 32 or 64 */
    uint32_t existing_lds_bytes = 0u;
    uint32_t existing_scratch_bytes_per_lane = 0u;
};

struct NativeRtTraversalStackPlan {
    NativeRtTraversalStackKind stack_kind = NativeRtTraversalStackKind::SwScratchStack;
    bool                       use_bvh_stack_rtn_amd = false;
    bool                       use_shared_lds_stack = false;
    bool                       mlas_enabled = false;
    uint32_t                   max_instance_depth = 1u;
    uint32_t                   stack_entries_per_lane = 0u;
    uint32_t                   lds_stack_base_offset = 0u;
    uint32_t                   lds_stack_bytes = 0u;
    uint32_t                   total_lds_bytes = 0u;
    uint32_t                   hw_stack_max_base_dwords = 0u;
    uint32_t                   scratch_bytes_per_lane = 0u;
    uint32_t                   scratch_bytes_per_wave = 0u; /* GFX12 256B odd-interleaved */
    uint32_t                   scratch_tmpring_size = 0u;
    uint64_t                   total_scratch_pool_bytes = 0ull;
};

/* ---- Class A & Class B GMNIRB1 BVH8 Pass Identifiers ---- */
enum class NativeRtBvh8Pass : uint8_t {
    InstanceTranspose = 0u, /* Class A: Metal 4x3 instance -> GFX12 BVH8 instance staging */
    CurvesExpand      = 1u, /* Class B: Metal 3.1 curves -> AABBs + curve sidecar */
    MotionBlasExpand  = 2u, /* Class B: Motion BLAS keyframes -> union AABBs + sidecar */
    MotionTlasExpand  = 3u, /* Class B: Motion TLAS instances -> proxy instances + sidecar */
    Leaf              = 4u, /* Class B: Mesa BVH8 leaf IR emission */
    MortonSort32      = 5u, /* Class B: Mesa 32-bit Morton code radix/merge sort */
    MortonSort64      = 6u, /* Class B: Mesa 64-bit Morton code sort (TLAS/MDLAS) */
    PairTriangles     = 7u, /* Class B: Mesa quad/pair triangle pass */
    IdPrefixSum       = 8u, /* Class B: Mesa active primitive ID prefix sum */
    LbvhMain          = 9u, /* Class B: Mesa LBVH topology construction */
    LbvhGenerateIr    = 10u,/* Class B: Mesa LBVH IR box generation */
    Ploc              = 11u,/* Class B: Mesa PLOC internal node builder */
    Hploc             = 12u,/* Class B: Mesa HPLOC internal node builder */
    Encode            = 13u,/* Class B: Mesa GFX12 triangle batch encode (encode_gfx12) */
    EncodeGeneric     = 14u,/* Class B: Mesa GFX12 non-batch encode (encode_gfx12) */
    EncodeOffsets     = 15u,/* Class B: Mesa GFX12 encode with leaf-offset table */
    EncodePair        = 16u,/* Class B: Mesa GFX12 pair-compress triangle encode */
    EncodeCompact     = 17u,/* Class B: Mesa GFX12 triangle batch compress pass 1 */
    EncodeCompactRetry= 18u,/* Class B: Mesa GFX12 triangle batch compress pass 2 */
    HeaderInit        = 19u,/* Class B: Mesa GFX12 accel_struct header init */
    Update            = 20u,/* Class B: Mesa GFX12 refit/update (update_gfx12) */
    Copy              = 21u,/* Class B: Mesa GFX12 copy / compaction */
    CopyAddrs         = 22u,/* Class B: Mesa GFX12 deserialize address fixup */
    Count             = 23u,
};

const char *native_rt_bvh8_pass_entry_name(NativeRtBvh8Pass pass);
Gmnirb1ShaderKind native_rt_bvh8_pass_expected_kind(NativeRtBvh8Pass pass);
bool native_rt_bvh8_pass_requires_wave64(NativeRtBvh8Pass pass);

struct NativeRtBvh8PassShader {
    NativeRtBvh8Pass pass = NativeRtBvh8Pass::Encode;
    uint64_t         code_va = 0ull;
    uint32_t         rsrc1 = 0u;
    uint32_t         rsrc2 = 0u;
    uint32_t         rsrc3 = 0u;
    uint32_t         workgroup_size[3] = {64u, 1u, 1u};
    uint32_t         wave_size = 64u;
    uint32_t         elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    uint32_t         lds_bytes = 0u;
    bool             valid = false;
};

struct NativeRtBvh8PassStep {
    NativeRtBvh8Pass         pass = NativeRtBvh8Pass::Encode;
    const char              *entry_name = nullptr;
    uint32_t                 workgroup_size[3] = {64u, 1u, 1u};
    uint32_t                 groups[3] = {1u, 1u, 1u};
    bool                     is_indirect = false;
    uint64_t                 indirect_args_va = 0ull;
    gm_native_barrier_kind_t barrier_before = GM_NATIVE_BARRIER_L0_COHERENT;
    bool                     emit_barrier_before = false;
    uint64_t                 push_args_va = 0ull;
    uint32_t                 push_args_bytes = 0u;
};

struct NativeRtBvh8DispatchPlan {
    NativeRtBvh8MemoryPlan            memory = {};
    std::vector<NativeRtBvh8PassStep> steps;
    bool                              emit_host_visible_end_barrier = true;
};

struct NativeRtBvh8Pm4Result {
    std::vector<uint32_t> dwords;
    uint32_t              direct_dispatches = 0u;
    uint32_t              indirect_dispatches = 0u;
    uint32_t              l0_barriers = 0u;
    uint32_t              indirect_barriers = 0u;
    uint32_t              host_barriers = 0u;
    uint32_t              wave64_dispatches = 0u;
};

/* ---- Public API ---- */

/* Validate request and compute exact GFX12 BVH8 memory/scratch/compaction sizing. */
NativeRtBvh8Status native_rt_bvh8_plan_memory(const NativeRtBvh8BuildRequest &req,
                                              NativeRtBvh8MemoryPlan &out_plan);

/* Select single-level GFX12 HW stack (bvh_stack_rtn_amd) vs MLAS software stack. */
NativeRtBvh8Status native_rt_bvh8_select_traversal_stack(
    const gm_native_gpu_profile_t &gpu_profile,
    const NativeRtTraversalStackRequest &req,
    NativeRtTraversalStackPlan &out_plan);

/* Select & validate a GMNIRB1 bundle entry for a BVH8 pass (enforces Wave64 for Class B). */
NativeRtBvh8Status native_rt_bvh8_select_bundle_entry(const Gmnirb1Bundle &bundle,
                                                      NativeRtBvh8Pass pass,
                                                      const Gmnirb1EntryView **out_entry);

/* Build ordered pass sequence (with GL2/L0/indirect barrier annotations) verified against bundle. */
NativeRtBvh8Status native_rt_bvh8_build_dispatch_plan(const NativeRtBvh8BuildRequest &req,
                                                      const Gmnirb1Bundle &bundle,
                                                      NativeRtBvh8DispatchPlan &out_plan);

/* Emit ordered GFX12 PM4 compute command stream for a planned BVH8 build/refit/compact sequence. */
NativeRtBvh8Status native_rt_bvh8_emit_pm4(
    const gm_native_gpu_profile_t &gpu_profile,
    const NativeRtBvh8DispatchPlan &plan,
    const NativeRtBvh8PassShader shaders[static_cast<size_t>(NativeRtBvh8Pass::Count)],
    uint64_t stage_table_base_va,
    uint64_t zero_page_va,
    NativeRtBvh8Pm4Result &out_pm4);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_RT_BVH8_H */
