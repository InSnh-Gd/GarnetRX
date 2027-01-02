// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_mes.h, amdgpu_mes_packets.h, amdgpu_mes_registers.h,
//  amdgpu_mes_resources.h) and adapted for Garnet IOKit kernel execution.
// Hardware definitions follow official AMD MIT headers (mes_v12_api_def.h,
// gc_12_0_0_offset.h, gc_12_0_0_sh_mask.h, v12_structs.h).

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "amdgpu_gfx.h"
#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"
#include "amdgpu_vram.h"

namespace amdgpu {

struct GMCContext;
struct PSPContext;

constexpr uint32_t kMaxMESPipes      = 2u;     // SCHED (0) + KIQ (1)
constexpr uint32_t kMES_EOP_SIZE     = 2048u;
constexpr uint32_t kMES_MQD_SIZE     = 4096u;
constexpr uint32_t kMES_RING_SIZE    = 64u * 1024u;
constexpr uint32_t kMES_CMD_BUF_SIZE = 16u * 1024u;
constexpr bool     kEnableUniMES     = true;

constexpr uint32_t kMES_API_FRAME_DWORDS  = 64u;
constexpr uint32_t kMES_API_TYPE_SCHEDULER = 1u;

constexpr uint32_t kMES_VERSION_MASK               = 0x00000FFFu;
constexpr uint32_t kMES_Resource1Bytes             = 4096u;
constexpr uint32_t kMES_HwResources1MinSchedVersion = 0x4bu;
constexpr uint32_t kMES_RemoveAfterResetMinVersion = 0x5au;
constexpr uint32_t kMES_OversubTimerMinVersion     = 0x8bu;
constexpr uint32_t kMES_SchCtxBytes                = 4096u;
constexpr uint32_t kMES_StatusFenceBytes           = 4096u;
constexpr uint32_t kMES_PriorityLevels             = 5u;
constexpr uint32_t kMES_AggregatedDoorbellsBase    = 0x340u;
constexpr uint32_t kMES_EnableMaxAttempts          = 3u;

inline constexpr bool mes_instr_pntr_running(uint32_t pc) {
    return pc > 1u && pc != 0xFFFFFFFFu;
}

enum class MESPipe : uint32_t {
    Sched = 0,
    KIQ   = 1,
};

namespace MESSchOp {
constexpr uint32_t SET_HW_RSRC               = 0;
constexpr uint32_t SET_SCHEDULING_CONFIG     = 1;
constexpr uint32_t ADD_QUEUE                 = 2;
constexpr uint32_t REMOVE_QUEUE              = 3;
constexpr uint32_t RESET                     = 8;
constexpr uint32_t QUERY_SCHEDULER_STATUS    = 11;
constexpr uint32_t SET_HW_RSRC_1             = 19;
} // namespace MESSchOp

namespace MESRegs {
struct Register {
    uint32_t offset;
    uint32_t baseIndex;
};

constexpr Register GRBM_GFX_CNTL               = {0x0900, 1};
constexpr Register CP_MES_PRGRM_CNTR_START     = {0x2800, 1};
constexpr Register CP_MES_INTR_ROUTINE_START   = {0x2801, 1};
constexpr Register CP_MES_CNTL                 = {0x2807, 1};
constexpr Register CP_MES_PIPE0_PRIORITY       = {0x2809, 1};
constexpr Register CP_MES_INSTR_PNTR           = {0x2813, 1};
constexpr Register CP_MES_MSCRATCH_HI          = {0x2814, 1};
constexpr Register CP_MES_MSCRATCH_LO          = {0x2815, 1};
constexpr Register CP_MES_PRGRM_CNTR_START_HI  = {0x289d, 1};
constexpr Register CP_MES_IC_BASE_LO           = {0x5850, 1};
constexpr Register CP_MES_IC_BASE_HI           = {0x5851, 1};
constexpr Register CP_MES_DC_BASE_LO           = {0x5854, 1};
constexpr Register CP_MES_DC_BASE_HI           = {0x5855, 1};

constexpr Register CP_MQD_BASE_ADDR            = {0x1fa9, 0};
constexpr Register CP_MQD_BASE_ADDR_HI         = {0x1faa, 0};
constexpr Register CP_VMID_RESET               = {0x1e53, 0}; // [15:0] VMIDs, [23:16] pipe 0 queues
constexpr Register CP_GFX_HPD_STATUS0          = {0x1e72, 0}; // [4:0] QUEUE_STATE, [7:5] MAPPED_QUEUE
constexpr Register CP_GFX_INDEX_MUTEX          = {0x1e78, 0}; // [0] REQUEST, [3:1] CLIENTID
constexpr Register CP_GFX_HQD_ACTIVE           = {0x1e80, 0};
constexpr Register CP_GFX_HQD_VMID             = {0x1e81, 0};
constexpr Register CP_GFX_HQD_RPTR             = {0x1e88, 0};
constexpr Register CP_RB_DOORBELL_CONTROL      = {0x1e8d, 0};
constexpr Register SPI_COMPUTE_QUEUE_RESET     = {0x1f73, 0};
constexpr Register CP_HQD_ACTIVE               = {0x1fab, 0};
constexpr Register CP_HQD_VMID                 = {0x1fac, 0};
constexpr Register CP_HQD_PERSISTENT_STATE     = {0x1fad, 0};
constexpr Register CP_HQD_PQ_BASE              = {0x1fb1, 0};
constexpr Register CP_HQD_PQ_BASE_HI           = {0x1fb2, 0};
constexpr Register CP_HQD_PQ_RPTR              = {0x1fb3, 0};
constexpr Register CP_HQD_PQ_RPTR_REPORT_ADDR  = {0x1fb4, 0};
constexpr Register CP_HQD_PQ_RPTR_REPORT_ADDR_HI = {0x1fb5, 0};
constexpr Register CP_HQD_PQ_WPTR_POLL_ADDR    = {0x1fb6, 0};
constexpr Register CP_HQD_PQ_WPTR_POLL_ADDR_HI = {0x1fb7, 0};
constexpr Register CP_HQD_PQ_DOORBELL_CONTROL  = {0x1fb8, 0};
constexpr Register CP_HQD_DEQUEUE_REQUEST      = {0x1fc1, 0};
constexpr Register CP_HQD_PQ_CONTROL           = {0x1fba, 0};
constexpr Register CP_MQD_CONTROL              = {0x1fcb, 0};
constexpr Register CP_HQD_EOP_BASE_ADDR        = {0x1fce, 0};
constexpr Register CP_HQD_EOP_BASE_ADDR_HI     = {0x1fcf, 0};
constexpr Register CP_HQD_EOP_CONTROL          = {0x1fd0, 0};
constexpr Register CP_HQD_PQ_WPTR_LO           = {0x1fdf, 0};
constexpr Register CP_HQD_PQ_WPTR_HI           = {0x1fe0, 0};
constexpr Register CP_HQD_GFX_CONTROL          = {0x1e9f, 0};

constexpr Register CP_UNMAPPED_DOORBELL        = {0x0880, 1};
constexpr Register CP_MES_DOORBELL_CONTROL1    = {0x283c, 1};
constexpr Register CP_MES_DOORBELL_CONTROL2    = {0x283d, 1};
constexpr Register CP_MES_DOORBELL_CONTROL3    = {0x283e, 1};
constexpr Register CP_MES_DOORBELL_CONTROL4    = {0x283f, 1};
constexpr Register CP_MES_DOORBELL_CONTROL5    = {0x2840, 1};
constexpr Register RLC_CP_SCHEDULERS           = {0x098a, 1};
constexpr Register CP_MES_GP3_LO               = {0x2849, 1};

constexpr Register GCVM_L2_PROTECTION_FAULT_STATUS_LO32 = {0x15d0, 0};
constexpr Register GCVM_L2_PROTECTION_FAULT_STATUS_HI32 = {0x15d1, 0};
constexpr Register GCVM_L2_PROTECTION_FAULT_ADDR_LO32   = {0x15d2, 0};
constexpr Register GCVM_L2_PROTECTION_FAULT_ADDR_HI32   = {0x15d3, 0};
} // namespace MESRegs

// ComputeMqdOff is provided by amdgpu_gfx.h.

#ifndef CP_UNMAPPED_DOORBELL__ENABLE__SHIFT
#define CP_UNMAPPED_DOORBELL__ENABLE__SHIFT   0x0
#define CP_UNMAPPED_DOORBELL__ENABLE_MASK     0x00000001u
#define CP_UNMAPPED_DOORBELL__PROC_LSB__SHIFT 0x8
#define CP_UNMAPPED_DOORBELL__PROC_LSB_MASK   0x00001F00u
#endif

#ifndef CP_MES_DOORBELL_CONTROL1__DOORBELL_OFFSET__SHIFT
#define CP_MES_DOORBELL_CONTROL1__DOORBELL_OFFSET__SHIFT 0x2
#define CP_MES_DOORBELL_CONTROL1__DOORBELL_OFFSET_MASK   0x0FFFFFFCu
#define CP_MES_DOORBELL_CONTROL1__DOORBELL_EN__SHIFT     0x1e
#define CP_MES_DOORBELL_CONTROL1__DOORBELL_EN_MASK       0x40000000u
#define CP_MES_DOORBELL_CONTROL1__DOORBELL_HIT_MASK      0x80000000u
#endif

#ifndef CP_HQD_GFX_CONTROL__DB_UPDATED_MSG_EN__SHIFT
#define CP_HQD_GFX_CONTROL__DB_UPDATED_MSG_EN__SHIFT 0xf
#define CP_HQD_GFX_CONTROL__DB_UPDATED_MSG_EN_MASK   0x00008000u
#endif

#ifndef CP_HQD_PQ_CONTROL__QUEUE_SIZE__SHIFT
#define CP_HQD_PQ_CONTROL__QUEUE_SIZE__SHIFT      0x0
#define CP_HQD_PQ_CONTROL__QUEUE_SIZE_MASK        0x0000003Fu
#define CP_HQD_PQ_CONTROL__RPTR_BLOCK_SIZE__SHIFT 0x8
#define CP_HQD_PQ_CONTROL__RPTR_BLOCK_SIZE_MASK   0x00003F00u
#define CP_HQD_PQ_CONTROL__NO_UPDATE_RPTR__SHIFT  0x1b
#define CP_HQD_PQ_CONTROL__NO_UPDATE_RPTR_MASK    0x08000000u
#define CP_HQD_PQ_CONTROL__UNORD_DISPATCH__SHIFT  0x1c
#define CP_HQD_PQ_CONTROL__UNORD_DISPATCH_MASK    0x10000000u
#define CP_HQD_PQ_CONTROL__TUNNEL_DISPATCH__SHIFT 0x1d
#define CP_HQD_PQ_CONTROL__TUNNEL_DISPATCH_MASK   0x20000000u
#define CP_HQD_PQ_CONTROL__PRIV_STATE__SHIFT      0x1e
#define CP_HQD_PQ_CONTROL__PRIV_STATE_MASK        0x40000000u
#define CP_HQD_PQ_CONTROL__KMD_QUEUE__SHIFT       0x1f
#define CP_HQD_PQ_CONTROL__KMD_QUEUE_MASK         0x80000000u
#endif

#ifndef CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT 0x2
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_OFFSET_MASK   0x0FFFFFFCu
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN__SHIFT     0x1e
#define CP_HQD_PQ_DOORBELL_CONTROL__DOORBELL_EN_MASK       0x40000000u
#endif

#ifndef CP_HQD_PERSISTENT_STATE__PRELOAD_SIZE__SHIFT
#define CP_HQD_PERSISTENT_STATE__PRELOAD_SIZE__SHIFT 0x8
#define CP_HQD_PERSISTENT_STATE__PRELOAD_SIZE_MASK   0x0003FF00u
#endif

#ifndef CP_HQD_VMID__VMID__SHIFT
#define CP_HQD_VMID__VMID__SHIFT 0x0
#define CP_HQD_VMID__VMID_MASK   0x0000000Fu
#endif

#ifndef CP_MQD_CONTROL__VMID__SHIFT
#define CP_MQD_CONTROL__VMID__SHIFT 0x0
#define CP_MQD_CONTROL__VMID_MASK   0x0000000Fu
#endif

constexpr uint32_t kCP_HQD_PQ_CONTROL_DEFAULT       = 0x00308509u;
constexpr uint32_t kCP_HQD_PERSISTENT_STATE_DEFAULT = 0x0be05501u;
constexpr uint32_t kCP_MQD_CONTROL_DEFAULT          = 0x00000100u;
constexpr uint32_t kCP_HQD_EOP_CONTROL_DEFAULT      = 0x00000006u;

#ifndef CP_MES_CNTL__MES_INVALIDATE_ICACHE__SHIFT
#define CP_MES_CNTL__MES_INVALIDATE_ICACHE__SHIFT 0x4
#define CP_MES_CNTL__MES_INVALIDATE_ICACHE_MASK   0x00000010u
#define CP_MES_CNTL__MES_PIPE0_RESET__SHIFT       0x10
#define CP_MES_CNTL__MES_PIPE0_RESET_MASK         0x00010000u
#define CP_MES_CNTL__MES_PIPE1_RESET__SHIFT       0x11
#define CP_MES_CNTL__MES_PIPE1_RESET_MASK         0x00020000u
#define CP_MES_CNTL__MES_PIPE0_ACTIVE__SHIFT      0x1a
#define CP_MES_CNTL__MES_PIPE0_ACTIVE_MASK        0x04000000u
#define CP_MES_CNTL__MES_PIPE1_ACTIVE__SHIFT      0x1b
#define CP_MES_CNTL__MES_PIPE1_ACTIVE_MASK        0x08000000u
#define CP_MES_CNTL__MES_HALT__SHIFT              0x1e
#define CP_MES_CNTL__MES_HALT_MASK                0x40000000u
#endif

#ifndef GRBM_GFX_CNTL__PIPEID__SHIFT
#define GRBM_GFX_CNTL__PIPEID__SHIFT  0x0
#define GRBM_GFX_CNTL__PIPEID_MASK    0x00000003u
#define GRBM_GFX_CNTL__MEID__SHIFT    0x2
#define GRBM_GFX_CNTL__MEID_MASK      0x0000000Cu
#define GRBM_GFX_CNTL__VMID__SHIFT    0x4
#define GRBM_GFX_CNTL__VMID_MASK      0x000000F0u
#define GRBM_GFX_CNTL__QUEUEID__SHIFT 0x8
#define GRBM_GFX_CNTL__QUEUEID_MASK   0x00000700u
#endif

constexpr uint32_t mes_api_header(uint32_t type, uint32_t opcode, uint32_t dwsize) {
    return (type & 0xfu) | ((opcode & 0xffu) << 4) | ((dwsize & 0xffu) << 12);
}

inline constexpr uint32_t mes_oversubscription_timer(uint32_t schedVersion) {
    return ((schedVersion & kMES_VERSION_MASK) >= kMES_OversubTimerMinVersion) ? 50u : 0u;
}

struct MES_API_Status {
    uint64_t fence_addr;
    uint64_t fence_value;
};

struct MES_Header_Wire {
    uint32_t u32All;
};

struct MES_QuerySchedStatus {
    MES_Header_Wire header;
    uint32_t        subopcode;
    MES_API_Status  api_status;
    uint64_t        timestamp;
    uint32_t        data[20];
    uint32_t        padding[36];
};
using MES_QueryStatus = MES_QuerySchedStatus;
static_assert(sizeof(MES_QuerySchedStatus) == 256, "MES_QuerySchedStatus must be 64 dwords");
static_assert(offsetof(MES_QuerySchedStatus, api_status) == 8, "MES_QuerySchedStatus api_status offset");

struct MES_SetHwResources {
    MES_Header_Wire header;
    uint32_t        vmid_mask_mmhub;
    uint32_t        vmid_mask_gfxhub;
    uint32_t        gds_size;
    uint32_t        paging_vmid;
    uint32_t        compute_hqd_mask[8];
    uint32_t        gfx_hqd_mask[2];
    uint32_t        sdma_hqd_mask[2];
    uint32_t        aggregated_doorbells[5];
    uint64_t        g_sch_ctx_gpu_mc_ptr;
    uint64_t        query_status_fence_gpu_mc_ptr;
    uint32_t        gc_base[8];
    uint32_t        mmhub_base[8];
    uint32_t        osssys_base[8];
    MES_API_Status  api_status;
    uint32_t        flags;
    uint32_t        oversubscription_timer;
    uint64_t        doorbell_info;
    uint64_t        event_intr_history_gpu_mc_ptr;
    uint64_t        timestamp;
    uint32_t        os_tdr_timeout_in_sec;
    uint32_t        pad[1];
};
static_assert(sizeof(MES_SetHwResources) == 256, "MES_SetHwResources must be 64 dwords");
static_assert(offsetof(MES_SetHwResources, api_status) == 200, "MES_SetHwResources api_status offset");

struct MES_SetHwResources1 {
    MES_Header_Wire header;
    MES_API_Status  api_status;
    uint64_t        timestamp;
    uint32_t        flags;
    uint64_t        mes_debug_ctx_mc_addr;
    uint32_t        mes_debug_ctx_size;
    uint32_t        mes_kiq_unmap_timeout;
    uint64_t        coop_sch_shared_mc_addr;
    uint64_t        cleaner_shader_fence_mc_addr;
    uint32_t        padding[46];
};
static_assert(sizeof(MES_SetHwResources1) == 256, "MES_SetHwResources1 must be 64 dwords");
static_assert(offsetof(MES_SetHwResources1, api_status) == 8, "MES_SetHwResources1 api_status offset");
static_assert(offsetof(MES_SetHwResources1, cleaner_shader_fence_mc_addr) == 64, "cleaner_shader_fence offset");

constexpr uint32_t kSetHwRsrcFlag_disable_reset                       = 1u << 0;
constexpr uint32_t kSetHwRsrcFlag_use_different_vmid_compute          = 1u << 1;
constexpr uint32_t kSetHwRsrcFlag_disable_mes_log                     = 1u << 2;
constexpr uint32_t kSetHwRsrcFlag_enable_level_process_quantum_check  = 1u << 6;
constexpr uint32_t kSetHwRsrcFlag_enable_reg_active_poll              = 1u << 10;
constexpr uint32_t kSetHwRsrcFlag_unmapped_doorbell_handling_BASIC    = 1u << 19;
constexpr uint32_t kSetHwRsrcFlag_unmapped_doorbell_handling_BASIC_PLUS = 2u << 19;

struct MES_AddQueue {
    MES_Header_Wire header;
    uint32_t        process_id;
    uint64_t        page_table_base_addr;
    uint64_t        process_va_start;
    uint64_t        process_va_end;
    uint64_t        process_quantum;
    uint64_t        process_context_addr;
    uint64_t        gang_quantum;
    uint64_t        gang_context_addr;
    uint32_t        inprocess_gang_priority;
    uint32_t        gang_global_priority_level;
    uint32_t        doorbell_offset;
    uint32_t        _pad0;
    uint64_t        mqd_addr;
    uint64_t        wptr_addr;
    uint64_t        h_context;
    uint64_t        h_queue;
    uint32_t        queue_type;
    uint32_t        gds_base;
    uint32_t        gds_size;
    uint32_t        gws_base;
    uint32_t        gws_size;
    uint32_t        oa_mask;
    uint64_t        trap_handler_addr;
    uint32_t        vm_context_cntl;
    uint32_t        flags;
    MES_API_Status  api_status;
    uint64_t        tma_addr;
    uint32_t        sch_id;
    uint32_t        _pad2;
    uint64_t        timestamp;
    uint32_t        process_context_array_index;
    uint32_t        gang_context_array_index;
    uint32_t        pipe_id;
    uint32_t        queue_id;
    uint32_t        alignment_mode_setting;
    uint32_t        full_sh_mem_config_data;
    uint32_t        pad[10];
};
static_assert(sizeof(MES_AddQueue) == 256, "MES_AddQueue must be 64 dwords");
static_assert(offsetof(MES_AddQueue, trap_handler_addr) == 136, "MES_AddQueue trap_handler_addr offset");
static_assert(offsetof(MES_AddQueue, api_status) == 152, "MES_AddQueue api_status offset");

constexpr uint32_t kAddQueueFlag_paging                 = 1u << 0;
constexpr uint32_t kAddQueueFlag_program_gds            = 1u << 5;
constexpr uint32_t kAddQueueFlag_is_gang_suspended      = 1u << 6;
constexpr uint32_t kAddQueueFlag_is_tmz_queue           = 1u << 7;
constexpr uint32_t kAddQueueFlag_map_kiq_utility_queue  = 1u << 8;
constexpr uint32_t kAddQueueFlag_is_kfd_process         = 1u << 9;
constexpr uint32_t kAddQueueFlag_trap_en                = 1u << 10;
constexpr uint32_t kAddQueueFlag_is_aql_queue           = 1u << 11;
constexpr uint32_t kAddQueueFlag_skip_process_ctx_clear = 1u << 12;
constexpr uint32_t kAddQueueFlag_map_legacy_kq          = 1u << 13;
constexpr uint32_t kAddQueueFlag_exclusively_scheduled  = 1u << 14;
constexpr uint32_t kAddQueueFlag_is_long_running        = 1u << 15;
constexpr uint32_t kAddQueueFlag_is_dwm_queue           = 1u << 16;

struct MES_RemoveQueue {
    MES_Header_Wire header;
    uint32_t        doorbell_offset;
    uint64_t        gang_context_addr;
    uint32_t        flags;
    uint32_t        alignment_pad;
    MES_API_Status  api_status;
    uint32_t        pipe_id;
    uint32_t        queue_id;
    uint64_t        tf_addr;
    uint32_t        tf_data;
    uint32_t        queue_type;
    uint64_t        timestamp;
    uint32_t        gang_context_array_index;
    uint32_t        padding[45];
};
static_assert(sizeof(MES_RemoveQueue) == 256, "MES_RemoveQueue must be 64 dwords");
static_assert(offsetof(MES_RemoveQueue, api_status) == 24, "MES_RemoveQueue api_status offset");

constexpr uint32_t kRemoveQueueFlag_unmap_legacy_queue = 1u << 3;
constexpr uint32_t kRemoveQueueFlag_remove_after_reset = 1u << 4;

struct MES_ResetQueue {
    MES_Header_Wire header;
    uint32_t        flags;
    uint64_t        gang_context_addr;
    uint32_t        doorbell_offset;
    uint32_t        _pad0;
    uint64_t        doorbell_offset_addr;
    uint32_t        queue_type;
    uint32_t        pipe_id_lp;
    uint32_t        queue_id_lp;
    uint32_t        vmid_id_lp;
    uint64_t        mqd_mc_addr_lp;
    uint32_t        doorbell_offset_lp;
    uint32_t        _pad1;
    uint64_t        wptr_addr_lp;
    uint32_t        pipe_id_hp;
    uint32_t        queue_id_hp;
    uint32_t        vmid_id_hp;
    uint32_t        _pad2;
    uint64_t        mqd_mc_addr_hp;
    uint32_t        doorbell_offset_hp;
    uint32_t        _pad3;
    uint64_t        wptr_addr_hp;
    MES_API_Status  api_status;
    uint64_t        timestamp;
    uint32_t        gang_context_array_index;
    uint32_t        pad[29];
};
static_assert(sizeof(MES_ResetQueue) == 256, "MES_ResetQueue must be 64 dwords");
static_assert(offsetof(MES_ResetQueue, api_status) == 112, "MES_ResetQueue api_status offset");

constexpr uint32_t kResetFlag_reset_queue_only = 1u << 0;
constexpr uint32_t kResetFlag_reset_legacy_gfx = 1u << 3;

constexpr uint32_t kMESQueueType_GFX     = 0u;
constexpr uint32_t kMESQueueType_COMPUTE = 1u;
constexpr uint32_t kMESQueueType_SDMA    = 2u;
constexpr uint32_t kMESQueueType_SCHQ    = 3u;

inline void mes_build_reset_legacy_compute_queue_pkt(MES_ResetQueue &pkt, uint32_t doorbell_offset) {
    pkt = MES_ResetQueue{};
    pkt.header.u32All = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::RESET, kMES_API_FRAME_DWORDS);
    pkt.flags           = kResetFlag_reset_queue_only;
    pkt.doorbell_offset = doorbell_offset;
    pkt.queue_type      = kMESQueueType_COMPUTE;
}

