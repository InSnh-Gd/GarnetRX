/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gfx_pure.h - Platform-independent AMD GFX12 (RDNA 4) 3D graphics
 * PM4 command builder, runtime SKU-derived GE Attribute/Pos/Prim ring sizing,
 * GFX12 graphics preamble emitter, chained INDIRECT_BUFFER splitting, hardware
 * workaround helpers (HiZ and VRS export), and IB register-state oracle parser.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GFX_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GFX_PURE_H

#include "gm_native_compute_pure.h"
#include "gm_native_hazard.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX12 register spaces (verified against Mesa gfx12.json & sid.h) ---- */
#define GM_NATIVE_GFX12_SH_REG_END                  0x0000C000u
#define GM_NATIVE_GFX12_CONTEXT_REG_BASE            0x00028000u
#define GM_NATIVE_GFX12_CONTEXT_REG_END             0x00030000u
#define GM_NATIVE_GFX12_UCONFIG_REG_BASE            0x00030000u
#define GM_NATIVE_GFX12_UCONFIG_REG_END             0x00040000u

/* ---- PM4 Type-3 Graphics packet opcodes ---- */
#define GM_NATIVE_PM4_OP_SET_BASE                   0x11u
#define GM_NATIVE_PM4_OP_CLEAR_STATE                0x12u
#define GM_NATIVE_PM4_OP_INDEX_BUFFER_SIZE          0x13u
#define GM_NATIVE_PM4_OP_COND_EXEC                  0x22u
#define GM_NATIVE_PM4_OP_DRAW_INDIRECT              0x24u
#define GM_NATIVE_PM4_OP_COPY_DATA                  0x40u
#define GM_NATIVE_PM4_OP_DRAW_INDEX_INDIRECT        0x25u
#define GM_NATIVE_PM4_OP_INDEX_BASE                 0x26u
#define GM_NATIVE_PM4_OP_DRAW_INDEX_2               0x27u
#define GM_NATIVE_PM4_OP_CONTEXT_CONTROL            0x28u
#define GM_NATIVE_PM4_OP_INDEX_TYPE                 0x2Au
#define GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO            0x2Du
#define GM_NATIVE_PM4_OP_NUM_INSTANCES              0x2Fu
#define GM_NATIVE_PM4_OP_WRITE_DATA                 0x37u
#define GM_NATIVE_PM4_OP_INDIRECT_BUFFER            0x3Fu
#define GM_NATIVE_PM4_OP_PFP_SYNC_ME                0x42u
#define GM_NATIVE_PM4_OP_SET_CONTEXT_REG            0x69u
#define GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX      0x7Au
#define GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS      0xB8u
#define GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS           0xBAu
#define GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS      0xBEu
#define GM_NATIVE_PM4_OP_UPDATE_DB_SUMM_TIMEOUT     0xEFu

#define GM_NATIVE_PM4_RESET_FILTER_CAM              (1u << 2)

/* INDIRECT_BUFFER control word (DW3) bitfields */
#define GM_NATIVE_IB_CNTL_SIZE_MASK                 0x000FFFFFu
#define GM_NATIVE_IB_CNTL_CHAIN                     (1u << 20)
#define GM_NATIVE_IB_CNTL_PRE_ENA                   (1u << 21)
#define GM_NATIVE_IB_CNTL_VALID                     (1u << 23)

/* ACQUIRE_MEM graphics ring encoding (amd_cp_packets_gfx12.h: PFP=0, ME=1<<31) */
#define GM_NATIVE_GFX12_ACQUIRE_COHER_SIZE_HI       0x00FFFFFFu
#define GM_NATIVE_ACQUIRE_ENGINE_PFP                0u
#define GM_NATIVE_ACQUIRE_ENGINE_ME                 (1u << 31)

/* GFX12 PWS (Pixel Wait Sync) bitfields for RELEASE_MEM / ACQUIRE_MEM */
#define GM_NATIVE_RELEASE_MEM_PWS_ENABLE            (1u << 31)
#define GM_NATIVE_RELEASE_MEM_GCR_SEQ_FORWARD       (1u << 22)
#define GM_NATIVE_RELEASE_MEM_GCR_GLV_INV           (1u << 14)
#define GM_NATIVE_RELEASE_MEM_GCR_GLK_INV           (1u << 30)
#define GM_NATIVE_ACQUIRE_PWS_STAGE_CP_PFP          (4u << 11)
#define GM_NATIVE_ACQUIRE_PWS_STAGE_CP_ME           (5u << 11)
#define GM_NATIVE_ACQUIRE_PWS_COUNTER_TS            (0u << 14)
#define GM_NATIVE_ACQUIRE_PWS_ENA2                  (1u << 17)
#define GM_NATIVE_ACQUIRE_PWS_ENA                   (1u << 31)

/* SET_BASE base_index for draw indirect */
#define GM_NATIVE_SET_BASE_DRAW_INDIRECT            1u

/* SET_UCONFIG_REG_INDEX selector indices */
#define GM_NATIVE_UCFG_IDX_PRIM_TYPE                1u
#define GM_NATIVE_UCFG_IDX_INDEX_TYPE               2u

/* ---- GFX12 VGT event types (V_028A90_*, verified against Mesa gfx12.json) ---- */
#define GM_NATIVE_EVENT_CS_PARTIAL_FLUSH            0x07u
#define GM_NATIVE_EVENT_VS_PARTIAL_FLUSH            0x0Fu
#define GM_NATIVE_EVENT_PS_PARTIAL_FLUSH            0x10u
#define GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV_TS      0x14u
#define GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV         0x16u
#define GM_NATIVE_EVENT_VGT_FLUSH                   0x24u
#define GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS           0x28u
#define GM_NATIVE_EVENT_DB_CACHE_FLUSH_AND_INV      0x2Au
#define GM_NATIVE_EVENT_FLUSH_AND_INV_DB_DATA_TS    0x2Bu
#define GM_NATIVE_EVENT_INVALID_GFX12_DB_META       0x2Cu /* Not valid on GFX12 */
#define GM_NATIVE_EVENT_FLUSH_AND_INV_CB_DATA_TS    0x2Du
#define GM_NATIVE_EVENT_FLUSH_AND_INV_CB_META       0x2Eu
#define GM_NATIVE_EVENT_FLUSH_AND_INV_CB_PIXEL_DATA 0x31u
#define GM_NATIVE_EVENT_PIXEL_PIPE_STAT_CONTROL     0x38u
#define GM_NATIVE_EVENT_PIXEL_PIPE_STAT_DUMP        0x39u
#define GM_NATIVE_EVENT_ZPASS_DONE                  0x01u

/* GFX12 DB_COUNT_CONTROL (0x00028060) bitfields (verified against Mesa gfx12.json). */
#define GM_NATIVE_DB_COUNT_PERFECT_ZPASS_COUNTS       (1u << 1)
#define GM_NATIVE_DB_COUNT_DISABLE_CONSERVATIVE_ZPASS (1u << 2)
#define GM_NATIVE_DB_COUNT_ZPASS_ENABLE               (1u << 8)
#define GM_NATIVE_DB_COUNT_SLICE_EVEN_ENABLE          (1u << 24)
#define GM_NATIVE_DB_COUNT_SLICE_ODD_ENABLE           (1u << 28)
#define GM_NATIVE_DB_COUNT_CONTROL_GFX12_OCCLUSION_ON \
    (GM_NATIVE_DB_COUNT_PERFECT_ZPASS_COUNTS |        \
     GM_NATIVE_DB_COUNT_DISABLE_CONSERVATIVE_ZPASS |  \
     GM_NATIVE_DB_COUNT_ZPASS_ENABLE |                \
     GM_NATIVE_DB_COUNT_SLICE_EVEN_ENABLE |           \
     GM_NATIVE_DB_COUNT_SLICE_ODD_ENABLE)

/* Per-query scratch byte size across active render backends (16B [begin_u64, end_u64] per RB). */
static inline uint64_t gm_native_occlusion_query_bytes(uint32_t rb_count) {
    if (rb_count == 0u || rb_count > 32u)
        return 0ull;
    return (uint64_t)rb_count * 16ull;
}

/* EVENT_WRITE / RELEASE_MEM word helpers */
#define GM_NATIVE_EVENT_WORD(event_type, event_index) \
    (((event_type) & 0x3Fu) | (((event_index) & 0xFu) << 8))

/* ---- Exact GFX12 Graphics SH registers (0x00B000..0x00BFFF) ---- */
#define GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS     0x0000B018u
#define GM_NATIVE_R_00B01C_SPI_SHADER_PGM_RSRC4_PS     0x0000B01Cu
#define GM_NATIVE_R_00B020_SPI_SHADER_PGM_LO_PS        0x0000B020u
#define GM_NATIVE_R_00B024_SPI_SHADER_PGM_HI_PS        0x0000B024u
#define GM_NATIVE_R_00B028_SPI_SHADER_PGM_RSRC1_PS     0x0000B028u
#define GM_NATIVE_R_00B02C_SPI_SHADER_PGM_RSRC2_PS     0x0000B02Cu
#define GM_NATIVE_R_00B030_SPI_SHADER_USER_DATA_PS_0   0x0000B030u
#define GM_NATIVE_R_00B0C0_SPI_SHADER_REQ_CTRL_PS      0x0000B0C0u
#define GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS 0x0000B0C4u
#define GM_NATIVE_R_00B0C8_SPI_SHADER_USER_ACCUM_PS_0  0x0000B0C8u

#define GM_NATIVE_R_00B210_SPI_SHADER_PGM_LO_GS        0x0000B210u /* GFX12 NGG s[0:1] ring_offsets LO */
#define GM_NATIVE_R_00B214_SPI_SHADER_PGM_HI_GS        0x0000B214u /* GFX12 NGG s[0:1] ring_offsets HI */
#define GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES        0x0000B218u
#define GM_NATIVE_R_00B21C_SPI_SHADER_PGM_RSRC3_GS     0x0000B21Cu
#define GM_NATIVE_R_00B220_SPI_SHADER_PGM_RSRC4_GS     0x0000B220u
#define GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES        0x0000B224u /* GFX12 NGG shader PC (va >> 8) */
#define GM_NATIVE_R_00B228_SPI_SHADER_PGM_RSRC1_GS     0x0000B228u
#define GM_NATIVE_R_00B22C_SPI_SHADER_PGM_RSRC2_GS     0x0000B22Cu
#define GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0   0x0000B230u
#define GM_NATIVE_R_00B2C8_SPI_SHADER_USER_ACCUM_ESGS0 0x0000B2C8u

#define GM_NATIVE_R_00B410_SPI_SHADER_PGM_LO_HS        0x0000B410u /* GFX12 LSHS s[0:1] ring_offsets LO */
#define GM_NATIVE_R_00B414_SPI_SHADER_PGM_HI_HS        0x0000B414u /* GFX12 LSHS s[0:1] ring_offsets HI */
#define GM_NATIVE_R_00B418_SPI_SHADER_PGM_HI_LS        0x0000B418u
#define GM_NATIVE_R_00B41C_SPI_SHADER_PGM_RSRC3_HS     0x0000B41Cu
#define GM_NATIVE_R_00B420_SPI_SHADER_PGM_RSRC4_HS     0x0000B420u
#define GM_NATIVE_R_00B424_SPI_SHADER_PGM_LO_LS        0x0000B424u /* GFX12 LSHS shader PC (va >> 8) */
#define GM_NATIVE_R_00B428_SPI_SHADER_PGM_RSRC1_HS     0x0000B428u
#define GM_NATIVE_R_00B42C_SPI_SHADER_PGM_RSRC2_HS     0x0000B42Cu
#define GM_NATIVE_R_00B430_SPI_SHADER_USER_DATA_HS_0   0x0000B430u
#define GM_NATIVE_R_00B4C8_SPI_SHADER_USER_ACCUM_LSHS0 0x0000B4C8u

/* ---- Exact GFX12 Graphics Context registers (0x028000..0x02FFFF) ---- */
/* Depth / Stencil */
#define GM_NATIVE_R_028000_DB_RENDER_CONTROL           0x00028000u
#define GM_NATIVE_R_028004_DB_DEPTH_VIEW               0x00028004u
#define GM_NATIVE_R_028008_DB_DEPTH_VIEW1              0x00028008u
#define GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE          0x0002800Cu
#define GM_NATIVE_R_028010_DB_RENDER_OVERRIDE2         0x00028010u
#define GM_NATIVE_R_028014_DB_DEPTH_SIZE_XY            0x00028014u
#define GM_NATIVE_R_028018_DB_Z_INFO                   0x00028018u
#define GM_NATIVE_R_02801C_DB_STENCIL_INFO             0x0002801Cu
#define GM_NATIVE_R_028020_DB_Z_READ_BASE              0x00028020u
#define GM_NATIVE_R_028024_DB_Z_READ_BASE_HI           0x00028024u
#define GM_NATIVE_R_028028_DB_Z_WRITE_BASE             0x00028028u
#define GM_NATIVE_R_02802C_DB_Z_WRITE_BASE_HI          0x0002802Cu
#define GM_NATIVE_R_028030_DB_STENCIL_READ_BASE        0x00028030u
#define GM_NATIVE_R_028034_DB_STENCIL_READ_BASE_HI     0x00028034u
#define GM_NATIVE_R_028038_DB_STENCIL_WRITE_BASE       0x00028038u
#define GM_NATIVE_R_02803C_DB_STENCIL_WRITE_BASE_HI    0x0002803Cu
#define GM_NATIVE_R_028040_DB_GL1_INTERFACE_CONTROL    0x00028040u
#define GM_NATIVE_R_028048_DB_MEM_TEMPORAL             0x00028048u
#define GM_NATIVE_R_028060_DB_COUNT_CONTROL            0x00028060u
#define GM_NATIVE_R_028064_DB_VIEWPORT_CONTROL         0x00028064u
#define GM_NATIVE_R_028068_DB_SPI_VRS_CENTER_LOCATION  0x00028068u
#define GM_NATIVE_R_02806C_DB_SHADER_CONTROL           0x0002806Cu
#define GM_NATIVE_R_028050_DB_DEPTH_BOUNDS_MIN         0x00028050u /* followed by _MAX */
#define GM_NATIVE_R_028070_DB_DEPTH_CONTROL            0x00028070u
#define GM_NATIVE_R_028074_DB_STENCIL_CONTROL          0x00028074u
#define GM_NATIVE_R_028078_DB_EQAA                     0x00028078u
#define GM_NATIVE_R_02807C_DB_ALPHA_TO_MASK            0x0002807Cu
#define GM_NATIVE_R_028080_TA_BC_BASE_ADDR             0x00028080u
#define GM_NATIVE_R_028084_TA_BC_BASE_ADDR_HI          0x00028084u
#define GM_NATIVE_R_028088_DB_STENCIL_REF              0x00028088u
#define GM_NATIVE_R_02808C_DB_STENCIL_OPVAL            0x0002808Cu
#define GM_NATIVE_R_028090_DB_STENCIL_READ_MASK        0x00028090u
#define GM_NATIVE_R_028094_DB_STENCIL_WRITE_MASK       0x00028094u
#define GM_NATIVE_R_0280F8_SC_MEM_TEMPORAL             0x000280F8u
#define GM_NATIVE_R_0280FC_SC_MEM_SPEC_READ            0x000280FCu

/* Scissor & Viewport */
#define GM_NATIVE_R_028180_PA_SC_SCREEN_SCISSOR_TL     0x00028180u
#define GM_NATIVE_R_028184_PA_SC_SCREEN_SCISSOR_BR     0x00028184u
#define GM_NATIVE_R_028200_PA_SC_WINDOW_OFFSET         0x00028200u
#define GM_NATIVE_R_028204_PA_SC_WINDOW_SCISSOR_TL     0x00028204u
#define GM_NATIVE_R_028208_PA_SC_WINDOW_SCISSOR_BR     0x00028208u
#define GM_NATIVE_R_028230_PA_SC_EDGERULE              0x00028230u
#define GM_NATIVE_R_028240_PA_SC_GENERIC_SCISSOR_TL    0x00028240u
#define GM_NATIVE_R_028244_PA_SC_GENERIC_SCISSOR_BR    0x00028244u
#define GM_NATIVE_R_028250_PA_SC_VPORT_SCISSOR_0_TL    0x00028250u
#define GM_NATIVE_R_028254_PA_SC_VPORT_SCISSOR_0_BR    0x00028254u
#define GM_NATIVE_PA_SC_VPORT_SCISSOR_STRIDE           0x00000008u

#define GM_NATIVE_R_028358_PA_SC_SCREEN_EXTENT_CNTL    0x00028358u
#define GM_NATIVE_R_02835C_PA_SC_TILE_STEERING_OVRD    0x0002835Cu
#define GM_NATIVE_R_0283E0_PA_SC_VRS_INFO              0x000283E0u
#define GM_NATIVE_R_02840C_VGT_MULTI_PRIM_IB_RESET_IDX 0x0002840Cu
#define GM_NATIVE_R_028B78_PA_SU_POLY_OFFSET_DB_FMT_CNTL 0x00028B78u
#define GM_NATIVE_R_028410_CB_RMI_GL2_CACHE_CONTROL    0x00028410u
#define GM_NATIVE_R_028414_CB_BLEND_RED                0x00028414u
#define GM_NATIVE_R_028418_CB_BLEND_GREEN              0x00028418u
#define GM_NATIVE_R_02841C_CB_BLEND_BLUE               0x0002841Cu
#define GM_NATIVE_R_028420_CB_BLEND_ALPHA              0x00028420u

#define GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE          0x0002843Cu
#define GM_NATIVE_R_028440_PA_CL_VPORT_XOFFSET         0x00028440u
#define GM_NATIVE_R_028444_PA_CL_VPORT_YSCALE          0x00028444u
#define GM_NATIVE_R_028448_PA_CL_VPORT_YOFFSET         0x00028448u
#define GM_NATIVE_R_02844C_PA_CL_VPORT_ZSCALE          0x0002844Cu
#define GM_NATIVE_R_028450_PA_CL_VPORT_ZOFFSET         0x00028450u
#define GM_NATIVE_R_028454_PA_SC_VPORT_ZMIN_0          0x00028454u
#define GM_NATIVE_R_028458_PA_SC_VPORT_ZMAX_0          0x00028458u
#define GM_NATIVE_PA_CL_VPORT_STRIDE                   0x00000020u

/* SPI Interpolation, PS Inputs & GFX Scratch */
#define GM_NATIVE_R_028640_SPI_PS_IN_CONTROL           0x00028640u
#define GM_NATIVE_R_028644_SPI_INTERP_CONTROL_0        0x00028644u
#define GM_NATIVE_R_028648_SPI_SHADER_IDX_FORMAT       0x00028648u
#define GM_NATIVE_R_02864C_SPI_SHADER_POS_FORMAT       0x0002864Cu
#define GM_NATIVE_R_028650_SPI_SHADER_Z_FORMAT         0x00028650u
#define GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT       0x00028654u
#define GM_NATIVE_R_028658_SPI_BARYC_CNTL              0x00028658u
#define GM_NATIVE_R_02865C_SPI_PS_INPUT_ENA            0x0002865Cu
#define GM_NATIVE_R_028660_SPI_PS_INPUT_ADDR           0x00028660u
#define GM_NATIVE_R_028664_SPI_PS_INPUT_CNTL_0         0x00028664u
#define GM_NATIVE_R_0286E4_SPI_BARYC_SSAA_CNTL         0x000286E4u
#define GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE            0x000286E8u
#define GM_NATIVE_R_0286EC_SPI_GFX_SCRATCH_BASE_LO     0x000286ECu
#define GM_NATIVE_R_0286F0_SPI_GFX_SCRATCH_BASE_HI     0x000286F0u

