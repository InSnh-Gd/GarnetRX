// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_gfx.h + amdgpu_gfx_registers.h) with Garnet GC 12.0.0 /
// 12.0.1 Linux v6.17 golden settings and multi-SKU fallback geometry.

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"

namespace amdgpu {

// Read-only GC diagnostic registers & base indices (gc_12_0_0_offset.h).
constexpr int kGFXRegBaseIdx_GRBM_STATUS = 0;

namespace GFXRegsRO {
    constexpr uint32_t GRBM_STATUS = 0x0DA4u;

    struct StateReg {
        const char *name;
        uint32_t    reg;
        int         baseIdx;
    };

    // What the graphics engine is doing (gc_12_0_0_offset.h). Reading has no side effect.
    constexpr StateReg kStateRegs[] = {
        { "GRBM_STATUS",          0x0DA4u, 0 }, { "GRBM_STATUS2",         0x0DA2u, 0 },
        { "GRBM_STATUS3",         0x0DA7u, 0 }, { "GRBM_STATUS_SE0",      0x0DA5u, 0 },
        { "GRBM_STATUS_SE1",      0x0DA6u, 0 }, { "GRBM_STATUS_SE2",      0x0DAEu, 0 },
        { "GRBM_STATUS_SE3",      0x0DAFu, 0 }, { "CP_STAT",              0x0F40u, 0 },
        { "CP_STALLED_STAT1",     0x0F3Du, 0 }, { "CP_STALLED_STAT2",     0x0F3Eu, 0 },
        { "CP_STALLED_STAT3",     0x0F3Cu, 0 }, { "CP_BUSY_STAT",         0x0F3Fu, 0 },
        { "CP_CPC_STATUS",        0x0E24u, 0 }, { "CP_CPC_BUSY_STAT",     0x0E25u, 0 },
        { "CP_CPC_STALLED_STAT1", 0x0E26u, 0 }, { "CP_CPF_STATUS",        0x0E27u, 0 },
        { "CP_CPF_BUSY_STAT",     0x0E28u, 0 }, { "CP_CPF_STALLED_STAT1", 0x0E29u, 0 },
        { "CP_GFX_ERROR",         0x1DDBu, 0 }, { "CP_RB0_RPTR",          0x0F60u, 0 },
        { "CP_IB1_BASE_LO",       0x20CCu, 1 }, { "CP_IB1_BASE_HI",       0x20CDu, 1 },
        { "CP_IB1_BUFSZ",         0x20CEu, 1 }, { "CP_IB1_CMD_BUFSZ",     0x20C0u, 1 },
        { "CP_IB2_BASE_LO",       0x20CFu, 1 }, { "CP_IB2_BASE_HI",       0x20D0u, 1 },
        { "CP_IB2_BUFSZ",         0x20D1u, 1 }, { "CP_IB2_CMD_BUFSZ",     0x20C1u, 1 },
        { "CPG_UTCL1_STATUS",     0x1F54u, 0 }, { "CPC_UTCL1_STATUS",     0x1F55u, 0 },
        { "CPF_UTCL1_STATUS",     0x1F56u, 0 }, { "SQG_STATUS",           0x10A4u, 0 },
    };

    // Each read returns the next of the last eight packet headers.
    constexpr uint32_t CP_ME_HEADER_DUMP  = 0x0F41u; // BASE_IDX 0
    constexpr uint32_t CP_PFP_HEADER_DUMP = 0x0F42u; // BASE_IDX 0
    constexpr uint32_t kHeaderDumpReads   = 8u;
}

// GC register offsets & segment base indices (gc_12_0_0_offset.h).
namespace GFXRegs {
    constexpr uint32_t GRBM_CNTL                   = 0x0DA0u; // BASE_IDX 0
    constexpr uint32_t GRBM_GFX_CNTL               = 0x0900u; // BASE_IDX 1
    constexpr uint32_t GRBM_GFX_INDEX              = 0x2200u; // BASE_IDX 1
    constexpr uint32_t SH_MEM_BASES                = 0x09E3u; // BASE_IDX 1
    constexpr uint32_t SH_MEM_CONFIG               = 0x09E4u; // BASE_IDX 1
    constexpr uint32_t SQ_SHADER_TBA_LO            = 0x09E6u; // BASE_IDX 1
    constexpr uint32_t SQ_SHADER_TBA_HI            = 0x09E7u; // BASE_IDX 1
    constexpr uint32_t SQ_CMD                      = 0x111Bu; // BASE_IDX 0
    constexpr uint32_t SPI_GDBG_PER_VMID_CNTL      = 0x1F72u; // BASE_IDX 0
    constexpr uint32_t CC_RB_BACKEND_DISABLE       = 0x13DDu; // BASE_IDX 0
    constexpr uint32_t CC_GC_SHADER_ARRAY_CONFIG   = 0x100Fu; // BASE_IDX 0
    constexpr uint32_t GRBM_CC_GC_SA_UNIT_DISABLE  = 0x0FE9u; // BASE_IDX 0
    constexpr uint32_t GC_USER_SHADER_ARRAY_CONFIG = 0x5B90u; // BASE_IDX 1
    constexpr uint32_t GRBM_GC_USER_SA_UNIT_DISABLE= 0x5B92u; // BASE_IDX 1
    constexpr uint32_t GC_USER_RB_BACKEND_DISABLE  = 0x5B94u; // BASE_IDX 1
    constexpr uint32_t GB_ADDR_CONFIG              = 0x13DEu; // BASE_IDX 0