inline constexpr uint32_t mes_remove_after_reset_flags(bool resetAcked, uint32_t schedVersion) {
    return kRemoveQueueFlag_unmap_legacy_queue |
           ((resetAcked && (schedVersion & kMES_VERSION_MASK) >= kMES_RemoveAfterResetMinVersion)
                ? kRemoveQueueFlag_remove_after_reset
                : 0u);
}

struct MESInstance {
    bool     inited;
    bool     enabled;
    SysMem   eop_mem;
    SysMem   mqd_mem;
    SysMem   ring_mem;
    SysMem   cmd_mem;
    SysMem   wb_mem;
    SysMem   sch_ctx_mem;
    SysMem   status_fence_mem;
    VRAMAllocation resource_1_vram;

    uint64_t eop_bus;
    void    *eop_cpu;
    uint64_t mqd_bus;
    void    *mqd_cpu;
    uint64_t ring_bus;
    void    *ring_cpu;
    uint64_t cmd_bus;
    void    *cmd_cpu;
    uint64_t wb_bus;
    void    *wb_cpu;

    uint64_t uc_start_addr;
    uint64_t ring_rptr_gpu_addr;
    uint64_t ring_wptr_gpu_addr;
    uint32_t ring_size_dwords;
    uint32_t doorbell_index;