/* SX / CB Blend & Control */
#define GM_NATIVE_R_028750_SX_PS_DOWNCONVERT_CONTROL   0x00028750u
#define GM_NATIVE_R_028754_SX_PS_DOWNCONVERT           0x00028754u
#define GM_NATIVE_R_028758_SX_BLEND_OPT_EPSILON        0x00028758u
#define GM_NATIVE_R_02875C_SX_BLEND_OPT_CONTROL        0x0002875Cu
#define GM_NATIVE_R_028760_SX_MRT0_BLEND_OPT           0x00028760u
#define GM_NATIVE_R_028780_CB_BLEND0_CONTROL           0x00028780u
#define GM_NATIVE_R_0287D4_PA_CL_POINT_X_RAD           0x000287D4u
#define GM_NATIVE_R_0287D8_PA_CL_POINT_Y_RAD           0x000287D8u
#define GM_NATIVE_R_0287DC_PA_CL_POINT_SIZE            0x000287DCu
#define GM_NATIVE_R_0287E0_PA_CL_POINT_CULL_RAD        0x000287E0u
#define GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP  0x000287FCu

/* PA Clip / Mode / CB Global */
#define GM_NATIVE_R_028810_PA_CL_CLIP_CNTL             0x00028810u
#define GM_NATIVE_R_028814_PA_CL_VTE_CNTL              0x00028814u
#define GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL           0x00028818u
#define GM_NATIVE_R_02881C_PA_SU_SC_MODE_CNTL          0x0002881Cu
#define GM_NATIVE_R_028820_PA_CL_NANINF_CNTL           0x00028820u
#define GM_NATIVE_R_028824_PA_SU_LINE_STIPPLE_CNTL     0x00028824u
#define GM_NATIVE_R_028828_PA_SU_LINE_STIPPLE_SCALE    0x00028828u
#define GM_NATIVE_R_02882C_PA_SU_PRIM_FILTER_CNTL      0x0002882Cu
#define GM_NATIVE_R_028830_PA_SU_SMALL_PRIM_FILTER     0x00028830u
#define GM_NATIVE_R_02883C_PA_SU_OVER_RAST_CNTL        0x0002883Cu
#define GM_NATIVE_R_028840_PA_STEREO_CNTL              0x00028840u
#define GM_NATIVE_R_028848_PA_CL_VRS_CNTL              0x00028848u
#define GM_NATIVE_R_028850_CB_TARGET_MASK              0x00028850u
#define GM_NATIVE_R_028854_CB_SHADER_MASK              0x00028854u
#define GM_NATIVE_R_028858_CB_COLOR_CONTROL            0x00028858u

/* Points / Lines / VGT / HiZ / Binner */
#define GM_NATIVE_R_028A00_PA_SU_POINT_SIZE            0x00028A00u
#define GM_NATIVE_R_028A04_PA_SU_POINT_MINMAX          0x00028A04u
#define GM_NATIVE_R_028A08_PA_SU_LINE_CNTL             0x00028A08u
#define GM_NATIVE_R_028A18_VGT_HOS_MAX_TESS_LEVEL      0x00028A18u
#define GM_NATIVE_R_028A1C_VGT_HOS_MIN_TESS_LEVEL      0x00028A1Cu
#define GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0           0x00028A48u
#define GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1           0x00028A4Cu
#define GM_NATIVE_R_028A50_GE_SE_ENHANCE               0x00028A50u
#define GM_NATIVE_R_028A70_GE_IA_ENHANCE               0x00028A70u
#define GM_NATIVE_R_028A80_GE_WD_ENHANCE               0x00028A80u
#define GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN        0x00028A98u
#define GM_NATIVE_R_028A9C_VGT_REUSE_OFF               0x00028A9Cu
#define GM_NATIVE_R_028AA0_VGT_DRAW_PAYLOAD_CNTL       0x00028AA0u
#define GM_NATIVE_R_028ABC_DB_HTILE_SURFACE            0x00028ABCu
#define GM_NATIVE_R_028B3C_VGT_GS_INSTANCE_CNT         0x00028B3Cu
#define GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL          0x00028B4Cu
#define GM_NATIVE_R_028B50_VGT_TESS_DISTRIBUTION       0x00028B50u
#define GM_NATIVE_R_028B94_PA_SC_HIZ_INFO              0x00028B94u
#define GM_NATIVE_R_028B98_PA_SC_HIS_INFO              0x00028B98u
#define GM_NATIVE_R_028B9C_PA_SC_HIZ_BASE              0x00028B9Cu
#define GM_NATIVE_R_028BA0_PA_SC_HIZ_BASE_EXT          0x00028BA0u
#define GM_NATIVE_R_028BA4_PA_SC_HIZ_SIZE_XY           0x00028BA4u
#define GM_NATIVE_R_028BA8_PA_SC_HIS_BASE              0x00028BA8u
#define GM_NATIVE_R_028BAC_PA_SC_HIS_BASE_EXT          0x00028BACu
#define GM_NATIVE_R_028BB0_PA_SC_HIS_SIZE_XY           0x00028BB0u
#define GM_NATIVE_R_028BBC_PA_SC_HISZ_CONTROL          0x00028BBCu
#define GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE  0x00028BC0u
#define GM_NATIVE_R_028BDC_PA_SC_LINE_CNTL             0x00028BDCu
#define GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG             0x00028BE0u
#define GM_NATIVE_R_028BE4_PA_SU_VTX_CNTL              0x00028BE4u
#define GM_NATIVE_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0     0x00028C38u
#define GM_NATIVE_R_028C3C_PA_SC_AA_MASK_X0Y1_X1Y1     0x00028C3Cu
#define GM_NATIVE_R_028C40_PA_SC_BINNER_TIMEOUT        0x00028C40u
#define GM_NATIVE_R_028C44_PA_SC_BINNER_CNTL_0         0x00028C44u
#define GM_NATIVE_R_028C48_PA_SC_BINNER_CNTL_1         0x00028C48u
#define GM_NATIVE_R_028C4C_PA_SC_BINNER_CNTL_2         0x00028C4Cu
#define GM_NATIVE_R_028C50_PA_SC_NGG_MODE_CNTL         0x00028C50u
#define GM_NATIVE_R_028C54_PA_SC_CONSERVATIVE_RAST     0x00028C54u
#define GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES     0x00028C5Cu
#define GM_NATIVE_R_028C58_PA_SC_SHADER_CONTROL        0x00028C58u
#define GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE          0x0002800Cu
#define GM_NATIVE_R_028060_DB_COUNT_CONTROL            0x00028060u
#define GM_NATIVE_R_02820C_PA_SC_CLIPRECT_RULE         0x0002820Cu
#define GM_NATIVE_R_028234_PA_SU_HW_SCREEN_OFFSET      0x00028234u
#define GM_NATIVE_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL     0x000283D0u
#define GM_NATIVE_R_02842C_PA_CL_GB_VERT_CLIP_ADJ      0x0002842Cu
#define GM_NATIVE_R_028754_SX_PS_DOWNCONVERT           0x00028754u
#define GM_NATIVE_R_028758_SX_BLEND_OPT_EPSILON        0x00028758u
#define GM_NATIVE_R_02875C_SX_BLEND_OPT_CONTROL        0x0002875Cu
#define GM_NATIVE_R_028848_PA_CL_VRS_CNTL              0x00028848u
#define GM_NATIVE_R_028BF0_PA_SC_CENTROID_PRIORITY_0   0x00028BF0u
#define GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0 0x00028BF8u
#define GM_NATIVE_R_028C08_PA_SC_AA_SAMPLE_LOCS_X1Y0_0 0x00028C08u
#define GM_NATIVE_R_028C18_PA_SC_AA_SAMPLE_LOCS_X0Y1_0 0x00028C18u
#define GM_NATIVE_R_028C28_PA_SC_AA_SAMPLE_LOCS_X1Y1_0 0x00028C28u

/* Color Targets CB_COLOR0..7 (stride 0x24 for primary block, 0x04 for EXT/INFO/MEM) */
#define GM_NATIVE_R_028C60_CB_COLOR0_BASE              0x00028C60u
#define GM_NATIVE_R_CB_COLOR0_VIEW                     0x00028C64u
#define GM_NATIVE_R_028C68_CB_COLOR0_VIEW2             0x00028C68u
#define GM_NATIVE_R_028C6C_CB_COLOR0_ATTRIB            0x00028C6Cu
#define GM_NATIVE_R_028C70_CB_COLOR0_FDCC_CONTROL      0x00028C70u
#define GM_NATIVE_R_028C78_CB_COLOR0_ATTRIB2           0x00028C78u
#define GM_NATIVE_R_028C7C_CB_COLOR0_ATTRIB3           0x00028C7Cu
#define GM_NATIVE_CB_COLOR_BLOCK_STRIDE                0x00000024u
#define GM_NATIVE_R_028E40_CB_COLOR0_BASE_EXT          0x00028E40u
#define GM_NATIVE_R_028EC0_CB_COLOR0_INFO              0x00028EC0u
#define GM_NATIVE_R_028F00_CB_MEM0_INFO                0x00028F00u
#define GM_NATIVE_MAX_COLOR_TARGETS                    8u
#define GM_NATIVE_MAX_VIEWPORTS                        16u

/* ---- Exact GFX12 Graphics Uconfig registers (0x030000..0x03FFFF) ---- */
#define GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE          0x00030908u
#define GM_NATIVE_R_03090C_VGT_INDEX_TYPE              0x0003090Cu
#define GM_NATIVE_R_030924_GE_MIN_VTX_INDX             0x00030924u
#define GM_NATIVE_R_030928_GE_INDX_OFFSET              0x00030928u
#define GM_NATIVE_R_03092C_GE_MULTI_PRIM_IB_RESET_EN   0x0003092Cu
#define GM_NATIVE_R_030950_GE_GS_THROTTLE              0x00030950u
#define GM_NATIVE_R_030964_GE_MAX_VTX_INDX             0x00030964u
#define GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID        0x00030968u
#define GM_NATIVE_R_03096C_GE_CNTL                     0x0003096Cu
#define GM_NATIVE_R_03097C_GE_STEREO_CNTL              0x0003097Cu
#define GM_NATIVE_R_030980_GE_USER_VGPR_EN             0x00030980u
#define GM_NATIVE_R_030988_VGT_PRIMITIVEID_EN          0x00030988u
#define GM_NATIVE_R_03098C_GE_VRS_RATE                 0x0003098Cu
#define GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE        0x00030998u
#define GM_NATIVE_R_0309A0_GE_POS_RING_BASE            0x000309A0u
#define GM_NATIVE_R_0309A4_GE_POS_RING_SIZE            0x000309A4u
#define GM_NATIVE_R_0309A8_GE_PRIM_RING_BASE           0x000309A8u
#define GM_NATIVE_R_0309AC_GE_PRIM_RING_SIZE           0x000309ACu
#define GM_NATIVE_R_0309B4_VGT_PRIMITIVEID_RESET       0x000309B4u
#define GM_NATIVE_R_030A00_PA_SU_LINE_STIPPLE_VALUE    0x00030A00u
#define GM_NATIVE_R_030A04_PA_SC_LINE_STIPPLE_STATE    0x00030A04u
#define GM_NATIVE_R_031110_SPI_GS_THROTTLE_CNTL1       0x00031110u
#define GM_NATIVE_R_031114_SPI_GS_THROTTLE_CNTL2       0x00031114u
#define GM_NATIVE_R_031118_SPI_ATTRIBUTE_RING_BASE     0x00031118u
#define GM_NATIVE_R_03111C_SPI_ATTRIBUTE_RING_SIZE     0x0003111Cu
#define GM_NATIVE_R_031128_SPI_GRP_LAUNCH_GUARANTEE_EN 0x00031128u
#define GM_NATIVE_R_03112C_SPI_GRP_LAUNCH_GUARANTEE_CT 0x0003112Cu

/* ---- Register bitfield definitions ---- */
/* PA_SU_SC_MODE_CNTL (0x02881C) */
#define GM_NATIVE_PA_SU_SC_CULL_FRONT                  (1u << 0)
#define GM_NATIVE_PA_SU_SC_CULL_BACK                   (1u << 1)
#define GM_NATIVE_PA_SU_SC_FACE_CW                     (1u << 2)
#define GM_NATIVE_PA_SU_SC_POLY_MODE_DUAL              (1u << 3)
#define GM_NATIVE_PA_SU_SC_POLYMODE_FRONT(x)           (((x) & 0x7u) << 5)
#define GM_NATIVE_PA_SU_SC_POLYMODE_BACK(x)            (((x) & 0x7u) << 8)
#define GM_NATIVE_PA_SU_SC_POLY_OFFSET_FRONT_EN        (1u << 11)
#define GM_NATIVE_PA_SU_SC_POLY_OFFSET_BACK_EN         (1u << 12)
#define GM_NATIVE_PA_SU_SC_POLY_OFFSET_PARA_EN         (1u << 13)
#define GM_NATIVE_PA_SU_SC_VTX_WINDOW_OFFSET_EN        (1u << 16)
#define GM_NATIVE_PA_SU_SC_PROVOKING_VTX_LAST          (1u << 19)
#define GM_NATIVE_PA_SU_SC_MULTI_PRIM_IB_ENA           (1u << 21)

#define GM_NATIVE_POLYMODE_PTYPE_POINTS                0u
#define GM_NATIVE_POLYMODE_PTYPE_LINES                 1u
#define GM_NATIVE_POLYMODE_PTYPE_TRIANGLES             2u

/* PA_CL_CLIP_CNTL (0x028810) */
#define GM_NATIVE_PA_CL_CLIP_UCP_MASK(m)               ((m) & 0x3Fu)
#define GM_NATIVE_PA_CL_CLIP_PS_UCP_Y_SCALE_NEG        (1u << 13)
#define GM_NATIVE_PA_CL_CLIP_DISABLE                   (1u << 16)
#define GM_NATIVE_PA_CL_CLIP_DX_CLIP_SPACE_DEF         (1u << 19)
#define GM_NATIVE_PA_CL_CLIP_DX_RAST_KILL              (1u << 22)
#define GM_NATIVE_PA_CL_CLIP_DX_LINEAR_ATTR_CLIP_ENA   (1u << 24)
#define GM_NATIVE_PA_CL_CLIP_VTE_VPORT_PROVOKE_DISABLE (1u << 25)
#define GM_NATIVE_PA_CL_CLIP_ZCLIP_NEAR_DISABLE        (1u << 26)
#define GM_NATIVE_PA_CL_CLIP_ZCLIP_FAR_DISABLE         (1u << 27)

/* PA_CL_VTE_CNTL (0x028814) */
#define GM_NATIVE_PA_CL_VTE_VPORT_X_SCALE_ENA          (1u << 0)
#define GM_NATIVE_PA_CL_VTE_VPORT_X_OFFSET_ENA         (1u << 1)
#define GM_NATIVE_PA_CL_VTE_VPORT_Y_SCALE_ENA          (1u << 2)
#define GM_NATIVE_PA_CL_VTE_VPORT_Y_OFFSET_ENA         (1u << 3)
#define GM_NATIVE_PA_CL_VTE_VPORT_Z_SCALE_ENA          (1u << 4)
#define GM_NATIVE_PA_CL_VTE_VPORT_Z_OFFSET_ENA         (1u << 5)
#define GM_NATIVE_PA_CL_VTE_VTX_W0_FMT                 (1u << 10)
#define GM_NATIVE_PA_CL_VTE_DEFAULT_3D \
    (GM_NATIVE_PA_CL_VTE_VPORT_X_SCALE_ENA | GM_NATIVE_PA_CL_VTE_VPORT_X_OFFSET_ENA | \
     GM_NATIVE_PA_CL_VTE_VPORT_Y_SCALE_ENA | GM_NATIVE_PA_CL_VTE_VPORT_Y_OFFSET_ENA | \
     GM_NATIVE_PA_CL_VTE_VPORT_Z_SCALE_ENA | GM_NATIVE_PA_CL_VTE_VPORT_Z_OFFSET_ENA | \
     GM_NATIVE_PA_CL_VTE_VTX_W0_FMT)

/* PA_CL_VS_OUT_CNTL (0x028818) */
#define GM_NATIVE_PA_CL_VS_OUT_CLIP_DIST_MASK(m)       ((m) & 0xFFu)
#define GM_NATIVE_PA_CL_VS_OUT_CULL_DIST_MASK(m)       (((m) & 0xFFu) << 8)
#define GM_NATIVE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE      (1u << 16)
#define GM_NATIVE_PA_CL_VS_OUT_USE_VTX_RT_INDX         (1u << 18)
#define GM_NATIVE_PA_CL_VS_OUT_USE_VTX_VP_INDX         (1u << 19)
#define GM_NATIVE_PA_CL_VS_OUT_MISC_VEC_ENA            (1u << 21)
#define GM_NATIVE_PA_CL_VS_OUT_CCDIST0_VEC_ENA         (1u << 22)
#define GM_NATIVE_PA_CL_VS_OUT_CCDIST1_VEC_ENA         (1u << 23)
#define GM_NATIVE_PA_CL_VS_OUT_MISC_SIDE_BUS_ENA       (1u << 24)
#define GM_NATIVE_PA_CL_VS_OUT_USE_VTX_VRS_RATE        (1u << 28)

/* PA_SC_LINE_CNTL (0x028BDC) */
#define GM_NATIVE_PA_SC_LINE_EXPAND_WIDTH              (1u << 9)
#define GM_NATIVE_PA_SC_LINE_LAST_PIXEL                (1u << 10)
#define GM_NATIVE_PA_SC_LINE_PERP_ENDCAP_ENA           (1u << 11)
#define GM_NATIVE_PA_SC_LINE_DX10_DIAMOND_TEST_ENA     (1u << 12)

/* SPI_INTERP_CONTROL_0 (0x028644) */
#define GM_NATIVE_SPI_INTERP_FLAT_SHADE_ENA            (1u << 0)
#define GM_NATIVE_SPI_INTERP_PNT_SPRITE_ENA            (1u << 1)
#define GM_NATIVE_SPI_INTERP_PNT_OVRD_X(v)             (((v) & 0x7u) << 2)
#define GM_NATIVE_SPI_INTERP_PNT_OVRD_Y(v)             (((v) & 0x7u) << 5)
#define GM_NATIVE_SPI_INTERP_PNT_OVRD_Z(v)             (((v) & 0x7u) << 8)
#define GM_NATIVE_SPI_INTERP_PNT_OVRD_W(v)             (((v) & 0x7u) << 11)
#define GM_NATIVE_SPI_INTERP_PNT_SPRITE_TOP_1          (1u << 14)
#define GM_NATIVE_SPI_PNT_SEL_0                        0u
#define GM_NATIVE_SPI_PNT_SEL_1                        1u
#define GM_NATIVE_SPI_PNT_SEL_S                        2u

/* SPI_PS_INPUT_CNTL_0..31 (0x028664 + 4*i, verified against Mesa gfx12.json) */
#define GM_NATIVE_SPI_PS_INPUT_OFFSET(o)               ((o) & 0x3Fu)
#define GM_NATIVE_SPI_PS_INPUT_DEFAULT_VAL(v)          (((v) & 0x3u) << 8)
#define GM_NATIVE_SPI_PS_INPUT_FLAT_SHADE              (1u << 10)
#define GM_NATIVE_SPI_PS_INPUT_PRIM_ATTR               (1u << 12)

/* Encode a flat-shaded PS varying (e.g. [[viewport_array_index]], [[render_target_array_index]],
 * or [[primitive_id]]). Per-primitive mesh outputs set PRIM_ATTR instead of FLAT_SHADE. */
static inline uint32_t gm_native_gfx_encode_ps_input_cntl_flat(uint32_t vs_param_offset,
                                                               uint32_t default_val,
                                                               bool prim_attr) {
    return GM_NATIVE_SPI_PS_INPUT_OFFSET(vs_param_offset) |
           GM_NATIVE_SPI_PS_INPUT_DEFAULT_VAL(default_val) |
           (prim_attr ? GM_NATIVE_SPI_PS_INPUT_PRIM_ATTR : GM_NATIVE_SPI_PS_INPUT_FLAT_SHADE);
}
#define GM_NATIVE_SPI_PNT_SEL_T                        3u
#define GM_NATIVE_SPI_PNT_SEL_NONE                     4u