    // Golden-settings targets (gc_12_0_0_offset.h).
    constexpr uint32_t DB_MEM_CONFIG               = 0x13D2u; // BASE_IDX 0
    constexpr uint32_t CB_HW_CONTROL_1             = 0x1425u; // BASE_IDX 0
    constexpr uint32_t GL2C_CTRL5                  = 0x2E19u; // BASE_IDX 1
}

namespace GFXRegBaseIdx {
    constexpr int GRBM_CNTL                   = 0;
    constexpr int GRBM_GFX_CNTL               = 1;
    constexpr int GRBM_GFX_INDEX              = 1;
    constexpr int SH_MEM_BASES                = 1;
    constexpr int SH_MEM_CONFIG               = 1;
    constexpr int SQ_SHADER_TBA_LO            = 1;
    constexpr int SQ_SHADER_TBA_HI            = 1;
    constexpr int SQ_CMD                      = 0;
    constexpr int SPI_GDBG_PER_VMID_CNTL      = 0;
    constexpr int CC_RB_BACKEND_DISABLE       = 0;
    constexpr int CC_GC_SHADER_ARRAY_CONFIG   = 0;
    constexpr int GRBM_CC_GC_SA_UNIT_DISABLE  = 0;
    constexpr int GC_USER_SHADER_ARRAY_CONFIG = 1;
    constexpr int GRBM_GC_USER_SA_UNIT_DISABLE= 1;
    constexpr int GC_USER_RB_BACKEND_DISABLE  = 1;
    constexpr int GB_ADDR_CONFIG              = 0;
    constexpr int DB_MEM_CONFIG               = 0;
    constexpr int CB_HW_CONTROL_1             = 0;
    constexpr int GL2C_CTRL5                  = 1;
}

#ifndef GRBM_GFX_CNTL__PIPEID__SHIFT
#define GRBM_GFX_CNTL__PIPEID__SHIFT  0x0
#define GRBM_GFX_CNTL__PIPEID_MASK    0x00000003
#define GRBM_GFX_CNTL__MEID__SHIFT    0x2
#define GRBM_GFX_CNTL__MEID_MASK      0x0000000C
#define GRBM_GFX_CNTL__VMID__SHIFT    0x4
#define GRBM_GFX_CNTL__VMID_MASK      0x000000F0
#define GRBM_GFX_CNTL__QUEUEID__SHIFT 0x8
#define GRBM_GFX_CNTL__QUEUEID_MASK   0x00000700
#endif

#define GRBM_GFX_INDEX__INSTANCE_INDEX__SHIFT             0x0
#define GRBM_GFX_INDEX__INSTANCE_INDEX_MASK               0x0000007F
#define GRBM_GFX_INDEX__SA_INDEX__SHIFT                   0x8
#define GRBM_GFX_INDEX__SA_INDEX_MASK                     0x00000300
#define GRBM_GFX_INDEX__SE_INDEX__SHIFT                   0x10
#define GRBM_GFX_INDEX__SE_INDEX_MASK                     0x000F0000
#define GRBM_GFX_INDEX__SA_BROADCAST_WRITES__SHIFT        0x1D
#define GRBM_GFX_INDEX__SA_BROADCAST_WRITES_MASK          0x20000000
#define GRBM_GFX_INDEX__INSTANCE_BROADCAST_WRITES__SHIFT  0x1E
#define GRBM_GFX_INDEX__INSTANCE_BROADCAST_WRITES_MASK    0x40000000
#define GRBM_GFX_INDEX__SE_BROADCAST_WRITES__SHIFT        0x1F
#define GRBM_GFX_INDEX__SE_BROADCAST_WRITES_MASK          0x80000000

#define SH_MEM_BASES__PRIVATE_BASE__SHIFT 0x0
#define SH_MEM_BASES__PRIVATE_BASE_MASK   0x0000FFFF
#define SH_MEM_BASES__SHARED_BASE__SHIFT  0x10
#define SH_MEM_BASES__SHARED_BASE_MASK    0xFFFF0000

#define SPI_GDBG_PER_VMID_CNTL__STALL_VMID__SHIFT 0x0
#define SPI_GDBG_PER_VMID_CNTL__STALL_VMID_MASK   0x00000001
#define SPI_GDBG_PER_VMID_CNTL__TRAP_EN__SHIFT    0x3
#define SPI_GDBG_PER_VMID_CNTL__TRAP_EN_MASK      0x00000008

#define SQ_SHADER_TBA_HI__TRAP_EN__SHIFT          0x1F
#define SQ_SHADER_TBA_HI__TRAP_EN_MASK            0x80000000u

#define SQ_CMD__CMD__SHIFT                        0x0
#define SQ_CMD__CMD_MASK                          0x00000007u
#define SQ_CMD__MODE__SHIFT                       0x4
#define SQ_CMD__MODE_MASK                         0x00000030u
#define SQ_CMD__CHECK_VMID__SHIFT                 0x7
#define SQ_CMD__CHECK_VMID_MASK                   0x00000080u
#define SQ_CMD__DATA__SHIFT                       0x8
#define SQ_CMD__DATA_MASK                         0x0FFFFF00u
#define SQ_CMD__VM_ID__SHIFT                      0x1C
#define SQ_CMD__VM_ID_MASK                        0xF0000000u
constexpr uint32_t kSQ_CMD_TRAP = 5u;

#define GB_ADDR_CONFIG__NUM_PIPES__SHIFT            0x0
#define GB_ADDR_CONFIG__NUM_PIPES_MASK              0x00000007
#define GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE__SHIFT 0x3
#define GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE_MASK   0x00000038
#define GB_ADDR_CONFIG__MAX_COMPRESSED_FRAGS__SHIFT 0x6
#define GB_ADDR_CONFIG__MAX_COMPRESSED_FRAGS_MASK   0x000000C0
#define GB_ADDR_CONFIG__NUM_PKRS__SHIFT             0x8
#define GB_ADDR_CONFIG__NUM_PKRS_MASK               0x00000700
#define GB_ADDR_CONFIG__NUM_SHADER_ENGINES__SHIFT   0x13
#define GB_ADDR_CONFIG__NUM_SHADER_ENGINES_MASK     0x00780000
#define GB_ADDR_CONFIG__NUM_RB_PER_SE__SHIFT        0x1A
#define GB_ADDR_CONFIG__NUM_RB_PER_SE_MASK          0x0C000000

#define CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS__SHIFT  0x10
#define CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS_MASK    0xFFFF0000
#define GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT    0x8
#define GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE_MASK      0x00FFFF00
#define CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT    0x4
#define CC_RB_BACKEND_DISABLE__BACKEND_DISABLE_MASK      0x000000F0

constexpr uint32_t kGRBM_CNTL_READ_TIMEOUT_MASK  = 0x00000FFFu;
constexpr uint32_t kGRBM_CNTL_READ_TIMEOUT_VALUE = 0x000000FFu;
constexpr uint32_t kDefaultSHMemConfig           = 0x0000C00Cu;

struct GFXConfig {
    bool     inited                   = false;
    uint32_t gb_addr_config_raw       = 0;
    uint32_t num_pipes                = 0;
    uint32_t num_shader_engines       = 0;
    uint32_t num_rb_per_se            = 0;
    uint32_t num_pkrs                 = 0;
    uint32_t pipe_interleave_size     = 0;
    uint32_t max_compressed_frags     = 0;