    uint64_t resource_1_bus;
    uint64_t sch_ctx_bus;
    uint64_t status_fence_bus;
    uint64_t sw_wptr;
};

struct MESContext {
    MESInstance pipe[kMaxMESPipes];
    bool        sched_ucode_loaded;
    bool        kiq_ucode_loaded;
    bool        uni_mes_active;
    uint32_t    sched_version;
    uint32_t    kiq_version;
};

struct MESSetHwResourcesInput {
    uint32_t vmid_mask_mmhub;
    uint32_t vmid_mask_gfxhub;
    uint32_t compute_hqd_mask[8];
    uint32_t gfx_hqd_mask[2];
    uint32_t sdma_hqd_mask[2];
    uint32_t aggregated_doorbells[kMES_PriorityLevels];
};

struct MESAddQueueInput {
    uint32_t process_id;
    uint64_t mqd_addr;
    uint64_t wptr_addr;
    uint32_t doorbell_offset;
    uint32_t queue_type;
    uint32_t pipe_id;
    uint32_t queue_id;
    uint32_t inprocess_gang_priority;
    uint32_t gang_global_priority_level;
    uint64_t gang_context_addr;
    uint64_t process_context_addr;
    uint64_t page_table_base_addr;
    uint32_t flags;
    uint64_t process_va_start;
    uint64_t process_va_end;
    uint64_t process_quantum;
    uint64_t gang_quantum;
    uint32_t vm_context_cntl;
    uint64_t trap_handler_addr;
    bool     trap_en;
};

