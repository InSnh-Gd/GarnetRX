/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_icb.h - Pure-native GFX12 (RDNA 4) GPU Indirect Command Buffer (ICB)
 * command slot ABI, host-validated PSO state mirror tables, deterministic PM4
 * expansion evaluators, IB-chain splitting, PM4 validator, and Class A GMNIRB1
 * ("icb_expand_compute" / "icb_expand_draw") dispatch planners.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_ICB_H
#define GARNET_METAL_NATIVE_GM_NATIVE_ICB_H

#include "gm_native_compute_pure.h"
#include "gm_native_gfx_pure.h"
#include "gm_native_nir_bundle.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native {

/* ---- ABI Magic, Limits & Fixed GFX12 PM4 Slot Strides ---- */

inline constexpr uint32_t kNativeIcbMagic                  = 0x4E494342u; /* 'NICB' */
inline constexpr uint32_t kNativeIcbMaxCommands            = 65536u;
inline constexpr uint32_t kNativeIcbMaxPsoCount            = 4096u;
inline constexpr uint32_t kNativeIcbMaxBufferBindings      = 31u; /* Metal slots 0..30; 31 = stage table */
inline constexpr uint32_t kNativeIcbMaxTgMemBindings       = 32u;
inline constexpr uint32_t kNativeIcbMaxIbChunks            = 64u;
inline constexpr uint32_t kNativeIcbMaxIbDwords            = GM_NATIVE_IB_CNTL_SIZE_MASK; /* 0xFFFFF */
inline constexpr uint32_t kNativeIcbDefaultMaxCmdsPerIb    = 256u;
inline constexpr uint64_t kNativeIcbMaxTotalIbBytes        = 64ull * 1024ull * 1024ull;
inline constexpr uint32_t kNativeIcbIbChunkAlignBytes      = 256u;
inline constexpr uint32_t kNativeIcbStageTableStrideBytes  = 512u; /* >= 448B Stage Binding Table (incl. runtime local size), 64B aligned */
inline constexpr uint32_t kNativeIcbChainTailDwords        = 8u;   /* 4x NOP1 + 4-dw PKT3_INDIRECT_BUFFER */

/* Fixed 8-dword-aligned per-slot PM4 windows for lock-free parallel GPU expansion:
 * - Compute worst case: barrier(10) + PGM(4) + RSRC12(4) + RSRC3(3) + LIMITS(3) +
 *   NUM_THREAD(5) + USER_DATA(2+16) + DISPATCH_DIRECT(5) = 52 dw -> 56 dw.
 * - Draw worst case: GS_HI(3) + GS_R3(3) + GS_BLK(6) + PS_R3(3) + PS_BLK(7) +
 *   GS_OUT_CFG(3) + GS_USER(18) + PS_USER(18) + PRIM(3) + OUTPRIM(3) + INST(2) +
 *   BASE_VTX(3) + BASE_INST(3) + IDX_TYPE(3) + DRAW_INDEX_2(6) + VRS_WA_BOP(8) = 92 dw -> 96 dw. */
inline constexpr uint32_t kNativeIcbComputeSlotPm4Dwords   = 56u;
inline constexpr uint32_t kNativeIcbDrawSlotPm4Dwords      = 96u;

inline constexpr const char *kNativeIcbBundleEntryCompute  = "icb_expand_compute";
inline constexpr const char *kNativeIcbBundleEntryDraw     = "icb_expand_draw";
inline constexpr uint32_t    kNativeIcbExpandWorkgroupX    = 64u;

/* ---- Status & Classification Enums ---- */

enum class NativeIcbStatus : uint8_t {
    Ok                  = 0u,
    InvalidArg          = 1u,
    UnsupportedGpu      = 2u,
    RangeOutOfBounds    = 3u,
    BudgetExceeded      = 4u,
    MisalignedAddress   = 5u,
    NonCanonicalAddress = 6u,
    BufferOverlap       = 7u,
    InvalidPsoMirror    = 8u,
    PsoIdOutOfBounds    = 9u,
    InvalidSlot         = 10u,
    IbChainOverflow     = 11u,
    MalformedPm4        = 12u,
    ForbiddenSpirvMagic = 13u,
};