/* DB_DEPTH_CONTROL (0x028070) */
#define GM_NATIVE_DB_DEPTH_STENCIL_EN                  (1u << 0)
#define GM_NATIVE_DB_DEPTH_BOUNDS_EN                   (1u << 3)
#define GM_NATIVE_DB_DEPTH_Z_EN                        (1u << 1)
#define GM_NATIVE_DB_DEPTH_Z_WRITE_EN                  (1u << 2)
#define GM_NATIVE_DB_DEPTH_BOUNDS_EN                   (1u << 3)
#define GM_NATIVE_DB_DEPTH_ZFUNC(f)                    (((f) & 0x7u) << 4)
#define GM_NATIVE_DB_DEPTH_BACKFACE_EN                 (1u << 7)
#define GM_NATIVE_DB_DEPTH_STENCILFUNC(f)              (((f) & 0x7u) << 8)
#define GM_NATIVE_DB_DEPTH_STENCILFUNC_BF(f)           (((f) & 0x7u) << 20)

/* DB_STENCIL_CONTROL (0x028074) */
#define GM_NATIVE_DB_STENCIL_FAIL(op)                  (((op) & 0xFu) << 0)
#define GM_NATIVE_DB_STENCIL_ZPASS(op)                 (((op) & 0xFu) << 4)
#define GM_NATIVE_DB_STENCIL_ZFAIL(op)                 (((op) & 0xFu) << 8)
#define GM_NATIVE_DB_STENCIL_FAIL_BF(op)               (((op) & 0xFu) << 12)
#define GM_NATIVE_DB_STENCIL_ZPASS_BF(op)              (((op) & 0xFu) << 16)
#define GM_NATIVE_DB_STENCIL_ZFAIL_BF(op)              (((op) & 0xFu) << 20)

/* DB_Z_INFO (0x028018) & DB_STENCIL_INFO (0x02801C) */
#define GM_NATIVE_DB_Z_FMT_INVALID                     0u
#define GM_NATIVE_DB_Z_FMT_16                          1u
#define GM_NATIVE_DB_Z_FMT_24                          2u
#define GM_NATIVE_DB_Z_FMT_32_FLOAT                    3u
#define GM_NATIVE_DB_Z_INFO_FORMAT(f)                  ((f) & 0x3u)
#define GM_NATIVE_DB_Z_INFO_NUM_SAMPLES(s)             (((s) & 0x3u) << 2)
#define GM_NATIVE_DB_Z_INFO_SW_MODE(m)                 (((m) & 0x1Fu) << 4)
#define GM_NATIVE_DB_Z_INFO_MAXMIP(m)                  (((m) & 0x1Fu) << 15)
#define GM_NATIVE_DB_Z_INFO_TILE_SURFACE_EN            (1u << 29)

#define GM_NATIVE_DB_STENCIL_FMT_INVALID               0u
#define GM_NATIVE_DB_STENCIL_FMT_8                     1u
#define GM_NATIVE_DB_STENCIL_INFO_FORMAT(f)            ((f) & 0x1u)
#define GM_NATIVE_DB_STENCIL_INFO_SW_MODE(m)           (((m) & 0x1Fu) << 4)
#define GM_NATIVE_DB_STENCIL_INFO_TILE_DISABLE         (1u << 29)

/* DB_RENDER_CONTROL (0x028000) */
#define GM_NATIVE_DB_RC_STENCIL_CLEAR_EN               (1u << 1)
#define GM_NATIVE_DB_RC_STENCIL_COMPRESS_DIS           (1u << 5)
#define GM_NATIVE_DB_RC_DEPTH_COMPRESS_DIS             (1u << 6)
#define GM_NATIVE_DB_RC_DECOMPRESS_EN                  (1u << 12)
#define GM_NATIVE_DB_RC_PS_INVOKE_DIS                  (1u << 14)

/* DB_SHADER_CONTROL (0x02806C) */
#define GM_NATIVE_DB_SC_Z_EXPORT_EN                    (1u << 0)
#define GM_NATIVE_DB_SC_STENCIL_TEST_VAL_EXPORT_EN     (1u << 1)
#define GM_NATIVE_DB_SC_Z_ORDER(z)                     (((z) & 0x3u) << 4)
#define GM_NATIVE_DB_SC_Z_ORDER_LATE_Z                 0u
#define GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_LATE_Z    1u
#define GM_NATIVE_DB_SC_Z_ORDER_RE_Z                   2u
#define GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_RE_Z      3u
#define GM_NATIVE_DB_SC_KILL_EN                        (1u << 6)
#define GM_NATIVE_DB_SC_COVERAGE_TO_MASK_EN            (1u << 7)
#define GM_NATIVE_DB_SC_MASK_EXPORT_EN                 (1u << 8)
#define GM_NATIVE_DB_SC_EXEC_ON_HIER_FAIL              (1u << 9)
#define GM_NATIVE_DB_SC_EXEC_ON_NOOP                   (1u << 10)
#define GM_NATIVE_DB_SC_ALPHA_TO_MASK_DIS              (1u << 11)
#define GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER            (1u << 12)
#define GM_NATIVE_DB_SC_CONSERVATIVE_Z_EXPORT(z)        (((z) & 0x3u) << 13)
#define GM_NATIVE_DB_SC_PRIMITIVE_ORDERED              (1u << 16)
#define GM_NATIVE_DB_SC_OVERRIDE_RATE_EN               (1u << 25)
#define GM_NATIVE_DB_SC_OVERRIDE_RATE(log2)            (((log2) & 0x7u) << 26)

/* DB_ALPHA_TO_MASK (0x02807C) */
#define GM_NATIVE_DB_A2M_ENABLE                        (1u << 0)
#define GM_NATIVE_DB_A2M_OFFSET0(v)                    (((v) & 0x3u) << 8)
#define GM_NATIVE_DB_A2M_OFFSET1(v)                    (((v) & 0x3u) << 10)
#define GM_NATIVE_DB_A2M_OFFSET2(v)                    (((v) & 0x3u) << 12)
#define GM_NATIVE_DB_A2M_OFFSET3(v)                    (((v) & 0x3u) << 14)
#define GM_NATIVE_DB_A2M_OFFSET_ROUND                  (1u << 16)

/* PA_SC_HIZ_INFO (0x028B94), PA_SC_HIZ_SIZE_XY (0x028BA4) & PA_SC_HISZ_RENDER_OVERRIDE (0x028BC0) */
#define GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE             (1u << 0)
#define GM_NATIVE_PA_SC_HIZ_FORMAT_UNORM16             0u /* Mesa 27 GFX12: ALWAYS 0 even for Z32F */
#define GM_NATIVE_PA_SC_HIZ_FORMAT(f)                  (((f) & 0x1u) << 1)
/* Deprecated alias kept only for source compatibility; NEVER set on GFX12. */
#define GM_NATIVE_PA_SC_HIZ_FORMAT_Z32F                (1u << 1)
#define GM_NATIVE_PA_SC_HIZ_SW_MODE(m)                 (((m) & 0x7u) << 2)
#define GM_NATIVE_PA_SC_HIZ_DST_OUTSIDE_0_TO_1         (1u << 25)
#define GM_NATIVE_PA_SC_HIZ_SIZE_XY(w_tiles, h_tiles)  \
    ((((w_tiles) - 1u) & 0x1FFFu) | ((((h_tiles) - 1u) & 0x1FFFu) << 16))
#define GM_NATIVE_PA_SC_HIZ_BASE_EXT_MASK              0xFFu
/* GFX12 HiZ initial clear value: zmin = 0x0000 (low16), zmax = 0xFFFF (high16). */
#define GM_NATIVE_GFX12_HIZ_INITIAL_VALUE              0xFFFF0000u
#define GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_OFF             0u
#define GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_ENABLE          1u
#define GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_DISABLE         2u

/* WRITE_DATA (0x37) control word bitfields (verified against cp_pm4_table_data_gfx12.json) */
#define GM_NATIVE_WRITE_DATA_DST_SEL(s)                (((s) & 0xFu) << 8)
#define GM_NATIVE_WRITE_DATA_DST_MMREG                 0u
#define GM_NATIVE_WRITE_DATA_DST_TC_L2                 2u
#define GM_NATIVE_WRITE_DATA_DST_MEMORY                5u
#define GM_NATIVE_WRITE_DATA_WR_CONFIRM                (1u << 20)
#define GM_NATIVE_WRITE_DATA_ENGINE_SEL(e)             (((e) & 0x3u) << 30)
#define GM_NATIVE_WRITE_DATA_ENGINE_ME                 0u
#define GM_NATIVE_WRITE_DATA_ENGINE_PFP                1u

/* CB_COLOR0_INFO (0x028EC0) */
#define GM_NATIVE_CB_FMT_INVALID                       0u
#define GM_NATIVE_CB_FMT_8                             1u
#define GM_NATIVE_CB_FMT_16                            2u
#define GM_NATIVE_CB_FMT_8_8                           3u
#define GM_NATIVE_CB_FMT_32                            4u
#define GM_NATIVE_CB_FMT_16_16                         5u
#define GM_NATIVE_CB_FMT_10_11_11                      6u
#define GM_NATIVE_CB_FMT_11_11_10                      7u
#define GM_NATIVE_CB_FMT_10_10_10_2                    8u
#define GM_NATIVE_CB_FMT_2_10_10_10                    9u
#define GM_NATIVE_CB_FMT_8_8_8_8                       10u
#define GM_NATIVE_CB_FMT_32_32                         11u
#define GM_NATIVE_CB_FMT_16_16_16_16                   12u
#define GM_NATIVE_CB_FMT_32_32_32_32                   14u
#define GM_NATIVE_CB_FMT_5_9_9_9                       24u

#define GM_NATIVE_CB_NUM_UNORM                         0u
#define GM_NATIVE_CB_NUM_SNORM                         1u
#define GM_NATIVE_CB_NUM_UINT                          4u
#define GM_NATIVE_CB_NUM_SINT                          5u
#define GM_NATIVE_CB_NUM_SRGB                          6u
#define GM_NATIVE_CB_NUM_FLOAT                         7u

#define GM_NATIVE_CB_SWAP_STD                          0u
#define GM_NATIVE_CB_SWAP_ALT                          1u
#define GM_NATIVE_CB_SWAP_STD_REV                      2u
#define GM_NATIVE_CB_SWAP_ALT_REV                      3u

#define GM_NATIVE_CB_INFO_FORMAT(f)                    ((f) & 0x1Fu)
#define GM_NATIVE_CB_INFO_LINEAR_GENERAL               (1u << 7)
#define GM_NATIVE_CB_INFO_NUMBER_TYPE(n)               (((n) & 0x7u) << 8)
#define GM_NATIVE_CB_INFO_COMP_SWAP(s)                 (((s) & 0x3u) << 11)
#define GM_NATIVE_CB_INFO_BLEND_CLAMP                  (1u << 15)
#define GM_NATIVE_CB_INFO_BLEND_BYPASS                 (1u << 16)
#define GM_NATIVE_CB_INFO_SIMPLE_FLOAT                 (1u << 17)
/* GFX12 CB_COLOR0_INFO.ROUND_MODE[18] (Mesa ac_descriptors.c:1607-1617):
 *   0 = ROUND_BY_HALF (round-to-nearest for UNORM/SNORM/SRGB targets)
 *   1 = ROUND_TRUNCATE (truncate toward zero for FLOAT/UINT/SINT targets) */
#define GM_NATIVE_CB_INFO_ROUND_MODE                   (1u << 18)
#define GM_NATIVE_CB_INFO_ROUND_BY_HALF                0u
#define GM_NATIVE_CB_INFO_ROUND_TRUNCATE               GM_NATIVE_CB_INFO_ROUND_MODE

/* CB_COLOR0_FDCC_CONTROL (0x028C70) - aligned with Mesa 27 gfx12.json & ac_descriptors.c */
#define GM_NATIVE_CB_FDCC_MAX_UCOM_256B                (1u << 2) /* MAX_UNCOMPRESSED_BLOCK_SIZE(1) = 256B */
#define GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(b)             (((b) & 0x3u) << 5)
#define GM_NATIVE_CB_FDCC_MAX_COM_64B                  0u
#define GM_NATIVE_CB_FDCC_MAX_COM_128B                 1u
#define GM_NATIVE_CB_FDCC_MAX_COM_256B                 2u
#define GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS            (1u << 24)
#define GM_NATIVE_CB_FDCC_COMPRESSION_MODE(m)          (((m) & 0x3u) << 26)
#define GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD        (1u << 28)
#define GM_NATIVE_CB_FDCC_MAX_COMP_FRAGS(f)            (((f) & 0x3u) << 29)

/* CB_COLOR0_ATTRIB3 (0x028C7C) */
#define GM_NATIVE_CB_ATTRIB3_MIP0_DEPTH(d)             ((d) & 0x3FFFu)
#define GM_NATIVE_CB_ATTRIB3_SW_MODE(m)                (((m) & 0x7u) << 15)
#define GM_NATIVE_CB_ATTRIB3_MAX_MIP(m)                (((m) & 0x1Fu) << 19)
#define GM_NATIVE_CB_ATTRIB3_RSRC_TYPE(t)              (((t) & 0x3u) << 24)

/* CB_COLOR_CONTROL (0x028858) */
#define GM_NATIVE_CB_CC_MODE_DISABLE                   (0u << 4)
#define GM_NATIVE_CB_CC_MODE_NORMAL                    (1u << 4)
#define GM_NATIVE_CB_CC_ROP3_COPY                      (0xCCu << 16)

/* CB_BLEND0_CONTROL (0x028780 + 4*i) */
#define GM_NATIVE_BLEND_ZERO                           0u
#define GM_NATIVE_BLEND_ONE                            1u
#define GM_NATIVE_BLEND_SRC_COLOR                      2u
#define GM_NATIVE_BLEND_ONE_MINUS_SRC_COLOR            3u
#define GM_NATIVE_BLEND_SRC_ALPHA                      4u
#define GM_NATIVE_BLEND_ONE_MINUS_SRC_ALPHA            5u
#define GM_NATIVE_BLEND_DST_ALPHA                      6u
#define GM_NATIVE_BLEND_ONE_MINUS_DST_ALPHA            7u
#define GM_NATIVE_BLEND_DST_COLOR                      8u
#define GM_NATIVE_BLEND_ONE_MINUS_DST_COLOR            9u
#define GM_NATIVE_BLEND_SRC_ALPHA_SATURATE             10u
#define GM_NATIVE_BLEND_CONSTANT_COLOR                 11u
#define GM_NATIVE_BLEND_ONE_MINUS_CONSTANT_COLOR       12u
#define GM_NATIVE_BLEND_SRC1_COLOR                     13u
#define GM_NATIVE_BLEND_INV_SRC1_COLOR                 14u
#define GM_NATIVE_BLEND_SRC1_ALPHA                     15u
#define GM_NATIVE_BLEND_INV_SRC1_ALPHA                 16u
#define GM_NATIVE_BLEND_CONSTANT_ALPHA                 17u
#define GM_NATIVE_BLEND_ONE_MINUS_CONSTANT_ALPHA       18u

#define GM_NATIVE_BLEND_OP_ADD                         0u /* COMB_DST_PLUS_SRC */
#define GM_NATIVE_BLEND_OP_SUBTRACT                    1u /* COMB_SRC_MINUS_DST */
#define GM_NATIVE_BLEND_OP_MIN                         2u /* COMB_MIN_DST_SRC */
#define GM_NATIVE_BLEND_OP_MAX                         3u /* COMB_MAX_DST_SRC */
#define GM_NATIVE_BLEND_OP_REV_SUBTRACT                4u /* COMB_DST_MINUS_SRC */

#define GM_NATIVE_CB_BLEND_COLOR_SRC(f)                (((f) & 0x1Fu) << 0)
#define GM_NATIVE_CB_BLEND_COLOR_OP(o)                 (((o) & 0x7u) << 5)
#define GM_NATIVE_CB_BLEND_COLOR_DST(f)                (((f) & 0x1Fu) << 8)
#define GM_NATIVE_CB_BLEND_ALPHA_SRC(f)                (((f) & 0x1Fu) << 16)
#define GM_NATIVE_CB_BLEND_ALPHA_OP(o)                 (((o) & 0x7u) << 21)
#define GM_NATIVE_CB_BLEND_ALPHA_DST(f)                (((f) & 0x1Fu) << 24)
#define GM_NATIVE_CB_BLEND_SEPARATE_ALPHA              (1u << 29)
#define GM_NATIVE_CB_BLEND_ENABLE                      (1u << 30)
#define GM_NATIVE_CB_BLEND_DISABLE_ROP3                (1u << 31)

/* VGT_PRIMITIVE_TYPE (0x030908) & VGT_GS_OUT_PRIM_TYPE (0x030998) */
#define GM_NATIVE_PRIM_NONE                            0u
#define GM_NATIVE_PRIM_POINTLIST                       1u
#define GM_NATIVE_PRIM_LINELIST                        2u
#define GM_NATIVE_PRIM_LINESTRIP                       3u
#define GM_NATIVE_PRIM_TRILIST                         4u
#define GM_NATIVE_PRIM_TRIFAN                          5u
#define GM_NATIVE_PRIM_TRISTRIP                        6u
#define GM_NATIVE_PRIM_2D_RECTANGLE                    7u
#define GM_NATIVE_PRIM_PATCH                           9u

#define GM_NATIVE_OUTPRIM_POINTLIST                    0u
#define GM_NATIVE_OUTPRIM_LINESTRIP                    1u
#define GM_NATIVE_OUTPRIM_TRISTRIP                     2u

/* PA_SC_MODE_CNTL_0 (0x028A48), PA_SC_MODE_CNTL_1 (0x028A4C), PA_SC_BINNER_CNTL_0 (0x028C44) */
#define GM_NATIVE_PA_SC_MODE0_MSAA_EN                  (1u << 0)
#define GM_NATIVE_PA_SC_MODE0_VPORT_SCISSOR_EN         (1u << 1)
#define GM_NATIVE_PA_SC_MODE0_ALT_RBS_PER_TILE         (1u << 5)
#define GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST (1u << 2)
#define GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT \
    ((1u << 2) | (1u << 3) | (3u << 4) | (1u << 7) | (1u << 8) | \
     (1u << 17) | (1u << 25) | (1u << 26))
#define GM_NATIVE_PA_SC_BINNER_CNTL_0_DISABLED \
    (3u | (2u << 4) | (2u << 7) | (1u << 18) | (63u << 19) | (1u << 27) | (1u << 28))
#define GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ  (1u << 12)
#define GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_VALID (1u << 30)
#define GM_NATIVE_DB_RENDER_OVERRIDE2_CENTROID_MODE_1    (1u << 27)
#define GM_NATIVE_PA_SC_HISZ_CONTROL_MIN_ROUND         2u
#define GM_NATIVE_SX_MRT_BLEND_OPT_DISABLED            ((6u << 8) | (6u << 24))
#define GM_NATIVE_SX_MRT_BLEND_OPT_NO_OPT              (7u | (7u << 4) | (7u << 16) | (7u << 20))

/* VGT_INDEX_TYPE (0x03090C) */
#define GM_NATIVE_INDEX_TYPE_U16                       0u
#define GM_NATIVE_INDEX_TYPE_U32                       1u
#define GM_NATIVE_INDEX_TYPE_U8                        2u

/* VGT_DRAW_INITIATOR */
#define GM_NATIVE_DI_SRC_SEL_DMA                       0u
#define GM_NATIVE_DI_SRC_SEL_IMMEDIATE                 1u
#define GM_NATIVE_DI_SRC_SEL_AUTO_INDEX                2u