static inline void grbm_select(const DeviceContext &dev, uint32_t me, uint32_t pipe,
                               uint32_t queue, uint32_t vmid) {
    if (!dev.ip.isResolved(IPBlock::GC, 1)) return;
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, MESRegs::GRBM_GFX_CNTL.baseIndex, MESRegs::GRBM_GFX_CNTL.offset);
    uint32_t v = 0;
    v = REG_SET_FIELD(v, GRBM_GFX_CNTL, PIPEID,  pipe);
    v = REG_SET_FIELD(v, GRBM_GFX_CNTL, MEID,    me);
    v = REG_SET_FIELD(v, GRBM_GFX_CNTL, QUEUEID, queue);
    v = REG_SET_FIELD(v, GRBM_GFX_CNTL, VMID,    vmid);
    WREG32(dev, reg, v);
}

bool mes_timeout_seen();

kern_return_t mes_alloc_storage(DeviceContext &dev, MESInstance &inst, GMCContext &gmc, MESPipe pipe);
void mes_release_storage(GMCContext &gmc, MESContext &mes);
kern_return_t mes_set_uc_start_addr(MESContext &mes, MESPipe pipe, uint64_t uc_start_addr);
kern_return_t mes_enable(const DeviceContext &dev, MESContext &mes, bool enable,
                         bool teardownOwnsGfxOff = false);
