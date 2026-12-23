/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_tile.h - Pure-native GFX12 (RDNA 4) MTLTileRenderPipelineDescriptor
 * & Imageblock planner/emitter:
 *  - Tile geometry validation (16x16, 32x16, 32x32) & MSAA sample-count checks
 *  - Imageblock byte-stride alignment & strict GFX12 64 KiB LDS budget check
 *    (tile_imageblock_bytes + threadgroup_memory_bytes <= 65536, fail-closed)
 *  - Native GFX12 tile-dispatch PM4 emission (COMPUTE_PGM_RSRC1/2/3,
 *    DISPATCH_DIRECT with PARTIAL_TG_EN=0, threadgroup_imageblock barrier
 *    hazard emission via gm_native_hazard.h) + strict PM4 stream validator.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_TILE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_TILE_H

#include "gm_native_compute_pure.h"
#include "gm_native_hazard.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace gm::native {

/* ---- GFX12 Tile Shader & Imageblock Hardware Constants ---- */

inline constexpr uint32_t kTileImageblockStrideAlignBytes  = 16u;
inline constexpr uint32_t kTileThreadgroupMemAlignBytes    = 16u;
inline constexpr uint32_t kTileMaxLdsBytes                 = GM_NATIVE_GFX12_MAX_LDS_BYTES; /* 65536 B */
inline constexpr uint32_t kTileLdsBlockBytes               = 512u;
inline constexpr uint32_t kTileMaxLdsBlocks                = kTileMaxLdsBytes / kTileLdsBlockBytes; /* 128 */
inline constexpr uint32_t kTileMaxThreadsPerThreadgroup    = 1024u;
inline constexpr uint32_t kTileMaxFramebufferDim           = 16384u;
inline constexpr uint32_t kTileMaxFramebufferLayers        = 2048u;
inline constexpr uint32_t kTileMaxColorAttachments         = 8u;
inline constexpr uint32_t kTileMaxAttachmentBytesPerSample = 128u; /* 8 MRTs x 16B RGBA32F max */

/* ---- Status Codes ---- */

enum class TileStatus : uint8_t {
    Ok                        = 0u,
    InvalidArg                = 1u,
    UnsupportedGpu            = 2u,
    InvalidTileSize           = 3u,
    InvalidSampleCount        = 4u,
    InvalidImageblockLayout   = 5u,
    LdsBudgetExceeded         = 6u,
    ThreadgroupOutOfBounds    = 7u,
    FramebufferOutOfBounds    = 8u,
    InvalidShaderConfig       = 9u,
    MisalignedAddress         = 10u,
    NonCanonicalAddress       = 11u,
    PartialTgForbidden        = 12u,
    IbOverflow                = 13u,
    MalformedPm4              = 14u,
    ForbiddenSpirvMagic       = 15u,
};

const char *tile_status_name(TileStatus status);

/* ---- Tile Pipeline & Imageblock Descriptors ---- */

struct TilePipelineDescriptor {
    uint32_t tile_width                        = 16u;  /* Must be 16x16, 32x16, or 32x32 */
    uint32_t tile_height                       = 16u;
    uint32_t raster_sample_count               = 1u;   /* 1, 2, 4, or 8 */
    uint32_t imageblock_bytes_per_sample       = 0u;   /* Explicit or attachment-derived byte stride */
    uint32_t threadgroup_memory_bytes          = 0u;   /* Additional Metal threadgroup memory (16B aligned) */
    uint32_t max_total_threads_per_threadgroup = 0u;   /* 0 => auto (min(1024, tile_w*tile_h)) */
    bool     threadgroup_size_matches_tile_size = true;

    /* Compiled GFX12 compute ISA parameters for the tile function */
    uint64_t code_va                           = 0ull; /* 256B aligned, canonical 48-bit */
    uint32_t elf_e_flags                       = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    uint32_t num_vgprs                         = 32u;
    uint32_t num_shared_vgprs                  = 0u;
    uint32_t float_mode                        = 0xC0u;
    uint32_t wave_size                         = 32u;  /* 32 or 64 */
    uint32_t num_user_sgprs                    = 4u;   /* 2..16 */
    uint32_t scratch_bytes_per_wave            = 0u;
    uint32_t exec_size_bytes                   = 256u;
    bool     wgp_mode                          = true;
    uint32_t inline_buffer_mask                = 0u;
    bool     uses_tg_size_sgpr                 = false;
    bool     has_compiled_rsrc                 = false;
    uint32_t compiled_rsrc1                    = 0u;
    uint32_t compiled_rsrc2                    = 0u;
    uint32_t compiled_rsrc3                    = 0u;
    uint32_t compiled_lds_bytes                = 0u;
};

struct TileImageblockLayout {
    bool     valid                      = false;
    uint32_t tile_width                 = 0u;
    uint32_t tile_height                = 0u;
    uint32_t sample_count               = 0u;
    uint32_t raw_bytes_per_sample       = 0u;
    uint32_t aligned_bytes_per_sample   = 0u; /* Aligned up to 16B */
    uint32_t tile_imageblock_bytes      = 0u; /* tile_w * tile_h * sample_count * aligned_bytes_per_sample */
    uint32_t threadgroup_memory_bytes   = 0u;
    uint32_t imageblock_lds_offset      = 0u; /* 0 */
    uint32_t threadgroup_mem_lds_offset = 0u; /* 16B aligned end of imageblock */
    uint32_t total_lds_bytes            = 0u; /* Strictly <= 65536 */
    uint32_t lds_blocks                 = 0u; /* ceil(total_lds_bytes / 512), strictly <= 128 */
};