/* ---- Compile-time GFX12 register & bitfield invariants ---- */
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_028070_DB_DEPTH_CONTROL - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x01Cu,
                        "GFX12 DB_DEPTH_CONTROL offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_028810_PA_CL_CLIP_CNTL - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x204u,
                        "GFX12 PA_CL_CLIP_CNTL offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_02881C_PA_SU_SC_MODE_CNTL - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x207u,
                        "GFX12 PA_SU_SC_MODE_CNTL offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_028858_CB_COLOR_CONTROL - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x216u,
                        "GFX12 CB_COLOR_CONTROL offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_028C60_CB_COLOR0_BASE - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x318u,
                        "GFX12 CB_COLOR0_BASE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_028EC0_CB_COLOR0_INFO - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x3B0u,
                        "GFX12 CB_COLOR0_INFO offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2) == 0x1BAu,
                        "GFX12 SPI_TMPRING_SIZE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_031118_SPI_ATTRIBUTE_RING_BASE - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x446u,
                        "GFX12 SPI_ATTRIBUTE_RING_BASE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_0309A0_GE_POS_RING_BASE - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x268u,
                        "GFX12 GE_POS_RING_BASE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x242u,
                        "GFX12 VGT_PRIMITIVE_TYPE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_03090C_VGT_INDEX_TYPE - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2) == 0x243u,
                        "GFX12 VGT_INDEX_TYPE offset");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_PA_SC_MODE0_MSAA_EN == (1u << 0),
                        "Mesa 27 PA_SC_MODE_CNTL_0.MSAA_ENABLE bit");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_CB_FDCC_MAX_UCOM_256B == (1u << 2),
                        "Mesa 27 CB_COLOR0_FDCC_CONTROL.MAX_UNCOMPRESSED_BLOCK_SIZE bit");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(3u) == (3u << 5),
                        "Mesa 27 CB_COLOR0_FDCC_CONTROL.MAX_COMPRESSED_BLOCK_SIZE bits");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS == (1u << 24),
                        "Mesa 27 CB_COLOR0_FDCC_CONTROL.FRAGMENT_COMPRESS_DISABLE bit");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_CB_FDCC_COMPRESSION_MODE(3u) == (3u << 26),
                        "Mesa 27 CB_COLOR0_FDCC_CONTROL.COMPRESSION_MODE bits");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD == (1u << 28),
                        "Mesa 27 CB_COLOR0_FDCC_CONTROL.ENABLE_MAX_COMP_FRAG_OVERRIDE bit");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_CB_FDCC_MAX_COMP_FRAGS(3u) == (3u << 29),
                        "Mesa 27 CB_COLOR0_FDCC_CONTROL.MAX_COMP_FRAGS bits");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS == 0xB8u &&
                        GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS == 0xBAu &&
                        GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS == 0xBEu &&
                        GM_NATIVE_PM4_RESET_FILTER_CAM == (1u << 2),
                        "Mesa 27 GFX12 SET_*_REG_PAIRS opcodes and RESET_FILTER_CAM");

/* ---- Inline register & packet helpers ---- */

static inline uint32_t gm_native_pm4_pkt3_gfx(uint32_t opcode, uint32_t count_minus1) {
    return (GM_NATIVE_PM4_TYPE3 << 30) |
           ((count_minus1 & 0x3FFFu) << 16) |
           ((opcode & 0xFFu) << 8);
}

/* GFX12 SET_*_REG_PAIRS header (always sets RESET_FILTER_CAM per Mesa 27 ac_pm4.c:253-281). */
static inline uint32_t gm_native_pm4_pkt3_pairs(uint32_t opcode, uint32_t count_minus1) {
    return gm_native_pm4_pkt3_gfx(opcode, count_minus1) | GM_NATIVE_PM4_RESET_FILTER_CAM;
}

static inline bool gm_native_pm4_op_is_gfx12_pairs(uint32_t opcode) {
    return opcode == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS ||
           opcode == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS ||
           opcode == GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS;
}

/* GFX11-only PACKED opcodes (0xB9, 0xBB, 0xBD) are FORBIDDEN on GFX12 silicon. */
static inline bool gm_native_pm4_op_is_forbidden_gfx11_packed(uint32_t opcode) {
    return opcode == 0xB9u || opcode == 0xBBu || opcode == 0xBDu;
}

/* Runtime kill-switches (default enabled). */
static inline bool gm_native_pm4_pairs_enabled(void) {
    const char *env = getenv("GARNET_NATIVE_PM4_PAIRS");
    return !(env && env[0] == '0' && env[1] == '\0');
}

static inline bool gm_native_pm4_shadow_enabled(void) {
    const char *env = getenv("GARNET_NATIVE_PM4_SHADOW");
    return !(env && env[0] == '0' && env[1] == '\0');
}

static inline bool gm_native_hiz_enabled(void) {
    const char *env = getenv("GARNET_NATIVE_HIZ");
    return !(env && env[0] == '0' && env[1] == '\0');
}

/*
 * GARNET_FDCC_MODE override:
 *   -1 (unset / default / "mesa27"): Mesa 27 exact encoding (COMPRESSION_MODE=0)
 *    0 ("0" / "off" / "disable"):    force FRAGMENT_COMPRESS_DISABLE (kill-switch)
 *    1 ("1" / "legacy"):             legacy COMPRESSION_MODE=1 triage fallback
 *    2 ("2" / "mode2"):              COMPRESSION_MODE=2 triage mode
 */
static inline int gm_native_fdcc_mode_override(void) {
    const char *env = getenv("GARNET_FDCC_MODE");
    if (!env || env[0] == '\0')
        return -1;
    if (strcmp(env, "0") == 0 || strcmp(env, "off") == 0 || strcmp(env, "disable") == 0)
        return 0;
    if (strcmp(env, "1") == 0 || strcmp(env, "legacy") == 0)
        return 1;
    if (strcmp(env, "2") == 0 || strcmp(env, "mode2") == 0)
        return 2;
    return -1;
}

static inline bool gm_native_gfx12_is_ctx_reg(uint32_t byte_addr) {
    return byte_addr >= GM_NATIVE_GFX12_CONTEXT_REG_BASE &&
           byte_addr < GM_NATIVE_GFX12_CONTEXT_REG_END &&
           (byte_addr & 3u) == 0u;
}

static inline bool gm_native_gfx12_is_sh_reg(uint32_t byte_addr) {
    return byte_addr >= GM_NATIVE_GFX12_SH_REG_BASE &&
           byte_addr < GM_NATIVE_GFX12_SH_REG_END &&
           (byte_addr & 3u) == 0u;
}

static inline bool gm_native_gfx12_is_ucfg_reg(uint32_t byte_addr) {
    return byte_addr >= GM_NATIVE_GFX12_UCONFIG_REG_BASE &&
           byte_addr < GM_NATIVE_GFX12_UCONFIG_REG_END &&
           (byte_addr & 3u) == 0u;
}

static inline uint32_t gm_native_gfx12_ctx_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_NATIVE_GFX12_CONTEXT_REG_BASE) >> 2;
}

static inline uint32_t gm_native_gfx12_ucfg_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_NATIVE_GFX12_UCONFIG_REG_BASE) >> 2;
}

static inline uint32_t gm_native_f32_to_u32(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static inline uint32_t gm_native_align_up_u32(uint32_t v, uint32_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

/* ---- Runtime SKU-derived Attribute, Position, and Primitive Ring Sizing ---- */

#define GM_NATIVE_GFX12_ATTR_RING_MAX_TOTAL_BYTES   (16u * 1024u * 1024u)
#define GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES       (64u * 1024u)
#define GM_NATIVE_GFX12_POS_RING_EXPORTS            16384u
#define GM_NATIVE_GFX12_PRIM_RING_EXPORTS           16368u

typedef struct gm_native_gfx12_ge_ring_layout {
    uint32_t num_se;
    uint32_t max_se;
    uint32_t attribute_ring_size_per_se; /* 64 KiB (and 32B) aligned */
    uint32_t attribute_ring_total_bytes; /* max_se * attribute_ring_size_per_se <= 16 MiB */
    uint32_t pos_ring_size_per_se;       /* 32B aligned */
    uint32_t pos_ring_offset;            /* 64 KiB aligned */
    uint32_t pos_ring_total_bytes;       /* 64 KiB aligned */
    uint32_t prim_ring_size_per_se;      /* 32B aligned */
    uint32_t prim_ring_offset;           /* 64 KiB aligned */
    uint32_t prim_ring_total_bytes;      /* 64 KiB aligned */
    uint32_t total_ring_bytes;           /* Combined BO allocation size */
    bool     valid;
} gm_native_gfx12_ge_ring_layout_t;

/*
 * Derive GFX12 Attribute, Position, and Primitive ring geometry dynamically from
 * runtime SKU profile (matches Mesa ac_gpu_info.c GFX12 sizing rules).
 */
static inline bool gm_native_gfx_derive_ge_rings(const gm_native_gpu_profile_t *prof,
                                                 gm_native_gfx12_ge_ring_layout_t *out) {
    if (!prof || !out || !prof->is_gfx12 || prof->num_se == 0u || prof->max_se == 0u)
        return false;

    memset(out, 0, sizeof(*out));
    const uint32_t max_se = prof->max_se;
    if (max_se > 16u)
        return false;

    /* GFX12 discrete GPUs (MALL-backed): 1400 KiB per SE rounded up to 64 KiB = 1408 KiB. */
    uint32_t attr_per_se = gm_native_align_up_u32(1400u * 1024u, GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES);
    /* Clamp per-SE size so total never exceeds hardware 16 MiB limit. */
    if ((uint64_t)attr_per_se * (uint64_t)max_se > GM_NATIVE_GFX12_ATTR_RING_MAX_TOTAL_BYTES) {
        attr_per_se = (GM_NATIVE_GFX12_ATTR_RING_MAX_TOTAL_BYTES / max_se) &
                      ~(GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES - 1u);
    }
    if (attr_per_se == 0u || (attr_per_se & 31u) != 0u)
        return false;

    const uint32_t pos_per_se = gm_native_align_up_u32(GM_NATIVE_GFX12_POS_RING_EXPORTS * 16u, 32u);
    const uint32_t prim_per_se = gm_native_align_up_u32(GM_NATIVE_GFX12_PRIM_RING_EXPORTS * 4u, 32u);
    const uint32_t max_se_sq = max_se * max_se;

    const uint32_t attr_total = attr_per_se * max_se;
    const uint32_t pos_total = gm_native_align_up_u32(pos_per_se * max_se_sq, GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES);
    const uint32_t prim_total = gm_native_align_up_u32(prim_per_se * max_se_sq, GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES);

    out->num_se = prof->num_se;
    out->max_se = max_se;
    out->attribute_ring_size_per_se = attr_per_se;
    out->attribute_ring_total_bytes = attr_total;
    out->pos_ring_size_per_se = pos_per_se;
    out->pos_ring_offset = attr_total;
    out->pos_ring_total_bytes = pos_total;
    out->prim_ring_size_per_se = prim_per_se;
    out->prim_ring_offset = attr_total + pos_total;
    out->prim_ring_total_bytes = prim_total;
    out->total_ring_bytes = attr_total + pos_total + prim_total;
    out->valid = true;
    return true;
}

/* ---- GFX12 Hardware Workaround Policy ---- */

typedef enum gm_native_gfx12_hiz_wa_mode {
    GM_NATIVE_GFX12_HIZ_WA_DISABLED = 0,
    GM_NATIVE_GFX12_HIZ_WA_PARTIAL  = 1, /* UPDATE_DB_SUMMARIZER_TIMEOUT + BOP after draws */
    GM_NATIVE_GFX12_HIZ_WA_FULL     = 2, /* Conservatively disable HiZ on Z+S conflict */
    GM_NATIVE_GFX12_HIZ_WA_FULL_REZ = 3, /* Default: FULL + force EARLY_Z_THEN_RE_Z + COND_EXEC */
} gm_native_gfx12_hiz_wa_mode_t;

typedef struct gm_native_gfx12_wa_config {
    gm_native_gfx12_hiz_wa_mode_t hiz_wa;
    bool                          has_vrs_export_bug;  /* True on all GFX12 silicon */
    bool                          is_chip_rev_0;       /* True on GFX12 A0 (disables HiZ per Mesa 27) */
    uint32_t                      pfp_fw_version;      /* >= 2680 supports UPDATE_DB_SUMMARIZER_TIMEOUT */
} gm_native_gfx12_wa_config_t;

static inline gm_native_gfx12_wa_config_t gm_native_gfx12_default_wa_config(uint32_t pfp_fw_version) {
    gm_native_gfx12_wa_config_t cfg;
    cfg.hiz_wa = GM_NATIVE_GFX12_HIZ_WA_FULL_REZ;
    cfg.has_vrs_export_bug = true;
    cfg.is_chip_rev_0 = false;
    cfg.pfp_fw_version = pfp_fw_version;
    return cfg;
}

/* ---- Chained INDIRECT_BUFFER Stream (TDR-safe draw/work splitting) ---- */

#define GM_NATIVE_GFX_MAX_IB_CHUNKS      32u
#define GM_NATIVE_GFX_IB_CHAIN_DWORDS    4u
#define GM_NATIVE_GFX_DEFAULT_MAX_DRAWS_PER_IB 512u

typedef struct gm_native_gfx_ib_chunk {
    uint32_t *buf;
    uint64_t  gpu_va;
    uint32_t  cap_dw;
    uint32_t  len_dw;
    uint32_t  draws_emitted;
    bool      chained_to_next;
} gm_native_gfx_ib_chunk_t;

typedef struct gm_native_gfx_ib_chain {
    gm_native_gfx_ib_chunk_t chunks[GM_NATIVE_GFX_MAX_IB_CHUNKS];
    uint32_t                 chunk_count;
    uint32_t                 active_chunk;
    uint32_t                 max_draws_per_ib; /* 0 => unlimited draws per chunk */
    bool                     overflowed;
    uint32_t                 total_draws_emitted;
    uint32_t                 ib_splits;
    uint32_t                 l0_barriers_emitted;
    uint32_t                 indirect_barriers_emitted;
    uint32_t                 host_barriers_emitted;
    uint32_t                 wa_bop_events_emitted;
} gm_native_gfx_ib_chain_t;

static inline void gm_native_gfx_ib_chain_init(gm_native_gfx_ib_chain_t *chain,
                                               uint32_t max_draws_per_ib) {
    if (!chain)
        return;
    memset(chain, 0, sizeof(*chain));
    chain->max_draws_per_ib = max_draws_per_ib;
}

static inline bool gm_native_gfx_ib_chain_add_chunk(gm_native_gfx_ib_chain_t *chain,
                                                    uint32_t *buf,
                                                    uint64_t gpu_va,
                                                    uint32_t cap_dw) {
    if (!chain || !buf || cap_dw <= GM_NATIVE_GFX_IB_CHAIN_DWORDS + 8u)
        return false;
    if (!gm_native_va_is_canonical_48(gpu_va) || (gpu_va & 3ull) != 0ull)
        return false;
    if (chain->chunk_count >= GM_NATIVE_GFX_MAX_IB_CHUNKS)
        return false;

    gm_native_gfx_ib_chunk_t *c = &chain->chunks[chain->chunk_count++];
    memset(c, 0, sizeof(*c));
    c->buf = buf;
    c->gpu_va = gpu_va;
    c->cap_dw = cap_dw;
    return true;
}

static inline gm_native_gfx_ib_chunk_t *gm_native_gfx_ib_active(gm_native_gfx_ib_chain_t *chain) {
    if (!chain || chain->chunk_count == 0u || chain->active_chunk >= chain->chunk_count)
        return NULL;
    return &chain->chunks[chain->active_chunk];
}

/*
 * Advance to the next IB chunk and patch the current chunk's tail with a
 * PKT3_INDIRECT_BUFFER chain packet pointing to the new chunk.
 * Note: the final IB_SIZE of the chained target chunk is patched in finalize().
 */
static inline bool gm_native_gfx_ib_split_to_next(gm_native_gfx_ib_chain_t *chain) {
    if (!chain || chain->overflowed || chain->chunk_count == 0u)
        return false;
    if (chain->active_chunk + 1u >= chain->chunk_count) {
        chain->overflowed = true;
        return false;
    }

    gm_native_gfx_ib_chunk_t *cur = &chain->chunks[chain->active_chunk];
    gm_native_gfx_ib_chunk_t *nxt = &chain->chunks[chain->active_chunk + 1u];

    if (cur->len_dw + GM_NATIVE_GFX_IB_CHAIN_DWORDS > cur->cap_dw) {
        chain->overflowed = true;
        return false;
    }

    /* Emit placeholder INDIRECT_BUFFER chain packet; finalize() fills exact next len_dw. */
    cur->buf[cur->len_dw++] = gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_INDIRECT_BUFFER, 2u);
    cur->buf[cur->len_dw++] = (uint32_t)(nxt->gpu_va & 0xFFFFFFFFu);
    cur->buf[cur->len_dw++] = (uint32_t)(nxt->gpu_va >> 32);
    cur->buf[cur->len_dw++] = GM_NATIVE_IB_CNTL_CHAIN | GM_NATIVE_IB_CNTL_VALID;
    cur->chained_to_next = true;

    chain->active_chunk++;
    chain->ib_splits++;
    return true;
}

/* Reserve `need_dw` contiguous dwords in the active chunk, splitting cleanly if needed. */
static inline bool gm_native_gfx_ib_reserve(gm_native_gfx_ib_chain_t *chain, uint32_t need_dw) {
    if (!chain || chain->overflowed || chain->chunk_count == 0u)
        return false;

    gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(chain);
    if (!cur)
        return false;

    /* Always reserve 4 dwords at the tail for an INDIRECT_BUFFER chain packet. */
    const uint32_t usable_cap = (cur->cap_dw > GM_NATIVE_GFX_IB_CHAIN_DWORDS)
                                    ? (cur->cap_dw - GM_NATIVE_GFX_IB_CHAIN_DWORDS)
                                    : 0u;
    if (cur->len_dw + need_dw <= usable_cap)
        return true;

    if (!gm_native_gfx_ib_split_to_next(chain))
        return false;

    cur = gm_native_gfx_ib_active(chain);
    if (!cur)
        return false;
    const uint32_t next_usable = (cur->cap_dw > GM_NATIVE_GFX_IB_CHAIN_DWORDS)
                                     ? (cur->cap_dw - GM_NATIVE_GFX_IB_CHAIN_DWORDS)
                                     : 0u;
    if (cur->len_dw + need_dw > next_usable) {
        chain->overflowed = true;
        return false;
    }
    return true;
}

static inline bool gm_native_gfx_ib_emit_dw(gm_native_gfx_ib_chain_t *chain, uint32_t w) {
    gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(chain);
    if (!cur || chain->overflowed || cur->len_dw >= cur->cap_dw) {
        if (chain)
            chain->overflowed = true;
        return false;
    }
    cur->buf[cur->len_dw++] = w;
    return true;
}

/* Split before emitting a draw if the active chunk has hit its per-IB draw cap. */
static inline bool gm_native_gfx_ib_maybe_split_for_draw(gm_native_gfx_ib_chain_t *chain) {
    if (!chain || chain->overflowed)
        return false;
    if (chain->max_draws_per_ib == 0u)
        return true;
    gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(chain);
    if (!cur)
        return false;
    if (cur->draws_emitted >= chain->max_draws_per_ib)
        return gm_native_gfx_ib_split_to_next(chain);
    return true;
}

/* ---- Low-level Graphics PM4 Packet Builders ---- */

static inline bool gm_native_gfx_emit_set_ctx_reg_seq(gm_native_gfx_ib_chain_t *chain,
                                                      uint32_t reg_byte_addr,
                                                      const uint32_t *values,
                                                      uint32_t count) {
    if (!chain || !values || count == 0u || count > 256u)
        return false;
    if (!gm_native_gfx12_is_ctx_reg(reg_byte_addr) ||
        !gm_native_gfx12_is_ctx_reg(reg_byte_addr + (count - 1u) * 4u)) {
        return false;
    }
    if (!gm_native_gfx_ib_reserve(chain, count + 2u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_CONTEXT_REG, count));
    gm_native_gfx_ib_emit_dw(chain, gm_native_gfx12_ctx_reg_off(reg_byte_addr));
    for (uint32_t i = 0u; i < count; ++i)
        gm_native_gfx_ib_emit_dw(chain, values[i]);
    return !chain->overflowed;
}

static inline bool gm_native_gfx_emit_set_ctx_reg(gm_native_gfx_ib_chain_t *chain,
                                                  uint32_t reg_byte_addr,
                                                  uint32_t value) {
    return gm_native_gfx_emit_set_ctx_reg_seq(chain, reg_byte_addr, &value, 1u);
}

static inline bool gm_native_gfx_emit_set_sh_reg_seq(gm_native_gfx_ib_chain_t *chain,
                                                     uint32_t reg_byte_addr,
                                                     const uint32_t *values,
                                                     uint32_t count) {
    if (!chain || !values || count == 0u || count > 256u)
        return false;
    if (!gm_native_gfx12_is_sh_reg(reg_byte_addr) ||
        !gm_native_gfx12_is_sh_reg(reg_byte_addr + (count - 1u) * 4u)) {
        return false;
    }
    if (!gm_native_gfx_ib_reserve(chain, count + 2u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_SH_REG, count));
    gm_native_gfx_ib_emit_dw(chain, gm_native_gfx12_sh_reg_off(reg_byte_addr));
    for (uint32_t i = 0u; i < count; ++i)
        gm_native_gfx_ib_emit_dw(chain, values[i]);
    return !chain->overflowed;
}

static inline bool gm_native_gfx_emit_set_sh_reg(gm_native_gfx_ib_chain_t *chain,
                                                 uint32_t reg_byte_addr,
                                                 uint32_t value) {
    return gm_native_gfx_emit_set_sh_reg_seq(chain, reg_byte_addr, &value, 1u);
}

static inline bool gm_native_gfx_emit_set_ucfg_reg_seq(gm_native_gfx_ib_chain_t *chain,
                                                       uint32_t reg_byte_addr,
                                                       const uint32_t *values,
                                                       uint32_t count) {
    if (!chain || !values || count == 0u || count > 256u)
        return false;
    if (!gm_native_gfx12_is_ucfg_reg(reg_byte_addr) ||
        !gm_native_gfx12_is_ucfg_reg(reg_byte_addr + (count - 1u) * 4u)) {
        return false;
    }
    if (!gm_native_gfx_ib_reserve(chain, count + 2u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_UCONFIG_REG, count));
    gm_native_gfx_ib_emit_dw(chain, gm_native_gfx12_ucfg_reg_off(reg_byte_addr));
    for (uint32_t i = 0u; i < count; ++i)
        gm_native_gfx_ib_emit_dw(chain, values[i]);
    return !chain->overflowed;
}

static inline bool gm_native_gfx_emit_set_ucfg_reg(gm_native_gfx_ib_chain_t *chain,
                                                   uint32_t reg_byte_addr,
                                                   uint32_t value) {
    return gm_native_gfx_emit_set_ucfg_reg_seq(chain, reg_byte_addr, &value, 1u);
}

static inline bool gm_native_gfx_emit_set_ucfg_reg_idx(gm_native_gfx_ib_chain_t *chain,
                                                       uint32_t reg_byte_addr,
                                                       uint32_t idx,
                                                       uint32_t value) {
    if (!chain || idx == 0u || idx > 15u || !gm_native_gfx12_is_ucfg_reg(reg_byte_addr))
        return false;
    if (!gm_native_gfx_ib_reserve(chain, 3u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX, 1u));
    gm_native_gfx_ib_emit_dw(chain, gm_native_gfx12_ucfg_reg_off(reg_byte_addr) | (idx << 28));
    gm_native_gfx_ib_emit_dw(chain, value);
    return !chain->overflowed;
}

/* ---- GFX12 Paired Register Packet Compression (0xB8 / 0xBA / 0xBE + RESET_FILTER_CAM) ---- */

typedef struct gm_native_reg_pair {
    uint32_t reg_byte_addr;
    uint32_t value;
} gm_native_reg_pair_t;

static inline bool gm_native_gfx_emit_reg_pairs_internal(gm_native_gfx_ib_chain_t *chain,
                                                         uint32_t opcode,
                                                         uint32_t base_addr,
                                                         bool (*is_valid_reg)(uint32_t),
                                                         const gm_native_reg_pair_t *pairs,
                                                         uint32_t count) {
    if (!chain || !pairs || count == 0u || !gm_native_pm4_op_is_gfx12_pairs(opcode) ||
        gm_native_pm4_op_is_forbidden_gfx11_packed(opcode)) {
        return false;
    }
    /* Validate register space and Mesa 27 rule: consecutive offsets must not be equal. */
    for (uint32_t i = 0u; i < count; ++i) {
        if (!is_valid_reg(pairs[i].reg_byte_addr))
            return false;
        if (i > 0u && pairs[i].reg_byte_addr == pairs[i - 1u].reg_byte_addr)
            return false;
    }
    /* Chunk at 8192 pairs so (2 * n - 1) fits in the 14-bit PM4 count field. */
    uint32_t pos = 0u;
    while (pos < count) {
        const uint32_t chunk_n = (count - pos > 8192u) ? 8192u : (count - pos);
        const uint32_t payload_dw = chunk_n * 2u;
        if (!gm_native_gfx_ib_reserve(chain, payload_dw + 1u))
            return false;
        gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_pairs(opcode, payload_dw - 1u));
        for (uint32_t k = 0u; k < chunk_n; ++k) {
            const uint32_t reg_off = (pairs[pos + k].reg_byte_addr - base_addr) >> 2;
            gm_native_gfx_ib_emit_dw(chain, reg_off);
            gm_native_gfx_ib_emit_dw(chain, pairs[pos + k].value);
        }
        pos += chunk_n;
    }
    return !chain->overflowed;
}

