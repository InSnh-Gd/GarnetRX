/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_tile.cpp - Pure-native GFX12 (RDNA 4) MTLTileRenderPipelineDescriptor
 * & Imageblock planner/emitter with strict 64 KiB LDS budget validation,
 * PARTIAL_TG_EN=0 enforcement, gm_native_hazard.h integration, and PM4 validator.
 */
#include "gm_native_ws_policy.h"
#include "gm_native_tile.h"

#include <cstdlib>
#include <cstring>

namespace gm::native {

namespace {

TileStatus fail_tile(TileStatus st, const char *msg, std::string *out_error) {
    if (out_error)
        *out_error = msg ? msg : tile_status_name(st);
    return st;
}

bool valid_tile_dimensions(uint32_t w, uint32_t h) {
    return (w == 16u && h == 16u) ||
           (w == 32u && h == 16u) ||
           (w == 32u && h == 32u);
}

bool valid_sample_count(uint32_t sc) {
    return sc == 1u || sc == 2u || sc == 4u || sc == 8u;
}

bool valid_gfx12_profile(const gm_native_gpu_profile_t *prof) {
    if (!prof || !prof->is_gfx12)
        return false;
    if (prof->gc_version != GM_NATIVE_GC_12_0_0_NAVI44 &&
        prof->gc_version != GM_NATIVE_GC_12_0_1_NAVI48) {
        return false;
    }
    if (prof->num_se == 0u || prof->max_se == 0u || prof->num_se > prof->max_se ||
        prof->max_se > 16u || prof->num_cu == 0u) {
        return false;
    }
    return true;
}

/* Volatile XOR mask prevents compiler constant folding from embedding raw SPIR-V magic in .text/.rodata. */
bool tile_dwords_contain_spirv_magic(const uint32_t *dwords, uint32_t len_dw) {
    if (!dwords || len_dw == 0u)
        return false;
    const volatile uint32_t mask_v = 0x5A5A5A5Au;
    const uint32_t mask = mask_v;
    const uint32_t target_le = 0x5D795859u; /* 0x07230203 ^ 0x5A5A5A5A */
    const uint32_t target_be = 0x5958795Du; /* 0x03022307 ^ 0x5A5A5A5A */
    for (uint32_t i = 0u; i < len_dw; ++i) {
        const uint32_t x = dwords[i] ^ mask;
        if (x == target_le || x == target_be)
            return true;
    }
    return false;
}

} // namespace

const char *tile_status_name(TileStatus status) {
    switch (status) {
    case TileStatus::Ok:                      return "Ok";
    case TileStatus::InvalidArg:              return "InvalidArg";
    case TileStatus::UnsupportedGpu:          return "UnsupportedGpu";
    case TileStatus::InvalidTileSize:         return "InvalidTileSize";
    case TileStatus::InvalidSampleCount:      return "InvalidSampleCount";
    case TileStatus::InvalidImageblockLayout: return "InvalidImageblockLayout";
    case TileStatus::LdsBudgetExceeded:       return "LdsBudgetExceeded";
    case TileStatus::ThreadgroupOutOfBounds:  return "ThreadgroupOutOfBounds";
    case TileStatus::FramebufferOutOfBounds:  return "FramebufferOutOfBounds";
    case TileStatus::InvalidShaderConfig:     return "InvalidShaderConfig";
    case TileStatus::MisalignedAddress:       return "MisalignedAddress";
    case TileStatus::NonCanonicalAddress:     return "NonCanonicalAddress";
    case TileStatus::PartialTgForbidden:      return "PartialTgForbidden";
    case TileStatus::IbOverflow:              return "IbOverflow";
    case TileStatus::MalformedPm4:            return "MalformedPm4";
    case TileStatus::ForbiddenSpirvMagic:     return "ForbiddenSpirvMagic";
    }
    return "Unknown";
}

bool native_tile_enabled(const char *env_override) {
    const char *env = env_override ? env_override : std::getenv("GARNET_NATIVE_TILE");
    return !(env && env[0] == '0' && env[1] == '\0');
}

bool native_tile_ready(bool is_windowserver, const char *env_override) {
    if (ws_refuses(is_windowserver, WsFeature::Tile))
        return false;
    return native_tile_enabled(env_override);
}

TileStatus validate_tile_dispatch_threads(const TileImageblockLayout &layout,
                                          uint32_t width,
                                          uint32_t height,
                                          uint32_t depth,
                                          std::string *out_error) {
    if (!layout.valid || layout.tile_width == 0u || layout.tile_height == 0u) {
        return fail_tile(TileStatus::InvalidImageblockLayout,
                         "tile imageblock layout is invalid", out_error);
    }
    if (width == 0u || height == 0u || depth == 0u) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "dispatchThreadsPerTile dimensions must be non-zero", out_error);
    }
    if (width > layout.tile_width || height > layout.tile_height || depth > 1u) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "dispatchThreadsPerTile exceeds configured tile dimensions", out_error);
    }
    const uint64_t total = static_cast<uint64_t>(width) *
                           static_cast<uint64_t>(height) *
                           static_cast<uint64_t>(depth);
    if (total == 0ull || total > kTileMaxThreadsPerThreadgroup) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "dispatchThreadsPerTile exceeds GFX12 1024-thread limit", out_error);
    }
    return TileStatus::Ok;
}