const char *native_icb_status_name(NativeIcbStatus status);

enum class NativeIcbComputeKind : uint32_t {
    Empty                     = 0u,
    ConcurrentDispatch        = 1u,
    ConcurrentDispatchThreads = 2u,
};

enum class NativeIcbDrawKind : uint32_t {
    Empty       = 0u,
    Draw        = 1u,
    DrawIndexed = 2u,
};

enum class NativeIcbPrimitiveType : uint32_t {
    Point         = 0u,
    Line          = 1u,
    LineStrip     = 2u,
    Triangle      = 3u,
    TriangleStrip = 4u,
};

enum class NativeIcbIndexType : uint32_t {
    UInt16 = 0u,
    UInt32 = 1u,
};

/* Metal ICB allowed command type masks (compute and render must never mix). */
enum NativeIcbCommandBit : uint32_t {
    NATIVE_ICB_CMD_BIT_DRAW                        = 1u << 0,
    NATIVE_ICB_CMD_BIT_DRAW_INDEXED                = 1u << 1,
    NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH         = 1u << 5,
    NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH_THREADS = 1u << 6,
    NATIVE_ICB_CMD_MASK_RENDER                     = 0x03u,
    NATIVE_ICB_CMD_MASK_COMPUTE                    = 0x60u,
};

/* Per-slot flags (written by CPU encoder or GPU shader). */
enum NativeIcbSlotFlags : uint32_t {
    NATIVE_ICB_SLOT_FLAG_NONE         = 0u,
    NATIVE_ICB_SLOT_FLAG_PIPELINE_SET = 1u << 0,
    NATIVE_ICB_SLOT_FLAG_INVALID      = 1u << 1,
    NATIVE_ICB_SLOT_FLAG_BARRIER      = 1u << 2,
    NATIVE_ICB_SLOT_FLAG_STAGE_IN     = 1u << 3,
    NATIVE_ICB_SLOT_FLAG_DISABLED     = 1u << 4,
};

/* ICB range / expansion policy flags. */
enum NativeIcbRangeFlags : uint32_t {
    NATIVE_ICB_FLAG_NONE               = 0u,
    NATIVE_ICB_FLAG_INHERIT_PIPELINE   = 1u << 0,
    NATIVE_ICB_FLAG_INHERIT_BUFFERS    = 1u << 1,
    NATIVE_ICB_FLAG_USE_INDIRECT_RANGE = 1u << 2,
    NATIVE_ICB_FLAG_STRICT_FAIL_CLOSED = 1u << 3,
};

/* PSO mirror flags. */
enum NativeIcbPsoMirrorFlags : uint32_t {
    NATIVE_ICB_PSO_FLAG_VALID          = 1u << 0,
    NATIVE_ICB_PSO_FLAG_GS_WAVE32      = 1u << 1,
    NATIVE_ICB_PSO_FLAG_PS_WAVE32      = 1u << 2,
    NATIVE_ICB_PSO_FLAG_HAS_VRS_EXPORT = 1u << 3,
};

/* ---- GPU-Visible Command Slot & Mirror ABI Structs ---- */

/* 384-byte (64B aligned) compute ICB command slot. */
struct NativeIcbComputeSlot {
    uint32_t kind               = 0u; /* NativeIcbComputeKind */
    uint32_t flags              = 0u; /* NativeIcbSlotFlags */
    uint32_t pso_id             = 0u; /* Index into read-only NativeIcbComputePsoMirror[] */
    uint32_t kernel_bind_mask   = 0u; /* Bits 0..30 */
    uint32_t tg_mem_mask        = 0u; /* Bits 0..31 */
    uint32_t total_tg_mem_bytes = 0u; /* Must be 16B aligned and <= PSO max_lds_bytes */
    uint32_t grid_size[3]       = {}; /* threadgroupsPerGrid or threadsPerGrid */
    uint32_t threadgroup_size[3]= {}; /* threadsPerThreadgroup (product <= 1024) */
    uint32_t stage_in_origin[3] = {};
    uint32_t stage_in_size[3]   = {};
    uint64_t stage_table_va     = 0ull;
    uint64_t s2_s3_value        = 0ull;
    uint64_t kernel_buffer_vas[kNativeIcbMaxBufferBindings] = {};
    /* reserved[0..11] store per-index dynamic threadgroup lengths for host inspection
     * (getThreadgroupMemoryLengthAtIndex:); expanders ignore this region. */
    uint32_t reserved[12]       = {};
};
static_assert(sizeof(NativeIcbComputeSlot) == 384u, "NativeIcbComputeSlot ABI size");
static_assert(offsetof(NativeIcbComputeSlot, grid_size) == 24u, "grid_size offset");
static_assert(offsetof(NativeIcbComputeSlot, stage_table_va) == 72u, "stage_table_va offset");
static_assert(offsetof(NativeIcbComputeSlot, kernel_buffer_vas) == 88u, "kernel_buffer_vas offset");