static inline bool gm_native_gfx_emit_set_ctx_reg_pairs(gm_native_gfx_ib_chain_t *chain,
                                                        const gm_native_reg_pair_t *pairs,
                                                        uint32_t count) {
    return gm_native_gfx_emit_reg_pairs_internal(
        chain, GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS, GM_NATIVE_GFX12_CONTEXT_REG_BASE,
        gm_native_gfx12_is_ctx_reg, pairs, count);
}

static inline bool gm_native_gfx_emit_set_sh_reg_pairs(gm_native_gfx_ib_chain_t *chain,
                                                       const gm_native_reg_pair_t *pairs,
                                                       uint32_t count) {
    return gm_native_gfx_emit_reg_pairs_internal(
        chain, GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS, GM_NATIVE_GFX12_SH_REG_BASE,
        gm_native_gfx12_is_sh_reg, pairs, count);
}

static inline bool gm_native_gfx_emit_set_ucfg_reg_pairs(gm_native_gfx_ib_chain_t *chain,
                                                         const gm_native_reg_pair_t *pairs,
                                                         uint32_t count) {
    return gm_native_gfx_emit_reg_pairs_internal(
        chain, GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS, GM_NATIVE_GFX12_UCONFIG_REG_BASE,
        gm_native_gfx12_is_ucfg_reg, pairs, count);
}

/*
 * Shared optimal PM4 register-batch encoder into a raw dword buffer (used by both
 * the encoder batch flusher and pre-baked PSO PM4 chunk construction):
 * - Deduplicates repeated addresses within the batch (last write wins, in-place).
 * - When use_pairs==true:
 *   - Contiguous runs of length >= 2 emit SET_*_REG (cost: run + 2 dw).
 *   - Remaining isolated (length 1) regs merge into a single GFX12 SET_*_REG_PAIRS
 *     (0xB8 / 0xBA / 0xBE) with RESET_FILTER_CAM set (cost: 1 + 2*k dw, saving k-1 dw).
 * - When use_pairs==false (GARNET_NATIVE_PM4_PAIRS=0):
 *   - Standard SET_*_REG packets only (zero 0xB8/0xBA/0xBE opcodes).
 * Never emits forbidden GFX11 PACKED opcodes (0xB9/0xBB/0xBD).
 */
typedef struct gm_native_pm4_batch_stats {
    uint32_t dwords_written;
    uint32_t pairs_pkts;
    uint32_t pairs_regs;
    uint32_t dwords_saved_vs_unpaired;
} gm_native_pm4_batch_stats_t;

static inline bool gm_native_pm4_encode_reg_batch(uint32_t *dst,
                                                  uint32_t dst_cap,
                                                  uint32_t set_opcode,
                                                  uint32_t pairs_opcode,
                                                  uint32_t base_addr,
                                                  bool (*is_valid_reg)(uint32_t),
                                                  const gm_native_reg_pair_t *in_pairs,
                                                  uint32_t in_count,
                                                  bool use_pairs,
                                                  gm_native_pm4_batch_stats_t *out_stats) {
    if (out_stats)
        memset(out_stats, 0, sizeof(*out_stats));
    if (!in_pairs || in_count == 0u)
        return true;
    if (!dst || !gm_native_pm4_op_is_gfx12_pairs(pairs_opcode))
        return false;

    /* Deduplicate in-place order (last write wins) into small stack buffer if possible. */
    enum { kStackCap = 128u };
    gm_native_reg_pair_t stack_dedup[kStackCap];
    gm_native_reg_pair_t stack_iso[kStackCap];
    gm_native_reg_pair_t *dedup = stack_dedup;
    gm_native_reg_pair_t *iso = stack_iso;
    if (in_count > kStackCap)
        return false;

    uint32_t dedup_count = 0u;
    for (uint32_t i = 0u; i < in_count; ++i) {
        const uint32_t addr = in_pairs[i].reg_byte_addr;
        if (!is_valid_reg(addr))
            return false;
        bool replaced = false;
        for (uint32_t j = 0u; j < dedup_count; ++j) {
            if (dedup[j].reg_byte_addr == addr) {
                dedup[j].value = in_pairs[i].value;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            dedup[dedup_count++] = in_pairs[i];
        }
    }

    uint32_t out_dw = 0u;
    uint32_t iso_count = 0u;
    uint32_t pairs_pkts = 0u;
    uint32_t pairs_regs = 0u;
    uint32_t saved_dw = 0u;

    uint32_t i = 0u;
    while (i < dedup_count) {
        uint32_t j = i + 1u;
        while (j < dedup_count &&
               dedup[j].reg_byte_addr == dedup[j - 1u].reg_byte_addr + 4u) {
            ++j;
        }
        const uint32_t run = j - i;
        if (use_pairs && run == 1u) {
            iso[iso_count++] = dedup[i];
        } else {
            if (out_dw + run + 2u > dst_cap)
                return false;
            dst[out_dw++] = gm_native_pm4_pkt3_gfx(set_opcode, run);
            dst[out_dw++] = (dedup[i].reg_byte_addr - base_addr) >> 2;
            for (uint32_t k = 0u; k < run; ++k)
                dst[out_dw++] = dedup[i + k].value;
        }
        i = j;
    }

    if (use_pairs && iso_count > 0u) {
        if (iso_count == 1u) {
            if (out_dw + 3u > dst_cap)
                return false;
            dst[out_dw++] = gm_native_pm4_pkt3_gfx(set_opcode, 1u);
            dst[out_dw++] = (iso[0].reg_byte_addr - base_addr) >> 2;
            dst[out_dw++] = iso[0].value;
        } else {
            /* Guard against any consecutive equal offsets (impossible post-dedup, asserted defensively). */
            for (uint32_t k = 1u; k < iso_count; ++k) {
                if (iso[k].reg_byte_addr == iso[k - 1u].reg_byte_addr)
                    return false;
            }
            const uint32_t payload_dw = iso_count * 2u;
            if (out_dw + payload_dw + 1u > dst_cap)
                return false;
            dst[out_dw++] = gm_native_pm4_pkt3_pairs(pairs_opcode, payload_dw - 1u);
            for (uint32_t k = 0u; k < iso_count; ++k) {
                dst[out_dw++] = (iso[k].reg_byte_addr - base_addr) >> 2;
                dst[out_dw++] = iso[k].value;
            }
            pairs_pkts = 1u;
            pairs_regs = iso_count;
            saved_dw = iso_count - 1u; /* 3*k vs 1+2*k */
        }
    }

    if (out_stats) {
        out_stats->dwords_written = out_dw;
        out_stats->pairs_pkts = pairs_pkts;
        out_stats->pairs_regs = pairs_regs;
        out_stats->dwords_saved_vs_unpaired = saved_dw;
    }
    return true;
}

static inline bool gm_native_gfx_emit_event_write(gm_native_gfx_ib_chain_t *chain,
                                                  uint32_t event_type,
                                                  uint32_t event_index) {
    if (!chain || !gm_native_gfx_ib_reserve(chain, 2u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_EVENT_WORD(event_type, event_index));
    return !chain->overflowed;
}

/*
 * GFX12 PKT3_COND_EXEC (0x22) - matches Mesa 27 ac_emit_cp_cond_exec:
 * If *(uint32_t *)cond_va != 0, execute the next `exec_count_dw` dwords; otherwise skip them.
 * Reserves (5 + exec_count_dw) together so packet + guarded body never split across IB chunks.
 */
static inline bool gm_native_gfx_emit_cond_exec(gm_native_gfx_ib_chain_t *chain,
                                                uint64_t cond_va,
                                                uint32_t exec_count_dw) {
    if (!chain || cond_va == 0ull || !gm_native_va_is_canonical_48(cond_va) ||
        (cond_va & 3ull) != 0ull || exec_count_dw > 0x3FFFu) {
        return false;
    }
    if (!gm_native_gfx_ib_reserve(chain, 5u + exec_count_dw))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_COND_EXEC, 3u));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(cond_va & 0xFFFFFFFCull));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(cond_va >> 32));
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, exec_count_dw & 0x3FFFu);
    return !chain->overflowed;
}

/*
 * GFX12 PKT3_WRITE_DATA (0x37) - matches Mesa 27 ac_emit_cp_write_data_imm:
 * Writes a single 32-bit value to 4-byte-aligned GPU memory with WR_CONFIRM.
 */
static inline bool gm_native_gfx_emit_write_data_u32(gm_native_gfx_ib_chain_t *chain,
                                                     uint32_t engine_sel,
                                                     uint64_t dst_va,
                                                     uint32_t value) {
    if (!chain || dst_va == 0ull || !gm_native_va_is_canonical_48(dst_va) ||
        (dst_va & 3ull) != 0ull || engine_sel > 1u) {
        return false;
    }
    if (!gm_native_gfx_ib_reserve(chain, 5u))
        return false;
    const uint32_t ctrl = GM_NATIVE_WRITE_DATA_DST_SEL(GM_NATIVE_WRITE_DATA_DST_MEMORY) |
                          GM_NATIVE_WRITE_DATA_WR_CONFIRM |
                          GM_NATIVE_WRITE_DATA_ENGINE_SEL(engine_sel);
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_WRITE_DATA, 3u));
    gm_native_gfx_ib_emit_dw(chain, ctrl);
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_va & 0xFFFFFFFCull));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_va >> 32));
    gm_native_gfx_ib_emit_dw(chain, value);
    return !chain->overflowed;
}

/* Emit GFX12 RELEASE_MEM BOTTOM_OF_PIPE_TS (no write) for HiZ partial WA / VRS export bug WA. */
static inline bool gm_native_gfx_emit_wa_bop_ts(gm_native_gfx_ib_chain_t *chain) {
    if (!chain || !gm_native_gfx_ib_reserve(chain, 8u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS, 5u));
    gm_native_gfx_ib_emit_dw(chain, 0u); /* DST_SEL=0, INT_SEL=0, DATA_SEL=0 */
    gm_native_gfx_ib_emit_dw(chain, 0u); /* ADDRESS_LO */
    gm_native_gfx_ib_emit_dw(chain, 0u); /* ADDRESS_HI */
    gm_native_gfx_ib_emit_dw(chain, 0u); /* DATA_LO */
    gm_native_gfx_ib_emit_dw(chain, 0u); /* DATA_HI */
    gm_native_gfx_ib_emit_dw(chain, 0u); /* INT_CTXID */
    chain->wa_bop_events_emitted++;
    return !chain->overflowed;
}

/* Emit GFX12 PKT3_EVENT_WRITE PIXEL_PIPE_STAT_DUMP (EVENT_INDEX=1) writing per-RB
 * 64-bit Z-pass counters to an 8-byte-aligned canonical 48-bit GPU VA. Caller passes
 * `base_va` for begin and `base_va + 8` for end (16B per RB matching STRIDE(2)). */
static inline bool gm_native_gfx_emit_zpass_done(gm_native_gfx_ib_chain_t *chain,
                                                 uint64_t dst_va) {
    if (!chain || dst_va == 0ull || (dst_va & 7ull) != 0ull ||
        !gm_native_va_is_canonical_48(dst_va)) {
        return false;
    }
    if (!gm_native_gfx_ib_reserve(chain, 4u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_EVENT_WRITE, 2u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_PIXEL_PIPE_STAT_DUMP, 1u));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_va & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_va >> 32));
    return !chain->overflowed;
}

/* Emit GFX12 RELEASE_MEM BOTTOM_OF_PIPE_TS (64-bit GPU clock) for render timestamp counters.
 * Optional vs_partial_flush emits VS_PARTIAL_FLUSH before RELEASE_MEM (for endOfVertexSampleIndex).
 * Optional with_barrier emits PS_PARTIAL_FLUSH + CS_PARTIAL_FLUSH before RELEASE_MEM so
 * prior draw/dispatch work drains before the timestamp is captured (for endOfFragmentSampleIndex).
 * Rejects null, misaligned, non-canonical 48-bit VAs, and insufficient IB space without writing
 * partial dwords. */
static inline bool gm_native_gfx_emit_timestamp_sample_ex(gm_native_gfx_ib_chain_t *chain,
                                                          uint64_t dst_gpu_va,
                                                          bool with_barrier,
                                                          bool inv_l2,
                                                          bool vs_partial_flush) {
    if (!chain || dst_gpu_va == 0ull || (dst_gpu_va & 7ull) != 0ull ||
        !gm_native_va_is_canonical_48(dst_gpu_va)) {
        return false;
    }
    const uint32_t flush_dw =
        (vs_partial_flush ? 2u : 0u) + (with_barrier ? (2u + 2u) : 0u);
    const uint32_t need_dw = flush_dw + 8u;
    if (!gm_native_gfx_ib_reserve(chain, need_dw))
        return false;
    if (vs_partial_flush) {
        if (!gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_VS_PARTIAL_FLUSH, 4u)) {
            return false;
        }
    }
    if (with_barrier) {
        if (!gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_PS_PARTIAL_FLUSH, 4u) ||
            !gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_CS_PARTIAL_FLUSH, 4u)) {
            return false;
        }
    }
    const uint32_t dw1 =
        GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS, 5u) |
        (inv_l2 ? (1u << 20) : 0u) | /* GL2_INV */
        (1u << 21) |                 /* GL2_WB */
        (1u << 22) |                 /* SEQ_FORWARD */
        (3u << 25);                  /* CACHE_POLICY_BYPASS */
    const uint32_t dw2 =
        (3u << 29) |                 /* DATA_SEL = 64-bit GPU clock */
        (3u << 24);                  /* INT_SEL = SEND_DATA_AFTER_WR_CONFIRM, DST_SEL = 0 (memory) */
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, dw1);
    gm_native_gfx_ib_emit_dw(chain, dw2);
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_gpu_va & 0xFFFFFFF8ull));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_gpu_va >> 32));
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    return !chain->overflowed;
}

static inline bool gm_native_gfx_emit_timestamp_sample(gm_native_gfx_ib_chain_t *chain,
                                                       uint64_t dst_gpu_va,
                                                       bool with_barrier,
                                                       bool inv_l2) {
    return gm_native_gfx_emit_timestamp_sample_ex(chain, dst_gpu_va, with_barrier, inv_l2, false);
}

/* Emit GFX12 RELEASE_MEM CACHE_FLUSH_AND_INV_TS_EVENT (optionally writing a 64-bit fence value). */
static inline bool gm_native_gfx_emit_cache_flush_ts(gm_native_gfx_ib_chain_t *chain,
                                                     uint64_t dst_va,
                                                     uint64_t data_val) {
    if (!chain || !gm_native_gfx_ib_reserve(chain, 8u))
        return false;
    const uint32_t data_ctrl = (dst_va != 0ull) ? (2u << 29) : 0u; /* DATA_SEL = 64-bit immediate */
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV_TS, 5u));
    gm_native_gfx_ib_emit_dw(chain, data_ctrl);
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_va & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(dst_va >> 32));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(data_val & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(data_val >> 32));
    gm_native_gfx_ib_emit_dw(chain, 0u);
    return !chain->overflowed;
}