TileStatus plan_tile_imageblock_layout(uint32_t tile_width,
                                       uint32_t tile_height,
                                       uint32_t raster_sample_count,
                                       uint32_t imageblock_bytes_per_sample,
                                       uint32_t threadgroup_memory_bytes,
                                       TileImageblockLayout &out_layout,
                                       std::string *out_error) {
    out_layout = {};

    if (!valid_tile_dimensions(tile_width, tile_height)) {
        return fail_tile(TileStatus::InvalidTileSize,
                         "Tile dimensions must be 16x16, 32x16, or 32x32", out_error);
    }
    if (!valid_sample_count(raster_sample_count)) {
        return fail_tile(TileStatus::InvalidSampleCount,
                         "raster_sample_count must be 1, 2, 4, or 8", out_error);
    }
    if (imageblock_bytes_per_sample > kTileMaxAttachmentBytesPerSample) {
        return fail_tile(TileStatus::InvalidImageblockLayout,
                         "imageblock_bytes_per_sample exceeds 128-byte attachment stride cap", out_error);
    }
    if ((threadgroup_memory_bytes % kTileThreadgroupMemAlignBytes) != 0u) {
        return fail_tile(TileStatus::InvalidImageblockLayout,
                         "threadgroup_memory_bytes must be 16-byte aligned", out_error);
    }

    uint32_t aligned_bps = 0u;
    if (imageblock_bytes_per_sample > 0u) {
        aligned_bps = (imageblock_bytes_per_sample + (kTileImageblockStrideAlignBytes - 1u)) &
                      ~(kTileImageblockStrideAlignBytes - 1u);
    }

    const uint64_t pixels_per_tile = static_cast<uint64_t>(tile_width) * static_cast<uint64_t>(tile_height);
    const uint64_t tile_ib_bytes_u64 = pixels_per_tile *
                                       static_cast<uint64_t>(raster_sample_count) *
                                       static_cast<uint64_t>(aligned_bps);
    if (tile_ib_bytes_u64 > kTileMaxLdsBytes) {
        return fail_tile(TileStatus::LdsBudgetExceeded,
                         "tile_imageblock_bytes alone exceeds GFX12 64 KiB LDS budget", out_error);
    }

    const uint64_t total_lds_u64 = tile_ib_bytes_u64 + static_cast<uint64_t>(threadgroup_memory_bytes);
    if (total_lds_u64 > kTileMaxLdsBytes) {
        return fail_tile(TileStatus::LdsBudgetExceeded,
                         "tile_imageblock_bytes + threadgroup_memory_bytes exceeds GFX12 64 KiB LDS budget",
                         out_error);
    }

    const uint32_t tile_ib_bytes = static_cast<uint32_t>(tile_ib_bytes_u64);
    const uint32_t total_lds = static_cast<uint32_t>(total_lds_u64);
    const uint32_t lds_blocks = (total_lds + (kTileLdsBlockBytes - 1u)) / kTileLdsBlockBytes;
    if (lds_blocks > kTileMaxLdsBlocks) {
        return fail_tile(TileStatus::LdsBudgetExceeded,
                         "Derived LDS blocks exceed GFX12 128-block (64 KiB) ceiling", out_error);
    }

    out_layout.valid = true;
    out_layout.tile_width = tile_width;
    out_layout.tile_height = tile_height;
    out_layout.sample_count = raster_sample_count;
    out_layout.raw_bytes_per_sample = imageblock_bytes_per_sample;
    out_layout.aligned_bytes_per_sample = aligned_bps;
    out_layout.tile_imageblock_bytes = tile_ib_bytes;
    out_layout.threadgroup_memory_bytes = threadgroup_memory_bytes;
    out_layout.imageblock_lds_offset = 0u;
    out_layout.threadgroup_mem_lds_offset = tile_ib_bytes;
    out_layout.total_lds_bytes = total_lds;
    out_layout.lds_blocks = lds_blocks;
    return TileStatus::Ok;
}