kern_return_t mes_kiq_setting(const DeviceContext &dev, uint32_t me, uint32_t pipe, uint32_t queue);
kern_return_t mes_enable_unmapped_doorbell_handling(const DeviceContext &dev, bool enable);
kern_return_t mes_read_sched_version(const DeviceContext &dev, MESContext &mes, MESPipe pipe);
kern_return_t mes_queue_init(const DeviceContext &dev, MESContext &mes, MESPipe pipe);
// A user queue on a hardware slot, as its registers show it.
struct UserHqdState {
    bool     active;
    uint32_t pipe;
    uint32_t queue;
    uint32_t doorbell; // dwords
    uint32_t vmid;
    uint32_t rptr;
};
// The queue the graphics engine works on; inactive for queue 0, the kernel's own.
UserHqdState mes_mapped_gfx_hqd(const DeviceContext &dev);
// Takes a user queue off its hardware slot without MES, which waits behind a hung one.
// kIOReturnNotFound: it is not on one.
kern_return_t mes_reset_user_hqd(const DeviceContext &dev, uint32_t queueType, uint32_t doorbell);
// Broadcasts GFX12 SQ_CMD (CMD=5 HOST_TRAP, MODE=1, CHECK_VMID=1, vmid << 28) across all SEs
// (GRBM_GFX_INDEX = 7u << 29) strictly under Rank-0 ScopedGfxOffGuard + rlc_safe_mode +
// gfx_index_mutex. Never call while holding gVramPoolLock or gVmidLock.
// Stops early as soon as `doneFn(doneCtx)` returns true or `maxMs` elapses.
kern_return_t mes_trap_vmid_waves_until(const DeviceContext &dev, uint32_t vmid, uint32_t maxMs,
                                        bool (*doneFn)(void *), void *doneCtx,
                                        uint32_t *outPulses = nullptr,
                                        bool callerHoldsGfxOff = false);