/* 640-byte (64B aligned) render ICB command slot. */
struct NativeIcbDrawSlot {
    uint32_t kind                 = 0u; /* NativeIcbDrawKind */
    uint32_t primitive_type       = 0u; /* NativeIcbPrimitiveType */
    uint32_t index_type           = 0u; /* NativeIcbIndexType */
    uint32_t flags                = 0u; /* NativeIcbSlotFlags */
    uint32_t pso_id               = 0u; /* Index into read-only NativeIcbRenderPsoMirror[] */
    uint32_t vertex_bind_mask     = 0u; /* Bits 0..30 */
    uint32_t fragment_bind_mask   = 0u; /* Bits 0..30 */
    uint32_t vertex_or_index_count= 0u;
    uint32_t instance_count       = 0u;
    uint32_t first_vertex_or_index= 0u;
    int32_t  base_vertex          = 0;
    uint32_t base_instance        = 0u;
    uint32_t max_index_count      = 0u;
    uint32_t reserved0            = 0u;
    uint64_t index_buffer_va      = 0ull;
    uint64_t vs_stage_table_va    = 0ull;
    uint64_t ps_stage_table_va    = 0ull;
    uint64_t vertex_buffer_vas[kNativeIcbMaxBufferBindings]   = {};
    uint64_t fragment_buffer_vas[kNativeIcbMaxBufferBindings] = {};
    uint64_t reserved_tail[8]     = {};
};
static_assert(sizeof(NativeIcbDrawSlot) == 640u, "NativeIcbDrawSlot ABI size");
static_assert(offsetof(NativeIcbDrawSlot, pso_id) == 16u, "draw pso_id offset");
static_assert(offsetof(NativeIcbDrawSlot, index_buffer_va) == 56u, "index_buffer_va offset");
static_assert(offsetof(NativeIcbDrawSlot, vertex_buffer_vas) == 80u, "vertex_buffer_vas offset");
static_assert(offsetof(NativeIcbDrawSlot, fragment_buffer_vas) == 328u, "fragment_buffer_vas offset");

/* 64-byte read-only host-validated compute PSO mirror entry.
 * Expander shaders read shader code VA and RSRC registers strictly from this table.
 * reserved0 carries the host mirror index so GPU argument-buffer handles can
 * resolve NativeIcbComputeSlot::pso_id without CPU scanning. */
struct NativeIcbComputePsoMirror {
    uint64_t code_va                 = 0ull; /* 256B aligned, canonical 48-bit GFX12 ISA */
    uint32_t rsrc1                   = 0u;
    uint32_t rsrc2                   = 0u;
    uint32_t rsrc3                   = 0u;
    uint32_t compute_resource_limits = 0u; /* 0 => derived dynamically from GPU profile */
    uint32_t wave_size               = 32u;
    uint32_t num_user_sgprs          = 4u; /* 2..16 */
    uint32_t inline_buffer_mask      = 0u; /* Up to 6 inline slots in bits 0..30 */
    uint32_t max_lds_bytes           = GM_NATIVE_GFX12_MAX_LDS_BYTES;
    uint32_t default_threads[3]      = {64u, 1u, 1u};
    uint32_t flags                   = 0u; /* NativeIcbPsoMirrorFlags */
    uint32_t elf_e_flags             = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    uint32_t reserved0               = 0u; /* Host mirror table index for GPU handles */
};
static_assert(sizeof(NativeIcbComputePsoMirror) == 64u, "NativeIcbComputePsoMirror ABI size");