/*
 * Emit the GFX12 PWS data-cache handoff used between subpasses and for
 * [[color(n)]] reads (mirrors Mesa ac_emit_cp_release_mem_pws /
 * ac_emit_cp_acquire_mem_pws): RELEASE_MEM with FLUSH_AND_INV_CB_DATA_TS
 * (color only), FLUSH_AND_INV_DB_DATA_TS (depth/stencil only), or
 * CACHE_FLUSH_AND_INV_TS (both), followed by ACQUIRE_MEM(PWS).
 */
static inline bool gm_native_gfx_emit_pws_cb_db_barrier(gm_native_gfx_ib_chain_t *chain,
                                                        bool flush_cb,
                                                        bool flush_db,
                                                        bool sync_pfp) {
    if (!chain || (!flush_cb && !flush_db))
        return false;
    if (!gm_native_gfx_ib_reserve(chain, 16u))
        return false;

    const uint32_t event_type =
        (flush_cb && flush_db) ? GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV_TS
        : flush_cb             ? GM_NATIVE_EVENT_FLUSH_AND_INV_CB_DATA_TS
                               : GM_NATIVE_EVENT_FLUSH_AND_INV_DB_DATA_TS;
    const uint32_t gcr_cntl = GM_NATIVE_GCR_CNTL_L0_COHERENT;
    const uint32_t release_dw1 =
        GM_NATIVE_EVENT_WORD(event_type, 5u) |
        GM_NATIVE_RELEASE_MEM_GCR_SEQ_FORWARD |
        GM_NATIVE_RELEASE_MEM_GCR_GLV_INV |
        GM_NATIVE_RELEASE_MEM_GCR_GLK_INV |
        GM_NATIVE_RELEASE_MEM_PWS_ENABLE;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, release_dw1);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);

    const uint32_t pws_stage = sync_pfp ? GM_NATIVE_ACQUIRE_PWS_STAGE_CP_PFP
                                        : GM_NATIVE_ACQUIRE_PWS_STAGE_CP_ME;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, pws_stage | GM_NATIVE_ACQUIRE_PWS_COUNTER_TS |
                                     GM_NATIVE_ACQUIRE_PWS_ENA2);
    gm_native_gfx_ib_emit_dw(chain, 0xFFFFFFFFu);
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_GFX12_ACQUIRE_COHER_SIZE_HI);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_ACQUIRE_PWS_ENA);
    gm_native_gfx_ib_emit_dw(chain, gcr_cntl);
    chain->l0_barriers_emitted++;
    return !chain->overflowed;
}

/*
 * Emit GFX12 graphics barrier: optional CB/DB cache flush events + PS/VS partial
 * flush + ACQUIRE_MEM with L2-preserving (0x180), indirect (0x18180), or
 * host-visible (0x1C1C1) GCR_CNTL.
 */
static inline bool gm_native_gfx_emit_barrier(gm_native_gfx_ib_chain_t *chain,
                                              gm_native_barrier_kind_t kind,
                                              bool flush_cb,
                                              bool flush_db,
                                              bool sync_pfp) {
    if (!chain)
        return false;

    uint32_t gcr_cntl = GM_NATIVE_GCR_CNTL_L0_COHERENT;
    if (kind == GM_NATIVE_BARRIER_INDIRECT) {
        gcr_cntl = GM_NATIVE_GCR_CNTL_INDIRECT;
        sync_pfp = true;
    } else if (kind == GM_NATIVE_BARRIER_GL2_WB) {
        gcr_cntl = GM_NATIVE_GCR_CNTL_GL2_WB_L0_INV;
    } else if (kind == GM_NATIVE_BARRIER_GL2_INV) {
        gcr_cntl = GM_NATIVE_GCR_CNTL_GL2_INV_L0_INV;
    } else if (kind == GM_NATIVE_BARRIER_HOST_VISIBLE) {
        gcr_cntl = GM_NATIVE_GCR_CNTL_HOST_VISIBLE;
    }

    /* A single-domain handoff to texture reads uses the GFX12 PWS TS counter. A plain
     * EVENT_WRITE(CACHE_FLUSH_AND_INV) + ACQUIRE_MEM can leave programmable blend
     * color data invisible to the next [[color(n)]] read. Combined CB+DB flushes keep
     * the full PS_PARTIAL_FLUSH + DB/CB event sequence. */
    if (kind == GM_NATIVE_BARRIER_L0_COHERENT && (flush_cb != flush_db)) {
        return gm_native_gfx_emit_pws_cb_db_barrier(chain, flush_cb, flush_db, sync_pfp);
    }

    const uint32_t need_dw =
        2u +                                  /* PS_PARTIAL_FLUSH */
        (flush_db ? 2u : 0u) +                /* DB_CACHE_FLUSH_AND_INV */
        (flush_cb ? 2u : 0u) +                /* CACHE_FLUSH_AND_INV */
        8u;                                   /* ACQUIRE_MEM */
    if (!gm_native_gfx_ib_reserve(chain, need_dw))
        return false;

    /* Match RADV GFX12 CB/DB handoff sequence (no unnecessary VGT_FLUSH or invalid DB_META). */
    gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_PS_PARTIAL_FLUSH, 4u);
    if (flush_db)
        gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_DB_CACHE_FLUSH_AND_INV, 0u);
    if (flush_cb)
        gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV, 0u);

    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, sync_pfp ? GM_NATIVE_ACQUIRE_ENGINE_PFP : GM_NATIVE_ACQUIRE_ENGINE_ME);
    gm_native_gfx_ib_emit_dw(chain, 0xFFFFFFFFu);
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_GFX12_ACQUIRE_COHER_SIZE_HI);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_ACQUIRE_POLL_INTERVAL);
    gm_native_gfx_ib_emit_dw(chain, gcr_cntl);

    if (kind == GM_NATIVE_BARRIER_L0_COHERENT)
        chain->l0_barriers_emitted++;
    else if (kind == GM_NATIVE_BARRIER_INDIRECT)
        chain->indirect_barriers_emitted++;
    else
        chain->host_barriers_emitted++;

    return !chain->overflowed;
}

/* Compute state a dispatch on the graphics queue needs: every shader engine and CU, 64 x 1D
 * interleave, no dispatch origin. */
static inline bool gm_native_gfx_emit_compute_preamble(gm_native_compute_ib_t *cib) {
    static const uint32_t kAllSeMask[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    static const uint32_t kInterleave = GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64;
    static const uint32_t kStartZero[3] = {0u, 0u, 0u};
    if (!gm_native_ib_reserve(cib, 16u))
        return false;
    gm_native_ib_emit_sh_seq(cib, GM_NATIVE_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0, kAllSeMask, 2u);
    gm_native_ib_emit_sh_seq(cib, GM_NATIVE_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2, kAllSeMask, 2u);
    gm_native_ib_emit_sh_seq(cib, GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE, &kInterleave, 1u);
    gm_native_ib_emit_sh_seq(cib, GM_NATIVE_R_00B810_COMPUTE_START_X, kStartZero, 3u);
    return !cib->overflowed;
}

/* Runs the indirect command expander inside the render IB, in front of the packet that
 * executes its output, so queue order and these barriers are the whole dependency:
 * earlier shaders finish and GL2 is written back and invalidated before it reads, then
 * it drains, its PM4 and stage tables are written back, and the PFP waits so it does
 * not fetch the expanded IB early. */
static inline bool gm_native_gfx_emit_icb_expander(gm_native_gfx_ib_chain_t *chain,
                                                   const gm_native_compute_dispatch_t *dispatch) {
    constexpr uint32_t kMaxDispatchDw = 96u;
    if (!gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_CS_PARTIAL_FLUSH, 4u) ||
        !gm_native_gfx_emit_barrier(chain, GM_NATIVE_BARRIER_HOST_VISIBLE, false, false, false) ||
        !gm_native_gfx_ib_reserve(chain, kMaxDispatchDw))
        return false;
    gm_native_gfx_ib_chunk_t *chunk = gm_native_gfx_ib_active(chain);
    gm_native_compute_ib_t cib{};
    gm_native_compute_encoder_t encoder{};
    if (!chunk || !gm_native_ib_init(&cib, chunk->buf + chunk->len_dw, kMaxDispatchDw) ||
        !gm_native_gfx_emit_compute_preamble(&cib))
        return false;
    gm_native_encoder_init(&encoder, &cib, nullptr);
    if (!gm_native_encoder_emit_dispatch(&encoder, dispatch, nullptr))
        return false;
    chunk->len_dw += cib.len_dw;
    return gm_native_gfx_emit_event_write(chain, GM_NATIVE_EVENT_CS_PARTIAL_FLUSH, 4u) &&
           gm_native_gfx_emit_barrier(chain, GM_NATIVE_BARRIER_INDIRECT, false, false, true);
}

/* ---- GFX12 Graphics Preamble (GE Rings + GFX Scratch + Default Context/Uconfig State) ---- */

typedef struct gm_native_gfx12_preamble_config {
    gm_native_gpu_profile_t     gpu_profile;
    uint64_t                    attr_ring_va;          /* 64 KiB aligned, high32 == address32_hi */
    uint32_t                    address32_hi;          /* Upper 32 bits for 32-bit base regs */
    uint64_t                    ring_offsets_va;       /* 16B-aligned Attribute Ring V# table VA (s[0:1]) */
    uint64_t                    border_color_va;       /* 256B aligned border color table VA */
    uint64_t                    gfx_scratch_va;        /* 256B aligned GFX scratch ring VA (0 if unused) */
    uint32_t                    gfx_scratch_bpw;       /* Scratch bytes per wave (0 if unused) */
    uint32_t                    max_render_backends;   /* e.g. 8 (Navi 44) or 16 (Navi 48) */
    uint32_t                    num_tcc_blocks;        /* e.g. 16 or 32; 0 = unknown, no primitive binning */
    uint32_t                    tile_steering_override;/* PA_SC_TILE_STEERING_OVERRIDE */
    bool                        allow_big_page;        /* SPI_ATTRIBUTE_RING_SIZE.BIG_PAGE */
    gm_native_gfx12_wa_config_t wa;
} gm_native_gfx12_preamble_config_t;

/*
 * Emit full GFX12 graphics preamble:
 * 1. SPI_GS_THROTTLE_CNTL1/2 + SPI_ATTRIBUTE_RING_BASE/SIZE
 * 2. GE_POS_RING_BASE/SIZE + GE_PRIM_RING_BASE/SIZE
 * 3. Optional UPDATE_DB_SUMMARIZER_TIMEOUT (when pfp_fw_version >= 2680)
 * 4. SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI
 * 5. ac_init_graphics_preamble_state-equivalent GFX12 SH, Context, and Uconfig defaults
 */
static inline bool gm_native_gfx_emit_preamble(gm_native_gfx_ib_chain_t *chain,
                                               const gm_native_gfx12_preamble_config_t *cfg,
                                               gm_native_gfx12_ge_ring_layout_t *out_rings) {
    if (!chain || !cfg || !cfg->gpu_profile.is_gfx12)
        return false;

    gm_native_gfx12_ge_ring_layout_t rings;
    if (!gm_native_gfx_derive_ge_rings(&cfg->gpu_profile, &rings))
        return false;

    if (cfg->attr_ring_va == 0ull ||
        !gm_native_va_is_canonical_48(cfg->attr_ring_va) ||
        (cfg->attr_ring_va & (GM_NATIVE_GFX12_ATTR_RING_ALIGN_BYTES - 1ull)) != 0ull ||
        (uint32_t)(cfg->attr_ring_va >> 32) != cfg->address32_hi) {
        return false;
    }

    if (cfg->gfx_scratch_bpw > 0u) {
        if (cfg->gfx_scratch_va == 0ull ||
            !gm_native_va_is_canonical_48(cfg->gfx_scratch_va) ||
            (cfg->gfx_scratch_va & (GM_NATIVE_GFX12_SCRATCH_ALIGN_BYTES - 1ull)) != 0ull) {
            return false;
        }
    }

    /* 0. GFX12 PWS EOP idle wait before updating GE attribute/pos/prim ring registers.
     * Note: GFX12 MES UMQ manages context shadowing internally (no CONTEXT_CONTROL or CLEAR_STATE). */
    if (!gm_native_gfx_ib_reserve(chain, 8u + 8u))
        return false;

    /* Wait for idle via PWS BOTTOM_OF_PIPE_TS before changing attribute/pos/prim ring registers. */
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS, 5u) |
                                        GM_NATIVE_RELEASE_MEM_PWS_ENABLE);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);

    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_ACQUIRE_PWS_STAGE_CP_ME |
                                        GM_NATIVE_ACQUIRE_PWS_COUNTER_TS |
                                        GM_NATIVE_ACQUIRE_PWS_ENA2);
    gm_native_gfx_ib_emit_dw(chain, 0xFFFFFFFFu);
    gm_native_gfx_ib_emit_dw(chain, 0x01FFFFFFu);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, 0u);
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_ACQUIRE_PWS_ENA);
    gm_native_gfx_ib_emit_dw(chain, 0u);

    /* 1. Attribute ring + GS throttle (4 contiguous uconfig registers). */
    const uint32_t attr_regs[4] = {
        0x12355123u,
        0x0001544Du,
        (uint32_t)(cfg->attr_ring_va >> 16),
        (((rings.attribute_ring_size_per_se >> 16) - 1u) & 0xFFu) |
            ((cfg->allow_big_page ? 1u : 0u) << 16) |
            (1u << 17) /* L1_POLICY = 1 */
    };
    if (!gm_native_gfx_emit_set_ucfg_reg_seq(chain, GM_NATIVE_R_031110_SPI_GS_THROTTLE_CNTL1, attr_regs, 4u))
        return false;

    /* 2. GFX12 Position & Primitive rings (all 4 updated together). */
    const uint64_t pos_va = cfg->attr_ring_va + (uint64_t)rings.pos_ring_offset;
    const uint64_t prim_va = cfg->attr_ring_va + (uint64_t)rings.prim_ring_offset;
    const uint32_t pos_prim_regs[4] = {
        (uint32_t)(pos_va >> 16),
        (rings.pos_ring_size_per_se >> 5) & 0x3FFFu,
        (uint32_t)(prim_va >> 16),
        ((rings.prim_ring_size_per_se >> 5) & 0x7FFu) |
            (2u << 16) | /* SCOPE = device */
            (3u << 18) | /* PAF_TEMPORAL = 3 (matching RADV GFX12) */
            (3u << 21) | /* PAB_TEMPORAL = last_use_discard */
            (0u << 24) | /* SPEC_DATA_READ = auto */
            (1u << 26) | /* FORCE_SE_SCOPE = 1 */
            (1u << 27)   /* PAB_NOFILL = 1 */
    };
    if (!gm_native_gfx_emit_set_ucfg_reg_seq(chain, GM_NATIVE_R_0309A0_GE_POS_RING_BASE, pos_prim_regs, 4u))
        return false;

    /* 3. GFX12 HiZ summarizer timeout mitigation (PFP >= 2680). */
    if (cfg->wa.pfp_fw_version >= 2680u) {
        if (!gm_native_gfx_ib_reserve(chain, 2u))
            return false;
        const uint32_t timeout = (cfg->wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_PARTIAL) ? 0xFFFu : 0u;
        gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_UPDATE_DB_SUMM_TIMEOUT, 0u));
        gm_native_gfx_ib_emit_dw(chain, timeout & 0xFFFu);
    }

    /* 4. GFX Scratch ring (SPI_TMPRING_SIZE + SPI_GFX_SCRATCH_BASE_LO/HI). */
    uint32_t tmpring = 0u;
    uint32_t scratch_lo = 0u;
    uint32_t scratch_hi = 0u;
    if (cfg->gfx_scratch_bpw > 0u) {
        uint64_t total_scratch = 0ull;
        if (!gm_native_derive_scratch_tmpring_size(&cfg->gpu_profile,
                                                   cfg->gpu_profile.max_scratch_waves,
                                                   cfg->gfx_scratch_bpw,
                                                   &tmpring,
                                                   &total_scratch)) {
            return false;
        }
        scratch_lo = (uint32_t)((cfg->gfx_scratch_va >> 8) & 0xFFFFFFFFu);
        scratch_hi = (uint32_t)((cfg->gfx_scratch_va >> 40) & 0xFFu);
    }
    const uint32_t scratch_regs[3] = { tmpring, scratch_lo, scratch_hi };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_0286E8_SPI_TMPRING_SIZE, scratch_regs, 3u))
        return false;

    /* 5. GFX12 SH preamble defaults (matching Mesa ac_cmdbuf.c gfx12_init_graphics_preamble_state). */
    const uint32_t mem_base_hi = (cfg->address32_hi >> 8) & 0xFFu;
    const uint32_t accum_zero[4] = {0u, 0u, 0u, 0u};
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS, 0x0000FFFFu))
        return false;
    /* SOFT_GROUPING_EN=1 [0:0] | NUMBER_OF_REQUESTS_PER_CU=(4-1)=3 [1:4] => 0x7 */
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B0C0_SPI_SHADER_REQ_CTRL_PS,
                                       (1u << 0) | (3u << 1)))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg_seq(chain, GM_NATIVE_R_00B0C8_SPI_SHADER_USER_ACCUM_PS_0, accum_zero, 4u))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES, mem_base_hi))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, 0xFFFFFDFDu))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg_seq(chain, GM_NATIVE_R_00B2C8_SPI_SHADER_USER_ACCUM_ESGS0, accum_zero, 4u))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B418_SPI_SHADER_PGM_HI_LS, mem_base_hi))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B41C_SPI_SHADER_PGM_RSRC3_HS, 0xFFFFFFFFu))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg_seq(chain, GM_NATIVE_R_00B4C8_SPI_SHADER_USER_ACCUM_LSHS0, accum_zero, 4u))
        return false;
    if (!gm_native_gfx_emit_set_sh_reg(chain, GM_NATIVE_R_00B024_SPI_SHADER_PGM_HI_PS, mem_base_hi))
        return false;
    if (cfg->ring_offsets_va != 0ull) {
        if (!gm_native_va_is_canonical_48(cfg->ring_offsets_va))
            return false;
        const uint32_t ring_va[2] = {
            (uint32_t)(cfg->ring_offsets_va & 0xFFFFFFFFu),
            (uint32_t)(cfg->ring_offsets_va >> 32)
        };
        if (!gm_native_gfx_emit_set_sh_reg_seq(chain, GM_NATIVE_R_00B210_SPI_SHADER_PGM_LO_GS, ring_va, 2u))
            return false;
        if (!gm_native_gfx_emit_set_sh_reg_seq(chain, GM_NATIVE_R_00B410_SPI_SHADER_PGM_LO_HS, ring_va, 2u))
            return false;
    }

    /* 6. GFX12 Context preamble defaults (exact bitfields verified against Mesa gfx12.json & ac_cmdbuf.c). */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028010_DB_RENDER_OVERRIDE2,
                                        GM_NATIVE_DB_RENDER_OVERRIDE2_CENTROID_MODE_1))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028040_DB_GL1_INTERFACE_CONTROL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028048_DB_MEM_TEMPORAL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028064_DB_VIEWPORT_CONTROL, 1u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028068_DB_SPI_VRS_CENTER_LOCATION, 0u))
        return false;

    const uint32_t bc_regs[2] = {
        (uint32_t)((cfg->border_color_va >> 8) & 0xFFFFFFFFu),
        (uint32_t)((cfg->border_color_va >> 40) & 0xFFu)
    };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028080_TA_BC_BASE_ADDR, bc_regs, 2u) ||
        /* Dispatches on this queue. */
        !gm_native_gfx_emit_set_ucfg_reg_seq(chain, GM_NATIVE_R_030E00_TA_CS_BC_BASE_ADDR, bc_regs, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_02808C_DB_STENCIL_OPVAL, 0x00000101u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0280F8_SC_MEM_TEMPORAL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0280FC_SC_MEM_SPEC_READ, 0u))
        return false;

    /* Fullscreen screen, window, and generic scissor defaults + zero window offset. */
    const uint32_t full_scissor[2] = { 0u, 0xFFFFFFFFu };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028180_PA_SC_SCREEN_SCISSOR_TL, full_scissor, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028200_PA_SC_WINDOW_OFFSET, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028204_PA_SC_WINDOW_SCISSOR_TL, full_scissor, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028240_PA_SC_GENERIC_SCISSOR_TL, full_scissor, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028230_PA_SC_EDGERULE, 0xAA99AAAAu))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028358_PA_SC_SCREEN_EXTENT_CNTL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_02835C_PA_SC_TILE_STEERING_OVRD,
                                        cfg->tile_steering_override))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0283E0_PA_SC_VRS_INFO, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028410_CB_RMI_GL2_CACHE_CONTROL, 0u))
        return false;
    /* SPI_BARYC_SSAA_CNTL: COVERED_CENTROID_IS_CENTER = bit 2 */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0286E4_SPI_BARYC_SSAA_CNTL, (1u << 2)))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028750_SX_PS_DOWNCONVERT_CONTROL, 0xFFu))
        return false;
    const uint32_t pt_rad_zero[4] = {0u, 0u, 0u, 0u};
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_0287D4_PA_CL_POINT_X_RAD, pt_rad_zero, 4u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028820_PA_CL_NANINF_CNTL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028824_PA_SU_LINE_STIPPLE_CNTL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028828_PA_SU_LINE_STIPPLE_SCALE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_02882C_PA_SU_PRIM_FILTER_CNTL, 0u))
        return false;
    /* SMALL_PRIM_FILTER_ENABLE [0:0] | SC_1XMSAA_COMPATIBLE_DISABLE [6:6] => 0x41 */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028830_PA_SU_SMALL_PRIM_FILTER,
                                        (1u << 0) | (1u << 6)))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_02883C_PA_SU_OVER_RAST_CNTL, 0u))
        return false;
    /* PA_STEREO_CNTL: STEREO_MODE=1 at bits [1:4] => 0x2 */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028840_PA_STEREO_CNTL, (1u << 1)))
        return false;
    const uint32_t tess_lvl[2] = { 0x42800000u /* 64.0f */, 0u };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028A18_VGT_HOS_MAX_TESS_LEVEL, tess_lvl, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A50_GE_SE_ENHANCE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A70_GE_IA_ENHANCE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A80_GE_WD_ENHANCE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A9C_VGT_REUSE_OFF, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028AA0_VGT_DRAW_PAYLOAD_CNTL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028ABC_DB_HTILE_SURFACE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028B50_VGT_TESS_DISTRIBUTION,
                                        128u | (128u << 8) | (128u << 16) | (24u << 24) | (6u << 29)))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028B98_PA_SC_HIS_INFO, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028BBC_PA_SC_HISZ_CONTROL,
                                        GM_NATIVE_PA_SC_HISZ_CONTROL_MIN_ROUND))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C40_PA_SC_BINNER_TIMEOUT, 0x800u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C44_PA_SC_BINNER_CNTL_0,
                                        GM_NATIVE_PA_SC_BINNER_CNTL_0_DISABLED))
        return false;
    const uint32_t aa_mask_all[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, aa_mask_all, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG, 0u))
        return false;
    /* PA_SU_VTX_CNTL: PIX_CENTER=1 [0] | ROUND_MODE=2 [1:2] | QUANT_MODE=5 [3:5] => 0x2D */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028BE4_PA_SU_VTX_CNTL, 0x2Du))
        return false;
    /* DB_EQAA: HIGH_QUALITY_INTERSECTIONS [16] | STATIC_ANCHOR_ASSOCIATIONS [20] */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028078_DB_EQAA, (1u << 16) | (1u << 20)))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1,
                                        GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT))
        return false;
    /* PA_SC_BINNER_CNTL_1: MAX_ALLOC_COUNT=254 [0:15], MAX_PRIM_PER_BATCH=511 [16:31] */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C48_PA_SC_BINNER_CNTL_1,
                                        254u | (511u << 16)))
        return false;
    /* PA_SC_BINNER_CNTL_2: ENABLE_PING_PONG_BIN_ORDER=1 [23:23] */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C4C_PA_SC_BINNER_CNTL_2, (1u << 23)))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C50_PA_SC_NGG_MODE_CNTL, 64u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C54_PA_SC_CONSERVATIVE_RAST, 0x00100000u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C58_PA_SC_SHADER_CONTROL, 1u))
        return false;

    /* Required GFX12 raster/clip/guardband/VRS/MSAA/SX defaults (needed without CLEAR_STATE). */
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE, 0x00001000u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028060_DB_COUNT_CONTROL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_02820C_PA_SC_CLIPRECT_RULE, 0x0000FFFFu))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028234_PA_SU_HW_SCREEN_OFFSET, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0283D0_PA_SC_VRS_OVERRIDE_CNTL, 0u))
        return false;
    const uint32_t gb_adj[4] = { 0x437FFE00u, 0x3F800000u, 0x437FFE00u, 0x3F800000u };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_02842C_PA_CL_GB_VERT_CLIP_ADJ, gb_adj, 4u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028848_PA_CL_VRS_CNTL, 0x00008000u))
        return false;
    const uint32_t centroid_zero[2] = { 0u, 0u };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028BF0_PA_SC_CENTROID_PRIORITY_0, centroid_zero, 2u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C08_PA_SC_AA_SAMPLE_LOCS_X1Y0_0, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C18_PA_SC_AA_SAMPLE_LOCS_X0Y1_0, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028C28_PA_SC_AA_SAMPLE_LOCS_X1Y1_0, 0u))
        return false;

    const uint32_t cb_mem_zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028F00_CB_MEM0_INFO, cb_mem_zero, 8u))
        return false;

    /* 7. Uconfig preamble defaults (exact bitfields verified against Mesa gfx12.json & ac_cmdbuf.c). */
    const uint32_t ge_idx_defaults[3] = {
        0u,          /* GE_MIN_VTX_INDX */
        0u,          /* GE_INDX_OFFSET */
        (1u << 2)    /* GE_MULTI_PRIM_IB_RESET_EN: DISABLE_FOR_AUTO_INDEX=1 */
    };
    if (!gm_native_gfx_emit_set_ucfg_reg_seq(chain, GM_NATIVE_R_030924_GE_MIN_VTX_INDX, ge_idx_defaults, 3u))
        return false;
    /* GE_GS_THROTTLE: T0=1|T1=4|T2=3|STALL=0x40|F1=2|F2=3|EN=0|NUM_INIT=0xff */
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030950_GE_GS_THROTTLE,
                                         1u | (4u << 3) | (3u << 6) | (0x40u << 9) |
                                             (2u << 16) | (3u << 19) | (0xFFu << 23)))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030964_GE_MAX_VTX_INDX, 0xFFFFFFFFu))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_03097C_GE_STEREO_CNTL, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030980_GE_USER_VGPR_EN, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_0309B4_VGT_PRIMITIVEID_RESET, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_03098C_GE_VRS_RATE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030A00_PA_SU_LINE_STIPPLE_VALUE, 0u))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030A04_PA_SC_LINE_STIPPLE_STATE, 0u))
        return false;

    /* SPI_GRP_LAUNCH_GUARANTEE_ENABLE/CTRL (exact GFX12 bit positions from gfx12.json). */
    const uint32_t launch_regs[2] = {
        (1u << 0) | (1u << 2) | (1u << 3) | (2u << 5) | (2u << 8) | (1u << 11) | (1u << 15),
        (3u << 0) | (4u << 3) | (4u << 6) | (4u << 10) | (8u << 19)
    };
    if (!gm_native_gfx_emit_set_ucfg_reg_seq(chain, GM_NATIVE_R_031128_SPI_GRP_LAUNCH_GUARANTEE_EN,
                                             launch_regs, 2u))
        return false;

    /* PIXEL_PIPE_STAT_CONTROL initialization across active render backends
     * (Mesa sid.h: COUNTER_ID(0)<<3 | STRIDE(2)<<9 | INSTANCE_EN_LO<<11, INSTANCE_EN_HI>>21). */
    const uint32_t rbs = (cfg->max_render_backends > 0u && cfg->max_render_backends <= 32u)
                             ? cfg->max_render_backends
                             : (cfg->gpu_profile.num_se * 4u);
    const uint64_t rb_mask = (rbs >= 64u) ? ~0ull : ((1ull << rbs) - 1ull);
    if (!gm_native_gfx_ib_reserve(chain, 4u))
        return false;
    gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_EVENT_WRITE, 2u));
    gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_EVENT_WORD(GM_NATIVE_EVENT_PIXEL_PIPE_STAT_CONTROL, 1u));
    gm_native_gfx_ib_emit_dw(chain, (2u << 9) | ((uint32_t)(rb_mask & 0x1FFFFFu) << 11));
    gm_native_gfx_ib_emit_dw(chain, (uint32_t)(rb_mask >> 21));

    if (out_rings)
        *out_rings = rings;
    return !chain->overflowed;
}