kern_return_t mes_trap_vmid_waves(const DeviceContext &dev, uint32_t vmid,
                                  uint32_t pulses = 1u, bool callerHoldsGfxOff = false);

struct MesStuckQueue {
    uint32_t queue_type;
    uint32_t doorbell;
};
// stuck: the user queue to reset when MES has not answered after kMesStuckQueueUs.
inline constexpr uint64_t kMesStuckQueueUs = 300000u;
kern_return_t mes_submit_pkt(const DeviceContext &dev, MESContext &mes, MESPipe pipe,
                             const uint32_t *pkt, uint32_t api_status_off_dw,
                             uint64_t timeout_us, bool callerHoldsGfxOff = false,
                             bool teardownOwnsGfxOff = false, const MesStuckQueue *stuck = nullptr);
kern_return_t mes_query_sched_status(const DeviceContext &dev, MESContext &mes, MESPipe pipe);
kern_return_t mes_set_hw_resources(DeviceContext &dev, MESContext &mes, GMCContext &gmc,
                                   const MESSetHwResourcesInput &in, MESPipe pipe = MESPipe::Sched);
kern_return_t mes_set_hw_resources_1(DeviceContext &dev, MESContext &mes, GMCContext &gmc,
                                     MESPipe pipe = MESPipe::Sched);