/* 96-byte read-only host-validated render PSO mirror entry (GFX12 NGG-VS + PS). */
struct NativeIcbRenderPsoMirror {
    uint64_t gs_code_va           = 0ull; /* 256B aligned, canonical 48-bit */
    uint64_t ps_code_va           = 0ull; /* 256B aligned, canonical 48-bit */
    uint32_t gs_rsrc1             = 0u;
    uint32_t gs_rsrc2             = 0u;
    uint32_t gs_rsrc3             = 0xFFFFFDFDu;
    uint32_t gs_rsrc4             = (127u << 16) | (1u << 11) | 0x3FFu;
    uint32_t ps_rsrc1             = 0u;
    uint32_t ps_rsrc2             = 0u;
    uint32_t ps_rsrc3             = 0x0000FFFFu;
    uint32_t ps_rsrc4             = (1u << 10) | 0x3FFu;
    uint32_t spi_gs_out_config_ps = 0u;
    uint32_t gs_num_user_sgprs    = 4u; /* 2..16 */
    uint32_t ps_num_user_sgprs    = 4u; /* 2..16 */
    uint32_t gs_inline_buffer_mask= 0u; /* Up to 6 inline vertex slots */
    uint32_t ps_inline_buffer_mask= 0u; /* Up to 6 inline fragment slots */
    uint32_t flags                = 0u; /* NativeIcbPsoMirrorFlags */
    uint32_t elf_e_flags          = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    uint32_t address32_hi         = 0u; /* Optional upper-32 VA pin when non-zero */
    uint32_t reserved[4]          = {};
};
static_assert(sizeof(NativeIcbRenderPsoMirror) == 96u, "NativeIcbRenderPsoMirror ABI size");

/* 8-byte GPU indirect execution range matching MTLIndirectCommandBufferExecutionRange. */
struct NativeIcbIndirectRange {
    uint32_t location = 0u;
    uint32_t length   = 0u;
};
static_assert(sizeof(NativeIcbIndirectRange) == 8u, "NativeIcbIndirectRange ABI size");

/* 128-byte GPU params block consumed by Class A GMNIRB1 icb_expand_compute / icb_expand_draw. */
struct NativeIcbRangeParams {
    uint32_t magic                   = kNativeIcbMagic;
    uint32_t flags                   = NATIVE_ICB_FLAG_NONE;
    uint32_t direct_location         = 0u;
    uint32_t direct_length           = 0u;
    uint32_t max_commands            = 0u;
    uint32_t max_commands_per_ib     = kNativeIcbDefaultMaxCmdsPerIb;
    uint32_t pso_table_count         = 0u;
    uint32_t parent_pso_id           = 0u;
    uint32_t slot_pm4_stride_dw      = 0u;
    uint32_t ib_chunk_count          = 0u;
    uint32_t ib_chunk_cap_dw         = 0u;
    uint32_t allowed_cmd_mask        = 0u;
    uint64_t icb_slots_va            = 0ull;
    uint64_t pso_table_va            = 0ull;
    uint64_t indirect_range_va       = 0ull;
    uint64_t out_ib_base_va          = 0ull;
    uint64_t out_ib_budget_bytes     = 0ull;
    uint64_t out_stage_table_base_va = 0ull;
    uint64_t zero_page_va            = 0ull;
    uint32_t parent_buffer_count     = 0u;
    uint32_t gc_version              = GM_NATIVE_GC_12_0_0_NAVI44;
    uint32_t num_se                  = 2u;
    uint32_t num_cu                  = 32u;
    uint32_t reserved[2]             = {};
};
static_assert(sizeof(NativeIcbRangeParams) == 128u, "NativeIcbRangeParams ABI size");
static_assert(offsetof(NativeIcbRangeParams, icb_slots_va) == 48u, "icb_slots_va offset");
static_assert(offsetof(NativeIcbRangeParams, out_ib_budget_bytes) == 80u, "out_ib_budget_bytes offset");

/* ---- Expansion Output & Validation Types ---- */