/*
 * Finalize IB chain:
 * - Pads each chunk to 8-dword alignment (with PKT3_NOP1) before the chain tail.
 * - Patches every INDIRECT_BUFFER chain packet's DW3 IB_SIZE field with the exact
 *   final dword length of the target chunk.
 */
static inline bool gm_native_gfx_ib_chain_finalize_ex(gm_native_gfx_ib_chain_t *chain,
                                                      bool emit_end_barrier,
                                                      gm_native_barrier_kind_t end_kind,
                                                      bool flush_cb,
                                                      bool flush_db) {
    if (!chain || chain->overflowed || chain->chunk_count == 0u)
        return false;

    if (emit_end_barrier) {
        if (!gm_native_gfx_emit_barrier(chain, end_kind, flush_cb, flush_db, false))
            return false;
    }

    /* Pad the terminal active chunk to 8-dword alignment. */
    gm_native_gfx_ib_chunk_t *last = gm_native_gfx_ib_active(chain);
    if (!last)
        return false;
    while ((last->len_dw & 7u) != 0u) {
        if (last->len_dw >= last->cap_dw) {
            chain->overflowed = true;
            return false;
        }
        last->buf[last->len_dw++] = GM_NATIVE_PM4_PKT3_NOP1;
    }

    /* Patch INDIRECT_BUFFER chain target sizes from last chunk backwards. */
    for (uint32_t i = 0u; i < chain->active_chunk; ++i) {
        gm_native_gfx_ib_chunk_t *c = &chain->chunks[i];
        const gm_native_gfx_ib_chunk_t *nxt = &chain->chunks[i + 1u];
        if (!c->chained_to_next || c->len_dw < GM_NATIVE_GFX_IB_CHAIN_DWORDS)
            return false;
        if (nxt->len_dw == 0u || nxt->len_dw > GM_NATIVE_IB_CNTL_SIZE_MASK)
            return false;
        c->buf[c->len_dw - 1u] =
            (nxt->len_dw & GM_NATIVE_IB_CNTL_SIZE_MASK) |
            GM_NATIVE_IB_CNTL_CHAIN |
            GM_NATIVE_IB_CNTL_VALID;
    }

    return true;
}

static inline bool gm_native_gfx_ib_chain_finalize(gm_native_gfx_ib_chain_t *chain,
                                                   bool emit_host_end_barrier) {
    return gm_native_gfx_ib_chain_finalize_ex(
        chain, emit_host_end_barrier, GM_NATIVE_BARRIER_HOST_VISIBLE, true, true);
}

/* ---- IB Register-State Oracle Helper (PM4 Parser, Invariant Verifier & Dumper) ---- */

#define GM_NATIVE_ORACLE_MAX_REGS 512u

typedef struct gm_native_oracle_reg_entry {
    uint32_t reg_addr;
    uint32_t value;
    uint32_t write_count;
    uint32_t redundant_writes;
    bool     valid;
} gm_native_oracle_reg_entry_t;

typedef struct gm_native_gfx_ib_oracle {
    gm_native_oracle_reg_entry_t regs[GM_NATIVE_ORACLE_MAX_REGS];
    uint32_t                     reg_count;

    uint32_t packets_parsed;
    uint32_t chunks_walked;
    uint32_t ctx_reg_writes;
    uint32_t sh_reg_writes;
    uint32_t ucfg_reg_writes;
    uint32_t redundant_reg_writes;
    uint32_t out_of_range_regs;
    uint32_t malformed_packets;

    uint32_t ctx_pairs_pkts;
    uint32_t sh_pairs_pkts;
    uint32_t ucfg_pairs_pkts;
    uint32_t pairs_missing_reset_cam;
    uint32_t forbidden_gfx11_packed_pkts;

    uint32_t draw_auto_count;
    uint32_t draw_indexed_count;
    uint32_t draw_indirect_count;
    uint32_t draw_index_indirect_count;
    uint32_t num_instances_pkts;
    uint32_t event_writes;
    uint32_t release_mem_pkts;
    uint32_t wa_bop_pkts;
    uint32_t ts_release_mem_pkts;
    uint64_t last_ts_release_mem_va;
    uint32_t last_ts_release_mem_dw1;
    uint32_t last_ts_release_mem_dw2;
    uint32_t acquire_mem_pkts;
    uint32_t acquire_l0_pkts;
    uint32_t acquire_indirect_pkts;
    uint32_t acquire_gl2_wb_pkts;
    uint32_t acquire_gl2_inv_pkts;
    uint32_t acquire_host_pkts;
    uint32_t acquire_pfp_pkts;
    uint32_t cb_flush_events;
    uint32_t db_flush_events;
    uint32_t vgt_flush_events;
    uint32_t pws_bop_ts_pkts;
    uint32_t pws_cb_data_ts_pkts;
    uint32_t pws_db_data_ts_pkts;
    uint32_t pws_cache_flush_ts_pkts;
    uint32_t indirect_chain_pkts;
    uint32_t db_summ_timeout_pkts;
    uint32_t cond_exec_pkts;
    uint32_t last_cond_exec_count;
    uint64_t last_cond_exec_va;
    uint32_t write_data_pkts;
    uint32_t last_write_data_val;
    uint64_t last_write_data_va;
    uint32_t zpass_done_pkts;
    uint64_t last_zpass_va;
    uint32_t db_count_control;
    uint32_t last_num_instances;
} gm_native_gfx_ib_oracle_t;

static inline void gm_native_oracle_init(gm_native_gfx_ib_oracle_t *o) {
    if (!o)
        return;
    memset(o, 0, sizeof(*o));
    o->last_num_instances = 1u;
}

static inline void gm_native_oracle_record_reg(gm_native_gfx_ib_oracle_t *o,
                                               uint32_t reg_addr,
                                               uint32_t val) {
    if (reg_addr == GM_NATIVE_R_028060_DB_COUNT_CONTROL) {
        o->db_count_control = val;
    }
    for (uint32_t i = 0u; i < o->reg_count; ++i) {
        if (o->regs[i].reg_addr == reg_addr) {
            if (o->regs[i].valid && o->regs[i].value == val) {
                o->regs[i].redundant_writes++;
                o->redundant_reg_writes++;
            }
            o->regs[i].value = val;
            o->regs[i].write_count++;
            o->regs[i].valid = true;
            return;
        }
    }
    if (o->reg_count < GM_NATIVE_ORACLE_MAX_REGS) {
        gm_native_oracle_reg_entry_t *e = &o->regs[o->reg_count++];
        e->reg_addr = reg_addr;
        e->value = val;
        e->write_count = 1u;
        e->redundant_writes = 0u;
        e->valid = true;
    }
}

static inline bool gm_native_oracle_get_reg(const gm_native_gfx_ib_oracle_t *o,
                                            uint32_t reg_addr,
                                            uint32_t *out_val) {
    if (!o)
        return false;
    for (uint32_t i = 0u; i < o->reg_count; ++i) {
        if (o->regs[i].valid && o->regs[i].reg_addr == reg_addr) {
            if (out_val)
                *out_val = o->regs[i].value;
            return true;
        }
    }
    return false;
}