kern_return_t mes_init_aggregated_doorbell(const DeviceContext &dev, const uint32_t doorbells[5]);
kern_return_t mes_add_hw_queue(const DeviceContext &dev, MESContext &mes, const MESAddQueueInput &in,
                               bool callerHoldsGfxOff = false);
kern_return_t mes_remove_hw_queue(const DeviceContext &dev, MESContext &mes,
                                  uint32_t queue_type, uint32_t pipe_id,
                                  uint32_t queue_id, uint32_t doorbell_offset,
                                  bool teardownOwnsGfxOff = false);
kern_return_t mes_remove_hw_queue_flags(const DeviceContext &dev, MESContext &mes,
                                        uint32_t queue_type, uint32_t pipe_id,
                                        uint32_t queue_id, uint32_t doorbell_offset,
                                        uint32_t flags, bool callerHoldsGfxOff = false,
                                        bool teardownOwnsGfxOff = false);
kern_return_t mes_reset_legacy_gfx_queue(const DeviceContext &dev, MESContext &mes,
                                         uint32_t pipe_id, uint32_t queue_id, uint32_t vmid,
                                         uint64_t mqd_mc_addr, uint32_t doorbell_offset,
                                         uint64_t wptr_addr, bool callerHoldsGfxOff = false);
kern_return_t mes_reset_legacy_compute_queue(const DeviceContext &dev, MESContext &mes,
                                             uint32_t pipe_id, uint32_t queue_id,
                                             uint32_t doorbell_offset,
                                             bool callerHoldsGfxOff = false);
kern_return_t mes_unmap_sched_queue(const DeviceContext &dev, MESContext &mes,
                                    bool teardownOwnsGfxOff = false);
kern_return_t mes_init_full(DeviceContext &dev, PSPContext &psp,
                            GMCContext &gmc, MESContext &mes);

} // namespace amdgpu