struct NativeIcbIbChunk {
    uint64_t              gpu_va          = 0ull;
    uint32_t              cap_dw          = 0u;
    uint32_t              len_dw          = 0u;
    uint32_t              slots_in_chunk  = 0u;
    uint32_t              active_cmds     = 0u;
    uint32_t              nop_slots       = 0u;
    bool                  chained_to_next = false;
    std::vector<uint32_t> dwords;
};

struct NativeIcbExpandResult {
    NativeIcbStatus               status              = NativeIcbStatus::Ok;
    std::vector<NativeIcbIbChunk> chunks;
    uint32_t                      total_slots         = 0u;
    uint32_t                      active_cmds         = 0u;
    uint32_t                      nop_slots           = 0u;
    uint32_t                      rejected_slots      = 0u;
    uint32_t                      oob_pso_slots       = 0u;
    uint32_t                      invalid_va_slots    = 0u;
    uint32_t                      invalid_field_slots = 0u;
    uint32_t                      barriers_emitted    = 0u;
    uint32_t                      chain_hops          = 0u;
    uint64_t                      total_ib_bytes      = 0ull;
};

struct NativeIcbPm4ValidationStats {
    uint32_t chunks_validated   = 0u;
    uint32_t packets_validated  = 0u;
    uint32_t set_sh_pkts        = 0u;
    uint32_t set_ucfg_pkts      = 0u;
    uint32_t nop_pkts           = 0u;
    uint32_t dispatch_pkts      = 0u;
    uint32_t draw_auto_pkts     = 0u;
    uint32_t draw_indexed_pkts  = 0u;
    uint32_t barrier_pkts       = 0u;
    uint32_t chain_pkts         = 0u;
};

/* ---- Planner Request & Plan Structs ---- */

struct NativeIcbExpandPlanRequest {
    uint32_t flags                   = NATIVE_ICB_FLAG_NONE;
    uint32_t direct_location         = 0u;
    uint32_t direct_length           = 0u;
    uint32_t max_commands            = 0u;
    uint32_t max_commands_per_ib     = kNativeIcbDefaultMaxCmdsPerIb;
    uint32_t pso_table_count         = 0u;
    uint32_t parent_pso_id           = 0u;
    uint32_t allowed_cmd_mask        = 0u;
    uint32_t parent_buffer_count     = 0u;
    uint32_t ib_chunk_cap_dw         = 0u; /* 0 => auto-size from max_commands_per_ib */

    uint64_t icb_slots_va            = 0ull;
    uint64_t icb_slots_bytes         = 0ull;
    uint64_t pso_table_va            = 0ull;
    uint64_t pso_table_bytes         = 0ull;
    uint64_t indirect_range_va       = 0ull;
    uint64_t indirect_range_bytes    = 0ull;
    uint64_t out_ib_base_va          = 0ull;
    uint64_t out_ib_budget_bytes     = 0ull;
    uint64_t out_stage_table_base_va = 0ull;
    uint64_t out_stage_table_bytes   = 0ull;
    uint64_t zero_page_va            = 0ull;
    uint64_t zero_page_bytes         = 4096ull;
};

struct NativeIcbExpandDispatchPlan {
    std::string          bundle_entry_name;
    NativeIcbRangeParams params                 = {};
    uint32_t             threads[3]             = {kNativeIcbExpandWorkgroupX, 1u, 1u};
    uint32_t             groups[3]              = {0u, 0u, 0u};
    uint32_t             output_slot_count      = 0u;
    uint32_t             commands_per_ib        = 0u;
    uint32_t             ib_chunk_count         = 0u;
    uint64_t             ib_chunk_stride_bytes  = 0ull;
    uint64_t             required_ib_bytes      = 0ull;
    bool                 is_draw                = false;
    bool                 is_noop                = false;
};

/* ---- Validation, Reference Expansion, PM4 Verification & Planning APIs ---- */

struct NativeIcbDescriptorInfo {
    bool     is_compute = false;
    bool     is_render = false;
    uint32_t allowed_cmd_mask = 0u;
    uint32_t command_slot_bytes = 0u;
};

/* Validate MTLIndirectCommandBufferDescriptor fields (commandTypes must be pure
 * render or pure compute, maxKernelBufferBindCount <= 31, storage_mode 0..3). */