static inline bool gm_native_oracle_parse_chunk(gm_native_gfx_ib_oracle_t *o,
                                                const uint32_t *buf,
                                                uint32_t len_dw,
                                                uint64_t *out_chain_va,
                                                uint32_t *out_chain_dw) {
    if (!o || !buf)
        return false;
    if (out_chain_va)
        *out_chain_va = 0ull;
    if (out_chain_dw)
        *out_chain_dw = 0u;

    o->chunks_walked++;
    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = buf[i];
        const uint32_t pkt_type = (hdr >> 30) & 0x3u;
        if (pkt_type == 2u) {
            /* Type-2 NOP pad */
            ++i;
            continue;
        }
        if (pkt_type != 3u) {
            o->malformed_packets++;
            return false;
        }
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t count_m1 = (hdr >> 16) & 0x3FFFu;
        if (op == GM_NATIVE_PM4_OP_NOP && count_m1 == 0x3FFFu) {
            /* Header-only NOP1 pad */
            ++i;
            o->packets_parsed++;
            continue;
        }
        const uint32_t payload_dw = count_m1 + 1u;
        if (i + 1u + payload_dw > len_dw) {
            o->malformed_packets++;
            return false;
        }
        const uint32_t *p = &buf[i + 1u];
        o->packets_parsed++;

        switch (op) {
        case GM_NATIVE_PM4_OP_SET_CONTEXT_REG: {
            if (payload_dw < 2u) {
                o->malformed_packets++;
                return false;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((base_off + (k - 1u)) << 2);
                if (!gm_native_gfx12_is_ctx_reg(addr))
                    o->out_of_range_regs++;
                else
                    gm_native_oracle_record_reg(o, addr, p[k]);
                o->ctx_reg_writes++;
            }
            break;
        }
        case GM_NATIVE_PM4_OP_SET_SH_REG: {
            if (payload_dw < 2u) {
                o->malformed_packets++;
                return false;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + (k - 1u)) << 2);
                if (!gm_native_gfx12_is_sh_reg(addr))
                    o->out_of_range_regs++;
                else
                    gm_native_oracle_record_reg(o, addr, p[k]);
                o->sh_reg_writes++;
            }
            break;
        }
        case GM_NATIVE_PM4_OP_SET_UCONFIG_REG:
        case GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX: {
            if (payload_dw < 2u) {
                o->malformed_packets++;
                return false;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_UCONFIG_REG_BASE + ((base_off + (k - 1u)) << 2);
                if (!gm_native_gfx12_is_ucfg_reg(addr))
                    o->out_of_range_regs++;
                else
                    gm_native_oracle_record_reg(o, addr, p[k]);
                o->ucfg_reg_writes++;
            }
            break;
        }
        case GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS:
        case GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS:
        case GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS: {
            if (payload_dw < 2u || (payload_dw & 1u) != 0u) {
                o->malformed_packets++;
                return false;
            }
            if ((hdr & GM_NATIVE_PM4_RESET_FILTER_CAM) == 0u) {
                o->pairs_missing_reset_cam++;
                o->malformed_packets++;
                return false;
            }
            const uint32_t base_addr =
                (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS) ? GM_NATIVE_GFX12_CONTEXT_REG_BASE
                : (op == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS)    ? GM_NATIVE_GFX12_SH_REG_BASE
                                                               : GM_NATIVE_GFX12_UCONFIG_REG_BASE;
            if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS)
                o->ctx_pairs_pkts++;
            else if (op == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS)
                o->sh_pairs_pkts++;
            else
                o->ucfg_pairs_pkts++;

            uint32_t prev_off = 0xFFFFFFFFu;
            for (uint32_t k = 0u; k < payload_dw; k += 2u) {
                const uint32_t off = p[k];
                const uint32_t val = p[k + 1u];
                if (k > 0u && off == prev_off) {
                    /* Mesa 27 sid.h:264: consecutive offsets must not be equal. */
                    o->malformed_packets++;
                    return false;
                }
                prev_off = off;
                const uint32_t addr = base_addr + (off << 2);
                const bool ok_reg =
                    (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS) ? gm_native_gfx12_is_ctx_reg(addr)
                    : (op == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS)    ? gm_native_gfx12_is_sh_reg(addr)
                                                                   : gm_native_gfx12_is_ucfg_reg(addr);
                if (!ok_reg)
                    o->out_of_range_regs++;
                else
                    gm_native_oracle_record_reg(o, addr, val);
                if (op == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS)
                    o->ctx_reg_writes++;
                else if (op == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS)
                    o->sh_reg_writes++;
                else
                    o->ucfg_reg_writes++;
            }
            break;
        }
        case 0xB9u: /* PKT3_SET_CONTEXT_REG_PAIRS_PACKED - GFX11 ONLY, FORBIDDEN on GFX12 */
        case 0xBBu: /* PKT3_SET_SH_REG_PAIRS_PACKED - GFX11 ONLY, FORBIDDEN on GFX12 */
        case 0xBDu: /* PKT3_SET_SH_REG_PAIRS_PACKED_N - GFX11 ONLY, FORBIDDEN on GFX12 */
            o->forbidden_gfx11_packed_pkts++;
            o->malformed_packets++;
            return false;
        case GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO:
            o->draw_auto_count++;
            break;
        case GM_NATIVE_PM4_OP_DRAW_INDEX_2:
            o->draw_indexed_count++;
            break;
        case GM_NATIVE_PM4_OP_DRAW_INDIRECT:
            o->draw_indirect_count++;
            break;
        case GM_NATIVE_PM4_OP_DRAW_INDEX_INDIRECT:
            o->draw_index_indirect_count++;
            break;
        case GM_NATIVE_PM4_OP_NUM_INSTANCES:
            o->num_instances_pkts++;
            if (payload_dw >= 1u)
                o->last_num_instances = p[0];
            break;
        case GM_NATIVE_PM4_OP_EVENT_WRITE:
            o->event_writes++;
            if (payload_dw >= 1u) {
                const uint32_t ev = p[0] & 0x3Fu;
                if (ev == GM_NATIVE_EVENT_INVALID_GFX12_DB_META) {
                    o->malformed_packets++;
                    return false;
                }
                if (ev == GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV)
                    o->cb_flush_events++;
                else if (ev == GM_NATIVE_EVENT_DB_CACHE_FLUSH_AND_INV)
                    o->db_flush_events++;
                else if (ev == GM_NATIVE_EVENT_VGT_FLUSH)
                    o->vgt_flush_events++;
            }
            if (payload_dw >= 3u && ((p[0] >> 8) & 0xFu) == 1u) {
                const uint32_t ev = p[0] & 0x3Fu;
                if (ev == GM_NATIVE_EVENT_PIXEL_PIPE_STAT_DUMP || ev == GM_NATIVE_EVENT_ZPASS_DONE) {
                    o->zpass_done_pkts++;
                    o->last_zpass_va = (uint64_t)p[1] | ((uint64_t)p[2] << 32);
                }
            }
            break;
        case GM_NATIVE_PM4_OP_RELEASE_MEM:
            o->release_mem_pkts++;
            if (payload_dw >= 1u &&
                (p[0] & GM_NATIVE_RELEASE_MEM_PWS_ENABLE) != 0u) {
                const uint32_t ev = p[0] & 0x3Fu;
                if (ev == GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS)
                    o->pws_bop_ts_pkts++;
                else if (ev == GM_NATIVE_EVENT_FLUSH_AND_INV_CB_DATA_TS)
                    o->pws_cb_data_ts_pkts++;
                else if (ev == GM_NATIVE_EVENT_FLUSH_AND_INV_DB_DATA_TS)
                    o->pws_db_data_ts_pkts++;
                else if (ev == GM_NATIVE_EVENT_CACHE_FLUSH_AND_INV_TS)
                    o->pws_cache_flush_ts_pkts++;
            }
            if (payload_dw >= 1u &&
                (p[0] & 0x3Fu) == GM_NATIVE_EVENT_BOTTOM_OF_PIPE_TS &&
                (p[0] & GM_NATIVE_RELEASE_MEM_PWS_ENABLE) == 0u) {
                if (payload_dw >= 4u && ((p[1] >> 29) & 7u) == 3u) {
                    o->ts_release_mem_pkts++;
                    o->last_ts_release_mem_dw1 = p[0];
                    o->last_ts_release_mem_dw2 = p[1];
                    o->last_ts_release_mem_va =
                        (uint64_t)(p[2] & 0xFFFFFFF8u) | ((uint64_t)p[3] << 32);
                } else {
                    o->wa_bop_pkts++;
                }
            }
            break;
        case GM_NATIVE_PM4_OP_ACQUIRE_MEM:
            o->acquire_mem_pkts++;
            if (payload_dw >= 7u) {
                const uint32_t eng = p[0];
                const uint32_t gcr = p[6];
                if (eng == GM_NATIVE_ACQUIRE_ENGINE_PFP)
                    o->acquire_pfp_pkts++;
                if (gcr == GM_NATIVE_GCR_CNTL_L0_COHERENT)
                    o->acquire_l0_pkts++;
                else if (gcr == GM_NATIVE_GCR_CNTL_INDIRECT) {
                    if (eng == GM_NATIVE_ACQUIRE_ENGINE_PFP)
                        o->acquire_indirect_pkts++;
                    else
                        o->acquire_gl2_wb_pkts++;
                } else if (gcr == GM_NATIVE_GCR_CNTL_GL2_INV_L0_INV)
                    o->acquire_gl2_inv_pkts++;
                else if (gcr == GM_NATIVE_GCR_CNTL_HOST_VISIBLE)
                    o->acquire_host_pkts++;
            }
            break;
        case GM_NATIVE_PM4_OP_UPDATE_DB_SUMM_TIMEOUT:
            o->db_summ_timeout_pkts++;
            break;
        case GM_NATIVE_PM4_OP_COND_EXEC:
            if (payload_dw != 4u || (p[0] & 3u) != 0u || (i + 1u + payload_dw + (p[3] & 0x3FFFu) > len_dw)) {
                o->malformed_packets++;
                return false;
            }
            o->cond_exec_pkts++;
            o->last_cond_exec_va = (uint64_t)p[0] | ((uint64_t)p[1] << 32);
            o->last_cond_exec_count = p[3] & 0x3FFFu;
            break;
        case GM_NATIVE_PM4_OP_WRITE_DATA:
            if (payload_dw < 4u) {
                o->malformed_packets++;
                return false;
            }
            o->write_data_pkts++;
            o->last_write_data_va = (uint64_t)(p[1] & ~3u) | ((uint64_t)p[2] << 32);
            o->last_write_data_val = p[3];
            break;
        case GM_NATIVE_PM4_OP_INDIRECT_BUFFER:
            if (payload_dw == 3u) {
                o->indirect_chain_pkts++;
                if (out_chain_va)
                    *out_chain_va = (uint64_t)p[0] | ((uint64_t)p[1] << 32);
                if (out_chain_dw)
                    *out_chain_dw = p[2] & GM_NATIVE_IB_CNTL_SIZE_MASK;
            } else {
                o->malformed_packets++;
                return false;
            }
            break;
        default:
            break;
        }

        i += 1u + payload_dw;
    }
    return o->malformed_packets == 0u;
}

/* Walk an entire finalized IB chain verifying every chunk link and register write. */
static inline bool gm_native_oracle_parse_chain(gm_native_gfx_ib_oracle_t *o,
                                                const gm_native_gfx_ib_chain_t *chain) {
    if (!o || !chain || chain->chunk_count == 0u)
        return false;

    gm_native_oracle_init(o);
    uint32_t idx = 0u;
    for (uint32_t hop = 0u; hop <= chain->active_chunk; ++hop) {
        const gm_native_gfx_ib_chunk_t *c = &chain->chunks[idx];
        uint64_t next_va = 0ull;
        uint32_t next_dw = 0u;
        if (!gm_native_oracle_parse_chunk(o, c->buf, c->len_dw, &next_va, &next_dw))
            return false;
        if (hop < chain->active_chunk) {
            const gm_native_gfx_ib_chunk_t *nxt = &chain->chunks[idx + 1u];
            if (next_va != nxt->gpu_va || next_dw != nxt->len_dw) {
                o->malformed_packets++;
                return false;
            }
            idx++;
        } else {
            if (next_va != 0ull) {
                o->malformed_packets++;
                return false;
            }
        }
    }
    return o->malformed_packets == 0u && o->out_of_range_regs == 0u;
}

typedef struct gm_native_oracle_metal_invariants {
    bool     passed;
    bool     has_dx_clip_space_def;     /* PA_CL_CLIP_CNTL.DX_CLIP_SPACE_DEF == 1 ([0,1] Z) */
    bool     has_vte_3d;                /* PA_CL_VTE_CNTL has scale/offset + W0 */
    bool     provoking_vertex_last;     /* PA_SU_SC_MODE_CNTL.PROVOKING_VTX_LAST */
    bool     depth_clamp_enabled;       /* ZCLIP_NEAR_DISABLE & ZCLIP_FAR_DISABLE */
    uint8_t  clip_dist_mask;            /* PA_CL_VS_OUT_CNTL[7:0] */
    bool     zero_out_of_range_regs;
    bool     zero_malformed_packets;
} gm_native_oracle_metal_invariants_t;

static inline gm_native_oracle_metal_invariants_t gm_native_oracle_check_metal_invariants(
    const gm_native_gfx_ib_oracle_t *o) {
    gm_native_oracle_metal_invariants_t inv;
    memset(&inv, 0, sizeof(inv));
    if (!o)
        return inv;

    inv.zero_out_of_range_regs = (o->out_of_range_regs == 0u);
    inv.zero_malformed_packets = (o->malformed_packets == 0u);

    uint32_t clip_cntl = 0u;
    if (gm_native_oracle_get_reg(o, GM_NATIVE_R_028810_PA_CL_CLIP_CNTL, &clip_cntl)) {
        inv.has_dx_clip_space_def = (clip_cntl & GM_NATIVE_PA_CL_CLIP_DX_CLIP_SPACE_DEF) != 0u;
        inv.depth_clamp_enabled =
            ((clip_cntl & GM_NATIVE_PA_CL_CLIP_ZCLIP_NEAR_DISABLE) != 0u) &&
            ((clip_cntl & GM_NATIVE_PA_CL_CLIP_ZCLIP_FAR_DISABLE) != 0u);
    }

    uint32_t vte_cntl = 0u;
    if (gm_native_oracle_get_reg(o, GM_NATIVE_R_028814_PA_CL_VTE_CNTL, &vte_cntl)) {
        inv.has_vte_3d = (vte_cntl & GM_NATIVE_PA_CL_VTE_DEFAULT_3D) == GM_NATIVE_PA_CL_VTE_DEFAULT_3D;
    }

    uint32_t sc_mode = 0u;
    if (gm_native_oracle_get_reg(o, GM_NATIVE_R_02881C_PA_SU_SC_MODE_CNTL, &sc_mode)) {
        inv.provoking_vertex_last = (sc_mode & GM_NATIVE_PA_SU_SC_PROVOKING_VTX_LAST) != 0u;
    }

    uint32_t vs_out = 0u;
    if (gm_native_oracle_get_reg(o, GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL, &vs_out)) {
        inv.clip_dist_mask = (uint8_t)(vs_out & 0xFFu);
    }

    inv.passed = inv.zero_out_of_range_regs &&
                 inv.zero_malformed_packets &&
                 inv.has_dx_clip_space_def &&
                 inv.has_vte_3d;
    return inv;
}

static inline size_t gm_native_oracle_format_summary(const gm_native_gfx_ib_oracle_t *o,
                                                     char *dst,
                                                     size_t dst_cap) {
    if (!o || !dst || dst_cap == 0u)
        return 0u;
    const int n = snprintf(
        dst, dst_cap,
        "chunks=%u pkts=%u regs=%u (ctx=%u sh=%u ucfg=%u redundant=%u oor=%u) "
        "pairs=(ctx=%u sh=%u ucfg=%u no_cam=%u bad_gfx11=%u) "
        "draws=(auto=%u idx=%u ind=%u idx_ind=%u) chains=%u wa_bop=%u "
        "barriers=(l0=%u ind=%u host=%u)",
        o->chunks_walked, o->packets_parsed, o->reg_count,
        o->ctx_reg_writes, o->sh_reg_writes, o->ucfg_reg_writes,
        o->redundant_reg_writes, o->out_of_range_regs,
        o->ctx_pairs_pkts, o->sh_pairs_pkts, o->ucfg_pairs_pkts,
        o->pairs_missing_reset_cam, o->forbidden_gfx11_packed_pkts,
        o->draw_auto_count, o->draw_indexed_count,
        o->draw_indirect_count, o->draw_index_indirect_count,
        o->indirect_chain_pkts, o->wa_bop_pkts,
        o->acquire_l0_pkts, o->acquire_indirect_pkts, o->acquire_host_pkts);
    return (n > 0) ? (size_t)n : 0u;
}

/* ---- Render-pass store-action IOSurface writeback decision (mirrors MTLStoreAction) ---- */
#define GM_NATIVE_STORE_ACTION_DONTCARE                       0u
#define GM_NATIVE_STORE_ACTION_STORE                          1u
#define GM_NATIVE_STORE_ACTION_MULTISAMPLE_RESOLVE            2u
#define GM_NATIVE_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE  3u
#define GM_NATIVE_STORE_ACTION_UNKNOWN                        4u
#define GM_NATIVE_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE      5u

/* True when an attachment or resolve destination with this storeAction must be
 * written back / published; DontCare and Unknown skip IOSurface writeback. */
static inline bool gm_native_store_action_writes_back(uint32_t store_action) {
    return store_action == GM_NATIVE_STORE_ACTION_STORE ||
           store_action == GM_NATIVE_STORE_ACTION_MULTISAMPLE_RESOLVE ||
           store_action == GM_NATIVE_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE ||
           store_action == GM_NATIVE_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE;
}

static inline bool gm_native_store_action_resolves(uint32_t store_action) {
    return store_action == GM_NATIVE_STORE_ACTION_MULTISAMPLE_RESOLVE ||
           store_action == GM_NATIVE_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE;
}

/* ---- Multi-subpass render-pass coalescing break decision (host-testable) ---- */

typedef struct gm_native_render_coalesce_pass_info {
    bool     is_render_pass;             /* ExecBatchKind::RenderPass */
    bool     eligible;                   /* pass may join a coalesced group */
    bool     has_mid_pass_fences;        /* mid-pass fence/barrier split */
    bool     has_fence_boundary;         /* fence wait/update boundary */
    bool     cross_wrapper_alias_hazard; /* different wrapper on same IOSurface */
    bool     resource_hazard;            /* same-resource RAW/WAW/WAR boundary */
    bool     has_task_draws;
    bool     writes_ioaccel_vram;
    uint32_t draw_count;
    uint32_t subpass_count_estimate;
} gm_native_render_coalesce_pass_info_t;

typedef struct gm_native_render_coalesce_caps {
    uint32_t max_subpasses;
    uint32_t max_draws;
    uint32_t max_ib_dwords;
    bool     enabled; /* false => GARNET_NO_RENDER_COALESCE=1 */
} gm_native_render_coalesce_caps_t;

typedef struct gm_native_render_coalesce_group_state {
    bool     open;
    uint32_t pass_count;
    uint32_t subpass_count;
    uint32_t draw_count;
    uint32_t ib_dwords;
} gm_native_render_coalesce_group_state_t;

typedef enum gm_native_render_coalesce_decision {
    GM_NATIVE_RENDER_COALESCE_START = 0,
    GM_NATIVE_RENDER_COALESCE_APPEND = 1,
    GM_NATIVE_RENDER_COALESCE_BREAK_NON_RENDER = 2,
    GM_NATIVE_RENDER_COALESCE_BREAK_INELIGIBLE = 3,
    GM_NATIVE_RENDER_COALESCE_BREAK_MID_PASS_FENCE = 4,
    GM_NATIVE_RENDER_COALESCE_BREAK_FENCE_BOUNDARY = 5,
    GM_NATIVE_RENDER_COALESCE_BREAK_ALIAS_HAZARD = 6,
    GM_NATIVE_RENDER_COALESCE_BREAK_CAP_SUBPASSES = 7,
    GM_NATIVE_RENDER_COALESCE_BREAK_CAP_DRAWS = 8,
    GM_NATIVE_RENDER_COALESCE_BREAK_CAP_IB_DWORDS = 9,
    GM_NATIVE_RENDER_COALESCE_DISABLED = 10,
} gm_native_render_coalesce_decision_t;

#define GM_NATIVE_COALESCE_MAX_SUBPASSES 16u
#define GM_NATIVE_COALESCE_MAX_DRAWS     1024u
#define GM_NATIVE_COALESCE_MAX_IB_DWORDS (96u * 1024u)

static inline bool gm_native_render_coalesce_env_disabled(const char *env) {
    return env != NULL && env[0] == '1' && env[1] == '\0';
}

/* Conservative per-pass PM4 dword estimate: base + per-subpass setup + per-draw. */
static inline uint32_t gm_native_render_coalesce_pass_ib_dwords(uint32_t subpasses,
                                                                uint32_t draws) {
    return 2048u + subpasses * 768u + draws * 160u;
}

static inline gm_native_render_coalesce_caps_t
gm_native_render_coalesce_default_caps(bool enabled) {
    gm_native_render_coalesce_caps_t caps;
    caps.max_subpasses = GM_NATIVE_COALESCE_MAX_SUBPASSES;
    caps.max_draws = GM_NATIVE_COALESCE_MAX_DRAWS;
    caps.max_ib_dwords = GM_NATIVE_COALESCE_MAX_IB_DWORDS;
    caps.enabled = enabled;
    return caps;
}

static inline void gm_native_render_coalesce_reset(
    gm_native_render_coalesce_group_state_t *group) {
    if (!group)
        return;
    memset(group, 0, sizeof(*group));
}

static inline gm_native_render_coalesce_decision_t
gm_native_render_coalesce_decide(const gm_native_render_coalesce_group_state_t *group,
                                 const gm_native_render_coalesce_pass_info_t *pass,
                                 const gm_native_render_coalesce_caps_t *caps) {
    if (!caps || !caps->enabled)
        return GM_NATIVE_RENDER_COALESCE_DISABLED;
    if (!pass)
        return GM_NATIVE_RENDER_COALESCE_BREAK_INELIGIBLE;
    if (!pass->is_render_pass)
        return GM_NATIVE_RENDER_COALESCE_BREAK_NON_RENDER;
    if (pass->has_mid_pass_fences)
        return GM_NATIVE_RENDER_COALESCE_BREAK_MID_PASS_FENCE;
    if (pass->has_fence_boundary)
        return GM_NATIVE_RENDER_COALESCE_BREAK_FENCE_BOUNDARY;
    if (!pass->eligible)
        return GM_NATIVE_RENDER_COALESCE_BREAK_INELIGIBLE;
    if (pass->cross_wrapper_alias_hazard)
        return GM_NATIVE_RENDER_COALESCE_BREAK_ALIAS_HAZARD;
    if (pass->resource_hazard)
        return GM_NATIVE_RENDER_COALESCE_BREAK_ALIAS_HAZARD;
    if (!group || !group->open)
        return GM_NATIVE_RENDER_COALESCE_START;
    const uint32_t pass_ib = gm_native_render_coalesce_pass_ib_dwords(
        pass->subpass_count_estimate, pass->draw_count);
    if (group->subpass_count + pass->subpass_count_estimate > caps->max_subpasses)
        return GM_NATIVE_RENDER_COALESCE_BREAK_CAP_SUBPASSES;
    if (group->draw_count + pass->draw_count > caps->max_draws)
        return GM_NATIVE_RENDER_COALESCE_BREAK_CAP_DRAWS;
    if (group->ib_dwords + pass_ib > caps->max_ib_dwords)
        return GM_NATIVE_RENDER_COALESCE_BREAK_CAP_IB_DWORDS;
    return GM_NATIVE_RENDER_COALESCE_APPEND;
}

static inline void
gm_native_render_coalesce_accept(gm_native_render_coalesce_group_state_t *group,
                                 const gm_native_render_coalesce_pass_info_t *pass) {
    if (!group || !pass)
        return;
    const uint32_t pass_ib = gm_native_render_coalesce_pass_ib_dwords(
        pass->subpass_count_estimate, pass->draw_count);
    if (!group->open) {
        group->open = true;
        group->pass_count = 1u;
        group->subpass_count = pass->subpass_count_estimate;
        group->draw_count = pass->draw_count;
        group->ib_dwords = pass_ib;
        return;
    }
    group->pass_count++;
    group->subpass_count += pass->subpass_count_estimate;
    group->draw_count += pass->draw_count;
    group->ib_dwords += pass_ib;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_GFX_PURE_H */