struct TilePipelinePlan {
    bool                        valid                   = false;
    TileImageblockLayout        imageblock              = {};
    uint32_t                    max_threads_per_tg      = 0u;
    uint32_t                    wave_size               = 32u;
    uint32_t                    num_user_sgprs          = 0u;
    uint32_t                    inline_buffer_mask      = 0u;
    uint32_t                    scratch_bytes_per_wave  = 0u;
    uint64_t                    code_va                 = 0ull;
    gm_native_shader_rsrc_regs_t rsrc                   = {};
    uint32_t                    compute_resource_limits = 0u;
};

struct TileDispatchRequest {
    uint32_t fb_width                   = 0u; /* Render target width in pixels */
    uint32_t fb_height                  = 0u; /* Render target height in pixels */
    uint32_t fb_layers                  = 1u; /* Array slice count */
    uint32_t threads_per_tile[3]        = {16u, 16u, 1u};
    uint32_t user_data[GM_NATIVE_COMPUTE_MAX_USER_SGPRS] = {};
    uint32_t num_user_sgprs             = 0u;
    bool     require_imageblock_barrier = false; /* Force threadgroup_imageblock barrier */
    bool     partial_tg_requested       = false; /* Always rejected fail-closed */

    /* Optional BO accesses tracked via gm_native_hazard.h */
    const gm_native_bo_access_t *bo_accesses = nullptr;
    uint32_t                     bo_access_count = 0u;
    bool                         wild_read = false;
    bool                         wild_write = false;
};

struct TileDispatchResult {
    bool                      valid            = false;
    uint32_t                  tile_groups[3]   = {};
    uint32_t                  threads_per_tg[3]= {};
    uint32_t                  initiator_word   = 0u;
    gm_native_hazard_action_t hazard_action    = GM_NATIVE_HAZARD_NONE;
    bool                      barrier_emitted  = false;
};

/*
 * Decision 4 opt-in gate for pure-native Tile Shader / Imageblock runtime wiring:
 * - Default OFF until live RX 9060 XT verification passes.
 * - Requires exact GARNET_NATIVE_TILE="1".
 * - WindowServer is always disabled.
 */
bool native_tile_enabled(const char *env_override = nullptr);
bool native_tile_ready(bool is_windowserver, const char *env_override = nullptr);

/* Validate dispatchThreadsPerTile: dimensions against the active imageblock layout. */
TileStatus validate_tile_dispatch_threads(const TileImageblockLayout &layout,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t depth,
                                          std::string *out_error = nullptr);

/* Validate tile size (16x16, 32x16, 32x32), sample count, alignment, and 64 KiB LDS budget. */
TileStatus plan_tile_imageblock_layout(uint32_t tile_width,
                                       uint32_t tile_height,
                                       uint32_t raster_sample_count,
                                       uint32_t imageblock_bytes_per_sample,
                                       uint32_t threadgroup_memory_bytes,
                                       TileImageblockLayout &out_layout,
                                       std::string *out_error = nullptr);

/* Plan full GFX12 tile pipeline state & derive COMPUTE_PGM_RSRC1/2/3 + resource limits. */
TileStatus plan_tile_pipeline(const gm_native_gpu_profile_t *prof,
                              const TilePipelineDescriptor &desc,
                              TilePipelinePlan &out_plan,
                              std::string *out_error = nullptr);

/* Pack 16-byte imageblock descriptor into Stage Binding Table offset 384 (IMAGEBLOCK_BASE). */
TileStatus pack_tile_stage_table_imageblock(uint8_t stage_table[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES],
                                            const TileImageblockLayout &layout,
                                            std::string *out_error = nullptr);

/* Emit native GFX12 tile-dispatch PM4 + threadgroup_imageblock hazard barrier via gm_native_hazard.h. */
TileStatus emit_tile_dispatch_pm4(gm_native_compute_encoder_t *enc,
                                  const TilePipelinePlan &plan,
                                  const TileDispatchRequest &req,
                                  TileDispatchResult &out_result,
                                  std::string *out_error = nullptr);

/* ---- Strict PM4 Validator for Tile-Dispatch Streams ---- */

struct TilePm4ValidationResult {
    bool       valid                = false;
    TileStatus status               = TileStatus::Ok;
    uint32_t   packets_parsed       = 0u;
    uint32_t   dispatch_direct_pkts = 0u;
    uint32_t   l0_barrier_pkts      = 0u;
    uint32_t   indirect_barrier_pkts= 0u;
    uint32_t   host_barrier_pkts    = 0u;
    bool       saw_rsrc1            = false;
    uint32_t   last_rsrc1           = 0u;
    bool       saw_rsrc2            = false;
    uint32_t   last_rsrc2           = 0u;
    uint32_t   last_lds_blocks      = 0u;
    uint32_t   last_initiator       = 0u;
    std::string error;
};

TilePm4ValidationResult validate_tile_dispatch_pm4(const uint32_t *dwords, uint32_t len_dw);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_TILE_H */