    uint32_t max_shader_engines       = 0;
    uint32_t max_sh_per_se            = 0;
    uint32_t max_backends_per_se      = 0;
    uint32_t max_cu_per_sh            = 0;
    uint32_t max_hw_contexts          = 0;
    uint32_t wave_front_size          = 0;
    uint32_t max_waves_per_simd       = 0;
    uint32_t max_scratch_slots_per_cu = 0;
    uint32_t max_scratch_waves_per_cu = 0;
    uint32_t lds_size_bytes           = 0;

    uint32_t active_rb_bitmap         = 0;
    uint32_t num_rbs                  = 0;
    uint32_t active_cu_bitmap[4][2]   = {};
    uint32_t num_active_cus           = 0;
};

struct GFXSpecSnapshot {
    uint32_t header = 0;
    uint32_t max_shader_engines = 0, max_sh_per_se = 0, max_backends_per_se = 0, max_cu_per_sh = 0;
    uint32_t wave_front_size = 0, max_waves_per_simd = 0, max_scratch_slots_per_cu = 0, lds_size_bytes = 0;
    uint32_t num_active_cus = 0, active_cu_bitmap[8] = {};
    uint32_t sa_active_bitmap = 0, sa_disable_cc = 0, sa_disable_user = 0;
    uint32_t rb_active_bitmap = 0, num_rbs = 0;
    uint32_t sh_mem_config = 0, sh_mem_bases = 0;
    uint32_t cc_shader_array_config = 0, gc_user_shader_array_config = 0;
    uint32_t grbm_gfx_cntl = 0;
    uint32_t reserved[4] = {};
};

constexpr uint32_t kGFX_MQDPageBytes     = 4096u;
constexpr uint32_t kGFX_KIQ_DoorbellIndex = 0x21u;
constexpr uint32_t kGFX_KCQ_DoorbellBase  = 0x30u;
constexpr uint32_t kGFX_KGQ_DoorbellIndex = 0x22u;

namespace ComputeMqdOff {
    constexpr uint32_t header                         = 0;
    constexpr uint32_t compute_pipelinestat_enable    = 11;
    constexpr uint32_t compute_static_thread_mgmt_se0 = 23;
    constexpr uint32_t compute_static_thread_mgmt_se1 = 24;
    constexpr uint32_t compute_static_thread_mgmt_se2 = 26;
    constexpr uint32_t compute_static_thread_mgmt_se3 = 27;
    constexpr uint32_t compute_misc_reserved          = 32;
    constexpr uint32_t cp_mqd_base_addr_lo            = 128;
    constexpr uint32_t cp_mqd_base_addr_hi            = 129;
    constexpr uint32_t cp_hqd_active                  = 130;
    constexpr uint32_t cp_hqd_vmid                    = 131;
    constexpr uint32_t cp_hqd_persistent_state        = 132;
    constexpr uint32_t cp_hqd_pipe_priority           = 133;
    constexpr uint32_t cp_hqd_queue_priority          = 134;
    constexpr uint32_t cp_hqd_quantum                 = 135;
    constexpr uint32_t cp_hqd_pq_base_lo              = 136;
    constexpr uint32_t cp_hqd_pq_base_hi              = 137;
    constexpr uint32_t cp_hqd_pq_rptr                 = 138;
    constexpr uint32_t cp_hqd_pq_rptr_report_addr_lo  = 139;
    constexpr uint32_t cp_hqd_pq_rptr_report_addr_hi  = 140;
    constexpr uint32_t cp_hqd_pq_wptr_poll_addr_lo    = 141;
    constexpr uint32_t cp_hqd_pq_wptr_poll_addr_hi    = 142;
    constexpr uint32_t cp_hqd_pq_doorbell_control     = 143;
    constexpr uint32_t cp_hqd_pq_control              = 145;
    constexpr uint32_t cp_hqd_ib_control              = 149;
    constexpr uint32_t cp_hqd_iq_timer                = 150;
    constexpr uint32_t cp_mqd_control                 = 162;
    constexpr uint32_t cp_hqd_eop_base_addr_lo        = 165;
    constexpr uint32_t cp_hqd_eop_base_addr_hi        = 166;
    constexpr uint32_t cp_hqd_eop_control             = 167;
    constexpr uint32_t cp_hqd_dequeue_request         = 172;
    constexpr uint32_t cp_hqd_pq_wptr_lo              = 182;
    constexpr uint32_t cp_hqd_pq_wptr_hi              = 183;
    constexpr uint32_t reserved_184                   = 184;
}

namespace GfxMqdOff {
    constexpr uint32_t shadow_base_lo            = 0;
    constexpr uint32_t shadow_base_hi            = 1;
    constexpr uint32_t fw_work_area_base_lo      = 4;
    constexpr uint32_t fw_work_area_base_hi      = 5;
    constexpr uint32_t cp_mqd_base_addr          = 128;
    constexpr uint32_t cp_mqd_base_addr_hi       = 129;
    constexpr uint32_t cp_gfx_hqd_active         = 130;
    constexpr uint32_t cp_gfx_hqd_vmid           = 131;
    constexpr uint32_t cp_gfx_hqd_queue_priority = 134;
    constexpr uint32_t cp_gfx_hqd_quantum        = 135;
    constexpr uint32_t cp_gfx_hqd_base           = 136;
    constexpr uint32_t cp_gfx_hqd_base_hi        = 137;
    constexpr uint32_t cp_gfx_hqd_rptr           = 138;
    constexpr uint32_t cp_gfx_hqd_rptr_addr      = 139;
    constexpr uint32_t cp_gfx_hqd_rptr_addr_hi   = 140;
    constexpr uint32_t cp_rb_wptr_poll_addr_lo   = 141;
    constexpr uint32_t cp_rb_wptr_poll_addr_hi   = 142;
    constexpr uint32_t cp_rb_doorbell_control    = 143;
    constexpr uint32_t cp_gfx_hqd_cntl           = 145;
    constexpr uint32_t cp_gfx_hqd_wptr           = 149;
    constexpr uint32_t cp_gfx_hqd_wptr_hi        = 150;
    constexpr uint32_t cp_gfx_mqd_control        = 162;
}

constexpr uint32_t kRegCP_GFX_HQD_CNTL_DEFAULT            = 0x00A00000u;
constexpr uint32_t kRegCP_GFX_MQD_CONTROL_DEFAULT         = 0x00000100u;
constexpr uint32_t kRegCP_GFX_HQD_QUANTUM_DEFAULT         = 0x00000A01u;
constexpr uint32_t kRegCP_GFX_HQD_QUEUE_PRIORITY_DEFAULT  = 0x00000000u;
constexpr uint32_t kRegCP_GFX_HQD_RPTR_DEFAULT            = 0x00000000u;
constexpr uint32_t kRegCP_GFX_HQD_VMID_DEFAULT            = 0x00000000u;
constexpr uint32_t kRegCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT = 0x00000000u;
constexpr uint32_t kRegCP_HQD_IB_CONTROL_DEFAULT          = 0x00300000u;
constexpr uint32_t kRegCP_HQD_PQ_RPTR_DEFAULT             = 0x00000000u;

#define CP_GFX_HQD_CNTL__RB_BUFSZ__SHIFT                 0x0
#define CP_GFX_HQD_CNTL__RB_BUFSZ_MASK                   0x0000003F
#define CP_GFX_HQD_CNTL__RB_BLKSZ__SHIFT                 0x8
#define CP_GFX_HQD_CNTL__RB_BLKSZ_MASK                   0x00003F00
#define CP_GFX_HQD_CNTL__TMZ_MATCH__SHIFT                0x7
#define CP_GFX_HQD_CNTL__TMZ_MATCH_MASK                  0x00000080
#define CP_GFX_HQD_CNTL__RB_NON_PRIV__SHIFT              0xF
#define CP_GFX_HQD_CNTL__RB_NON_PRIV_MASK                0x00008000

#define CP_GFX_MQD_CONTROL__VMID__SHIFT                  0x0
#define CP_GFX_MQD_CONTROL__VMID_MASK                    0x0000000F
#define CP_GFX_MQD_CONTROL__PRIV_STATE__SHIFT            0x8
#define CP_GFX_MQD_CONTROL__PRIV_STATE_MASK              0x00000100
#define CP_GFX_MQD_CONTROL__CACHE_POLICY__SHIFT          0x18
#define CP_GFX_MQD_CONTROL__CACHE_POLICY_MASK            0x03000000

#define CP_GFX_HQD_VMID__VMID__SHIFT                     0x0
#define CP_GFX_HQD_VMID__VMID_MASK                       0x0000000F
#define CP_GFX_HQD_QUEUE_PRIORITY__PRIORITY_LEVEL__SHIFT 0x0
#define CP_GFX_HQD_QUEUE_PRIORITY__PRIORITY_LEVEL_MASK   0x0000000F
#define CP_GFX_HQD_QUANTUM__QUANTUM_EN__SHIFT            0x0
#define CP_GFX_HQD_QUANTUM__QUANTUM_EN_MASK              0x00000001

#ifndef CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT 0x2
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_OFFSET_MASK   0x0FFFFFFC
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN__SHIFT     0x1E
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN_MASK       0x40000000
#endif
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_SOURCE__SHIFT 0x1C
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_SOURCE_MASK   0x10000000
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_HIT__SHIFT    0x1F
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_HIT_MASK      0x80000000

#ifndef CP_HQD_PERSISTENT_STATE__PRELOAD_SIZE__SHIFT
#define CP_HQD_PERSISTENT_STATE__PRELOAD_SIZE__SHIFT 0x8
#define CP_HQD_PERSISTENT_STATE__PRELOAD_SIZE_MASK   0x0003FF00
#endif
#define CP_HQD_IB_CONTROL__MIN_IB_AVAIL_SIZE__SHIFT  0x14
#define CP_HQD_IB_CONTROL__MIN_IB_AVAIL_SIZE_MASK    0x00300000

#ifndef CP_HQD_PQ_CONTROL__QUEUE_SIZE__SHIFT
#define CP_HQD_PQ_CONTROL__QUEUE_SIZE__SHIFT      0x0
#define CP_HQD_PQ_CONTROL__QUEUE_SIZE_MASK        0x0000003F
#define CP_HQD_PQ_CONTROL__RPTR_BLOCK_SIZE__SHIFT 0x8
#define CP_HQD_PQ_CONTROL__RPTR_BLOCK_SIZE_MASK   0x00003F00
#define CP_HQD_PQ_CONTROL__NO_UPDATE_RPTR__SHIFT  0x1B
#define CP_HQD_PQ_CONTROL__NO_UPDATE_RPTR_MASK    0x08000000
#define CP_HQD_PQ_CONTROL__UNORD_DISPATCH__SHIFT  0x1C
#define CP_HQD_PQ_CONTROL__UNORD_DISPATCH_MASK    0x10000000
#define CP_HQD_PQ_CONTROL__TUNNEL_DISPATCH__SHIFT 0x1D
#define CP_HQD_PQ_CONTROL__TUNNEL_DISPATCH_MASK   0x20000000
#define CP_HQD_PQ_CONTROL__PRIV_STATE__SHIFT      0x1E
#define CP_HQD_PQ_CONTROL__PRIV_STATE_MASK        0x40000000
#define CP_HQD_PQ_CONTROL__KMD_QUEUE__SHIFT       0x1F
#define CP_HQD_PQ_CONTROL__KMD_QUEUE_MASK         0x80000000
#endif
#define CP_HQD_PQ_CONTROL__TMZ__SHIFT             0x16
#define CP_HQD_PQ_CONTROL__TMZ_MASK               0x00400000
#define CP_HQD_EOP_CONTROL__EOP_SIZE__SHIFT       0x0
#define CP_HQD_EOP_CONTROL__EOP_SIZE_MASK         0x0000003F

#ifndef CP_HQD_VMID__VMID__SHIFT
#define CP_HQD_VMID__VMID__SHIFT  0x0
#define CP_HQD_VMID__VMID_MASK    0x0000000F
#endif
#ifndef CP_MQD_CONTROL__VMID__SHIFT
#define CP_MQD_CONTROL__VMID__SHIFT 0x0
#define CP_MQD_CONTROL__VMID_MASK   0x0000000F
#endif

struct GFXMqdProps {
    uint64_t mqd_gpu_addr      = 0;
    uint64_t hqd_base_gpu_addr = 0;
    uint64_t rptr_gpu_addr     = 0;
    uint64_t wptr_gpu_addr     = 0;
    uint64_t eop_gpu_addr      = 0;
    uint32_t queue_size_bytes  = 0;
    uint32_t eop_size_bytes    = 0;
    uint32_t doorbell_index    = 0;
    bool     use_doorbell      = false;
    bool     kernel_queue      = false;
};

kern_return_t gfx_gpu_early_init(const DeviceContext &dev, GFXConfig &cfg);
kern_return_t gfx_get_gb_addr_config(const DeviceContext &dev, GFXConfig &cfg);
kern_return_t gfx_setup_rb(const DeviceContext &dev, GFXConfig &cfg);
kern_return_t gfx_get_cu_info(const DeviceContext &dev, GFXConfig &cfg);
kern_return_t gfx_init_compute_vmid(const DeviceContext &dev);
bool gfx_sq_trap_boot_enabled();
kern_return_t gfx_program_sq_trap_vmids(const DeviceContext &dev, bool enabled, uint64_t tbaVa);
kern_return_t gfx_constants_init(const DeviceContext &dev, GFXConfig &cfg);
kern_return_t gfx_constants_init(const DeviceContext &dev);

} // namespace amdgpu