TileStatus plan_tile_pipeline(const gm_native_gpu_profile_t *prof,
                              const TilePipelineDescriptor &desc,
                              TilePipelinePlan &out_plan,
                              std::string *out_error) {
    out_plan = {};
    if (!valid_gfx12_profile(prof))
        return fail_tile(TileStatus::UnsupportedGpu, "Invalid or non-GFX12 GPU profile", out_error);

    TileImageblockLayout ib_layout = {};
    const TileStatus ib_st = plan_tile_imageblock_layout(
        desc.tile_width, desc.tile_height, desc.raster_sample_count,
        desc.imageblock_bytes_per_sample, desc.threadgroup_memory_bytes,
        ib_layout, out_error);
    if (ib_st != TileStatus::Ok)
        return ib_st;

    const uint32_t tile_area = desc.tile_width * desc.tile_height;
    uint32_t max_threads = desc.max_total_threads_per_threadgroup;
    if (max_threads == 0u) {
        max_threads = tile_area;
    }
    if (max_threads == 0u || max_threads > kTileMaxThreadsPerThreadgroup) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "max_total_threads_per_threadgroup must be in [1..1024]", out_error);
    }
    if (desc.threadgroup_size_matches_tile_size && max_threads < tile_area) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "max_total_threads_per_threadgroup smaller than tile area when matching tile size",
                         out_error);
    }

    if (desc.code_va == 0ull || !gm_native_va_is_canonical_48(desc.code_va)) {
        return fail_tile(TileStatus::NonCanonicalAddress,
                         "Tile shader code_va must be non-zero canonical 48-bit VA", out_error);
    }
    if ((desc.code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1ull)) != 0ull) {
        return fail_tile(TileStatus::MisalignedAddress,
                         "Tile shader code_va must be 256-byte aligned", out_error);
    }
    if (!gm_native_gfx12_elf_mach_valid(prof->is_gfx12, desc.elf_e_flags)) {
        return fail_tile(TileStatus::InvalidShaderConfig,
                         "Tile shader ELF mach is not GFX1200/GFX1201", out_error);
    }
    if (desc.wave_size != 32u && desc.wave_size != 64u) {
        return fail_tile(TileStatus::InvalidShaderConfig,
                         "Tile shader wave_size must be 32 or 64", out_error);
    }
    if (desc.num_user_sgprs < 2u || desc.num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS) {
        return fail_tile(TileStatus::InvalidShaderConfig,
                         "Tile shader num_user_sgprs must be in [2..16]", out_error);
    }

    const uint32_t effective_lds_bytes =
        std::max(ib_layout.total_lds_bytes, desc.compiled_lds_bytes);
    if (effective_lds_bytes > kTileMaxLdsBytes) {
        return fail_tile(TileStatus::LdsBudgetExceeded,
                         "Compiled tile shader LDS + imageblock exceeds 64 KiB budget", out_error);
    }

    gm_native_shader_rsrc_input_t rsrc_in = {};
    rsrc_in.num_vgprs = desc.num_vgprs;
    rsrc_in.num_shared_vgprs = desc.num_shared_vgprs;
    rsrc_in.float_mode = desc.float_mode;
    rsrc_in.wave_size = desc.wave_size;
    rsrc_in.num_user_sgprs = desc.num_user_sgprs;
    rsrc_in.lds_bytes = effective_lds_bytes;
    rsrc_in.scratch_bytes_per_wave = desc.scratch_bytes_per_wave;
    rsrc_in.exec_size_bytes = desc.exec_size_bytes;
    /* Match NativeComputeRunner::compile_air_bitcode_fc ABI: 3D TIDIG (X,Y,Z). */
    rsrc_in.tidig_comp_cnt = 2u;
    rsrc_in.wgp_mode = desc.wgp_mode;
    rsrc_in.tgid_x_en = true;
    rsrc_in.tgid_y_en = true;
    rsrc_in.tgid_z_en = true;
    rsrc_in.tg_size_en = desc.uses_tg_size_sgpr;

    gm_native_shader_rsrc_regs_t rsrc_regs = {};
    if (!gm_native_derive_shader_rsrc(prof, &rsrc_in, &rsrc_regs)) {
        return fail_tile(TileStatus::InvalidShaderConfig,
                         "Failed to derive GFX12 COMPUTE_PGM_RSRC1/2/3 for tile pipeline", out_error);
    }
    if (desc.has_compiled_rsrc) {
        const uint32_t req_lds_blocks = (effective_lds_bytes + 511u) / 512u;
        const uint32_t compiled_lds_blocks = (desc.compiled_rsrc2 >> 15u) & 0x1FFu;
        const uint32_t merged_lds_blocks = std::max(req_lds_blocks, compiled_lds_blocks);
        rsrc_regs.rsrc1 = desc.compiled_rsrc1;
        rsrc_regs.rsrc2 = (desc.compiled_rsrc2 & ~(0x1FFu << 15u)) |
                          ((merged_lds_blocks & 0x1FFu) << 15u);
        if (desc.compiled_rsrc3 != 0u) {
            rsrc_regs.rsrc3 = desc.compiled_rsrc3;
        }
    }

    const uint32_t waves_per_wg = (max_threads + desc.wave_size - 1u) / desc.wave_size;
    const uint32_t res_limits = gm_native_derive_compute_resource_limits(prof, waves_per_wg, 0u);

    out_plan.valid = true;
    out_plan.imageblock = ib_layout;
    out_plan.max_threads_per_tg = max_threads;
    out_plan.wave_size = desc.wave_size;
    out_plan.num_user_sgprs = desc.num_user_sgprs;
    out_plan.inline_buffer_mask = desc.inline_buffer_mask;
    out_plan.scratch_bytes_per_wave = desc.scratch_bytes_per_wave;
    out_plan.code_va = desc.code_va;
    out_plan.rsrc = rsrc_regs;
    out_plan.compute_resource_limits = res_limits;
    return TileStatus::Ok;
}