NativeIcbStatus native_icb_validate_descriptor(uint32_t command_types,
                                               uint32_t max_kernel_bind_count,
                                               uint64_t max_command_count,
                                               uint32_t storage_mode,
                                               NativeIcbDescriptorInfo *out_info = nullptr);

/* Validate a CPU-encoded (Shared) compute ICB slot before execution. */
NativeIcbStatus native_icb_validate_cpu_compute_slot(const NativeIcbComputeSlot &slot,
                                                     uint32_t max_kernel_bind_count,
                                                     uint32_t max_lds_bytes,
                                                     uint32_t *out_reason_code = nullptr);

bool native_icb_validate_gpu_profile(const gm_native_gpu_profile_t &profile);

NativeIcbStatus native_icb_validate_compute_pso_mirror(const gm_native_gpu_profile_t &profile,
                                                       const NativeIcbComputePsoMirror &pso);

NativeIcbStatus native_icb_validate_render_pso_mirror(const gm_native_gpu_profile_t &profile,
                                                      const NativeIcbRenderPsoMirror &pso);

/* Plan a Class A GMNIRB1 "icb_expand_compute" GPU expansion dispatch (fail-closed). */
NativeIcbStatus native_icb_plan_compute_expand(const gm_native_gpu_profile_t &profile,
                                               const NativeIcbExpandPlanRequest &req,
                                               NativeIcbExpandDispatchPlan &out_plan);

/* Plan a Class A GMNIRB1 "icb_expand_draw" GPU expansion dispatch (fail-closed). */
NativeIcbStatus native_icb_plan_draw_expand(const gm_native_gpu_profile_t &profile,
                                            const NativeIcbExpandPlanRequest &req,
                                            NativeIcbExpandDispatchPlan &out_plan);

/* Verify a loaded GMNIRB1 bundle provides the planned Class A expander entry with zero SPIR-V. */
NativeIcbStatus native_icb_verify_bundle_entry(const Gmnirb1Bundle &bundle,
                                               const NativeIcbExpandDispatchPlan &plan);

/* Deterministic CPU reference evaluator for GFX12 compute ICB -> PM4 IB chain expansion. */
NativeIcbStatus native_icb_expand_compute_ref(const gm_native_gpu_profile_t &profile,
                                              const NativeIcbRangeParams &params,
                                              const NativeIcbComputeSlot *slots,
                                              size_t slot_count,
                                              const NativeIcbComputePsoMirror *pso_table,
                                              size_t pso_count,
                                              const NativeIcbIndirectRange *indirect_range,
                                              const uint64_t *parent_buffer_vas,
                                              size_t parent_buffer_count,
                                              NativeIcbExpandResult &out_result);

/* Deterministic CPU reference evaluator for GFX12 render ICB -> PM4 IB chain expansion. */
NativeIcbStatus native_icb_expand_draw_ref(const gm_native_gpu_profile_t &profile,
                                           const NativeIcbRangeParams &params,
                                           const NativeIcbDrawSlot *slots,
                                           size_t slot_count,
                                           const NativeIcbRenderPsoMirror *pso_table,
                                           size_t pso_count,
                                           const NativeIcbIndirectRange *indirect_range,
                                           const uint64_t *parent_vertex_vas,
                                           size_t parent_vertex_count,
                                           const uint64_t *parent_fragment_vas,
                                           size_t parent_fragment_count,
                                           NativeIcbExpandResult &out_result);

/* Strictly validate every PM4 packet header, register space, shader VA whitelist,
 * IB chain link, alignment, byte budget, and absence of SPIR-V magic across a chunk chain. */
NativeIcbStatus native_icb_validate_pm4_chain(const std::vector<NativeIcbIbChunk> &chunks,
                                              bool is_draw,
                                              uint64_t max_budget_bytes,
                                              const NativeIcbComputePsoMirror *compute_psos,
                                              size_t compute_pso_count,
                                              const NativeIcbRenderPsoMirror *render_psos,
                                              size_t render_pso_count,
                                              NativeIcbPm4ValidationStats *out_stats);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_ICB_H */