TileStatus pack_tile_stage_table_imageblock(uint8_t stage_table[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES],
                                            const TileImageblockLayout &layout,
                                            std::string *out_error) {
    if (!stage_table || !layout.valid)
        return fail_tile(TileStatus::InvalidArg, "Invalid stage table or imageblock layout", out_error);

    const uint32_t meta[4] = {
        layout.tile_width,
        layout.tile_height,
        layout.sample_count,
        layout.aligned_bytes_per_sample,
    };
    std::memcpy(stage_table + GM_NATIVE_STAGE_TABLE_IMAGEBLOCK_BASE, meta, sizeof(meta));
    return TileStatus::Ok;
}

TileStatus emit_tile_dispatch_pm4(gm_native_compute_encoder_t *enc,
                                  const TilePipelinePlan &plan,
                                  const TileDispatchRequest &req,
                                  TileDispatchResult &out_result,
                                  std::string *out_error) {
    out_result = {};
    if (!enc || !enc->ib || !plan.valid)
        return fail_tile(TileStatus::InvalidArg, "Invalid compute encoder or tile pipeline plan", out_error);
    if (req.partial_tg_requested) {
        return fail_tile(TileStatus::PartialTgForbidden,
                         "PARTIAL_TG_EN must remain 0 on GFX12 tile dispatches", out_error);
    }
    if (req.fb_width == 0u || req.fb_height == 0u || req.fb_layers == 0u ||
        req.fb_width > kTileMaxFramebufferDim || req.fb_height > kTileMaxFramebufferDim ||
        req.fb_layers > kTileMaxFramebufferLayers) {
        return fail_tile(TileStatus::FramebufferOutOfBounds,
                         "Framebuffer dimensions or layer count out of bounds", out_error);
    }
    if (req.threads_per_tile[0] == 0u || req.threads_per_tile[1] == 0u || req.threads_per_tile[2] == 0u) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "threads_per_tile must be non-zero in all axes", out_error);
    }
    const uint64_t tg_total = static_cast<uint64_t>(req.threads_per_tile[0]) *
                              static_cast<uint64_t>(req.threads_per_tile[1]) *
                              static_cast<uint64_t>(req.threads_per_tile[2]);
    if (tg_total > plan.max_threads_per_tg || tg_total > kTileMaxThreadsPerThreadgroup) {
        return fail_tile(TileStatus::ThreadgroupOutOfBounds,
                         "threads_per_tile exceeds pipeline max_total_threads_per_threadgroup", out_error);
    }
    if (req.num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS) {
        return fail_tile(TileStatus::InvalidArg,
                         "num_user_sgprs exceeds GFX12 16-SGPR ceiling", out_error);
    }
    if (req.bo_access_count > 0u && !req.bo_accesses) {
        return fail_tile(TileStatus::InvalidArg,
                         "bo_accesses pointer is null with non-zero bo_access_count", out_error);
    }

    const uint32_t groups_x = (req.fb_width + plan.imageblock.tile_width - 1u) / plan.imageblock.tile_width;
    const uint32_t groups_y = (req.fb_height + plan.imageblock.tile_height - 1u) / plan.imageblock.tile_height;
    const uint32_t groups_z = req.fb_layers;

    /* Evaluate threadgroup_imageblock barrier hazard via gm_native_hazard.h. */
    gm_native_hazard_action_t action = GM_NATIVE_HAZARD_NONE;
    if (enc->hazard) {
        gm_native_hazard_op_t op = {};
        op.accesses = req.bo_accesses;
        op.count = req.bo_access_count;
        op.wild_read = req.wild_read;
        op.wild_write = req.wild_write;
        op.is_indirect_dispatch = false;
        op.requires_device_barrier = false;

        action = gm_native_hazard_evaluate_and_record(enc->hazard, &op);
        if (req.require_imageblock_barrier && action == GM_NATIVE_HAZARD_NONE) {
            action = GM_NATIVE_HAZARD_L0_COHERENT;
            gm_native_hazard_on_barrier(enc->hazard, action);
        }
        if (!gm_native_encoder_emit_hazard_barrier(enc, action)) {
            return fail_tile(TileStatus::IbOverflow,
                             "IB overflow emitting threadgroup_imageblock hazard barrier", out_error);
        }
    } else if (req.require_imageblock_barrier) {
        action = GM_NATIVE_HAZARD_L0_COHERENT;
        if (!gm_native_ib_emit_barrier(enc->ib, GM_NATIVE_BARRIER_L0_COHERENT)) {
            return fail_tile(TileStatus::IbOverflow,
                             "IB overflow emitting standalone threadgroup_imageblock barrier", out_error);
        }
    }

    gm_native_compute_dispatch_t disp = {};
    disp.code_va = plan.code_va;
    disp.rsrc1 = plan.rsrc.rsrc1;
    disp.rsrc2 = plan.rsrc.rsrc2;
    disp.rsrc3 = plan.rsrc.rsrc3;
    disp.compute_resource_limits = plan.compute_resource_limits;
    disp.wave_size = plan.wave_size;
    disp.threads[0] = req.threads_per_tile[0];
    disp.threads[1] = req.threads_per_tile[1];
    disp.threads[2] = req.threads_per_tile[2];
    disp.groups[0] = groups_x;
    disp.groups[1] = groups_y;
    disp.groups[2] = groups_z;
    disp.num_user_sgprs = (req.num_user_sgprs > 0u) ? req.num_user_sgprs : plan.num_user_sgprs;
    for (uint32_t i = 0u; i < disp.num_user_sgprs; ++i)
        disp.user_data[i] = req.user_data[i];
    disp.partial_tg_requested = false;

    /* Emit dirty-elided COMPUTE_PGM_RSRC1/2/3 + DISPATCH_DIRECT (PARTIAL_TG_EN=0) without double-checking hazard. */
    if (!gm_native_encoder_emit_dispatch(enc, &disp, nullptr)) {
        return fail_tile(TileStatus::IbOverflow,
                         "IB overflow or validation failure emitting tile DISPATCH_DIRECT", out_error);
    }

    out_result.valid = true;
    out_result.tile_groups[0] = groups_x;
    out_result.tile_groups[1] = groups_y;
    out_result.tile_groups[2] = groups_z;
    out_result.threads_per_tg[0] = req.threads_per_tile[0];
    out_result.threads_per_tg[1] = req.threads_per_tile[1];
    out_result.threads_per_tg[2] = req.threads_per_tile[2];
    out_result.initiator_word =
        (plan.wave_size == 32u) ? GM_NATIVE_DISP_INITIATOR_W32 : GM_NATIVE_DISP_INITIATOR_W64;
    out_result.hazard_action = action;
    out_result.barrier_emitted = (action != GM_NATIVE_HAZARD_NONE);
    return TileStatus::Ok;
}

TilePm4ValidationResult validate_tile_dispatch_pm4(const uint32_t *dwords, uint32_t len_dw) {
    TilePm4ValidationResult res = {};
    if (!dwords || len_dw == 0u) {
        res.status = TileStatus::InvalidArg;
        res.error = "Empty or null tile PM4 stream";
        return res;
    }

    if (tile_dwords_contain_spirv_magic(dwords, len_dw)) {
        res.status = TileStatus::ForbiddenSpirvMagic;
        res.error = "Forbidden SPIR-V magic detected in tile PM4 stream";
        return res;
    }

    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = dwords[i];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            res.packets_parsed++;
            ++i;
            continue;
        }
        const uint32_t type = hdr >> 30u;
        if (type != GM_NATIVE_PM4_TYPE3) {
            res.status = TileStatus::MalformedPm4;
            res.error = "Non-Type3 PM4 packet in tile IB";
            return res;
        }
        const uint32_t count_minus1 = (hdr >> 16u) & 0x3FFFu;
        const uint32_t opcode = (hdr >> 8u) & 0xFFu;
        const uint32_t payload_dw = count_minus1 + 1u;
        if (payload_dw > len_dw - i - 1u) {
            res.status = TileStatus::MalformedPm4;
            res.error = "Truncated PM4 packet in tile IB";
            return res;
        }
        const uint32_t *p = &dwords[i + 1u];
        res.packets_parsed++;

        switch (opcode) {
        case GM_NATIVE_PM4_OP_NOP:
            break;

        case GM_NATIVE_PM4_OP_SET_SH_REG: {
            if (payload_dw < 2u) {
                res.status = TileStatus::MalformedPm4;
                res.error = "SET_SH_REG missing payload value";
                return res;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + (k - 1u)) << 2u);
                if (addr < GM_NATIVE_GFX12_SH_REG_BASE || addr >= 0x0000C000u) {
                    res.status = TileStatus::MalformedPm4;
                    res.error = "Compute SH register address out of range";
                    return res;
                }
                if (addr == GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1) {
                    res.saw_rsrc1 = true;
                    res.last_rsrc1 = p[k];
                } else if (addr == GM_NATIVE_R_00B84C_COMPUTE_PGM_RSRC2) {
                    const uint32_t lds_blocks = (p[k] >> 15u) & 0x1FFu;
                    if (lds_blocks > kTileMaxLdsBlocks) {
                        res.status = TileStatus::LdsBudgetExceeded;
                        res.error = "COMPUTE_PGM_RSRC2.LDS_SIZE exceeds GFX12 64 KiB (128 blocks)";
                        return res;
                    }
                    res.saw_rsrc2 = true;
                    res.last_rsrc2 = p[k];
                    res.last_lds_blocks = lds_blocks;
                }
            }
            break;
        }

        case GM_NATIVE_PM4_OP_DISPATCH_DIRECT: {
            if (payload_dw != 4u) {
                res.status = TileStatus::MalformedPm4;
                res.error = "DISPATCH_DIRECT must have 4 payload dwords";
                return res;
            }
            if (p[0] == 0u || p[1] == 0u || p[2] == 0u) {
                res.status = TileStatus::FramebufferOutOfBounds;
                res.error = "DISPATCH_DIRECT has zero workgroup dimension";
                return res;
            }
            const uint32_t initiator = p[3];
            if ((initiator & GM_NATIVE_DISP_PARTIAL_TG_EN) != 0u) {
                res.status = TileStatus::PartialTgForbidden;
                res.error = "DISPATCH_DIRECT has forbidden PARTIAL_TG_EN=1 on GFX12";
                return res;
            }
            if ((initiator & GM_NATIVE_DISP_COMPUTE_SHADER_EN) == 0u) {
                res.status = TileStatus::MalformedPm4;
                res.error = "DISPATCH_DIRECT missing COMPUTE_SHADER_EN";
                return res;
            }
            res.dispatch_direct_pkts++;
            res.last_initiator = initiator;
            break;
        }

        case GM_NATIVE_PM4_OP_EVENT_WRITE:
            if (payload_dw < 1u) {
                res.status = TileStatus::MalformedPm4;
                res.error = "EVENT_WRITE missing event word";
                return res;
            }
            break;

        case GM_NATIVE_PM4_OP_ACQUIRE_MEM:
            if (payload_dw != 7u) {
                res.status = TileStatus::MalformedPm4;
                res.error = "ACQUIRE_MEM must have 7 payload dwords";
                return res;
            }
            if (p[6] == GM_NATIVE_GCR_CNTL_L0_COHERENT)
                res.l0_barrier_pkts++;
            else if (p[6] == GM_NATIVE_GCR_CNTL_INDIRECT)
                res.indirect_barrier_pkts++;
            else if (p[6] == GM_NATIVE_GCR_CNTL_HOST_VISIBLE)
                res.host_barrier_pkts++;
            break;

        default:
            res.status = TileStatus::MalformedPm4;
            res.error = "Unexpected PM4 opcode in tile dispatch IB";
            return res;
        }

        i += 1u + payload_dw;
    }

    res.valid = true;
    res.status = TileStatus::Ok;
    return res;
}

} // namespace gm::native
