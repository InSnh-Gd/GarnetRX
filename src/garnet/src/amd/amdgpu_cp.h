// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_cp.h, amdgpu_cp_registers.h, amdgpu_gfx_mqd.h) and
// adapted for Garnet IOKit kernel execution (KGQ + KCQ + PM4 submission).

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_mes.h"
#include "amdgpu_pm4.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"
#include "amdgpu_vram.h"
#include "cp_pm4_gfx12.h"

namespace amdgpu {

struct GMCContext;

namespace CPRegs {
struct Register {
    uint32_t offset;
    uint32_t baseIndex;
};

constexpr Register CP_RB_WPTR_DELAY                = {0x0F61, 0};
constexpr Register CP_RB0_BASE                     = {0x1DE0, 0};
constexpr Register CP_RB0_CNTL                     = {0x1DE1, 0};
constexpr Register CP_RB0_RPTR_ADDR                = {0x1DE3, 0};
constexpr Register CP_RB0_RPTR_ADDR_HI             = {0x1DE4, 0};
constexpr Register CP_DEVICE_ID                    = {0x1DEB, 0};
constexpr Register CP_RB_VMID                      = {0x1DF1, 0};
constexpr Register CP_RB0_WPTR                     = {0x1DF4, 0};
constexpr Register CP_RB0_WPTR_HI                  = {0x1DF5, 0};
constexpr Register CP_RB_DOORBELL_RANGE_LOWER      = {0x1DFA, 0};
constexpr Register CP_RB_DOORBELL_RANGE_UPPER      = {0x1DFB, 0};
constexpr Register CP_MEC_DOORBELL_RANGE_LOWER     = {0x1DFC, 0};
constexpr Register CP_MEC_DOORBELL_RANGE_UPPER     = {0x1DFD, 0};
constexpr Register CP_MAX_CONTEXT                  = {0x1E4E, 0};
constexpr Register CP_RB0_BASE_HI                  = {0x1E51, 0};
constexpr Register CP_RB_WPTR_POLL_ADDR_LO         = {0x1E8B, 0};
constexpr Register CP_RB_WPTR_POLL_ADDR_HI         = {0x1E8C, 0};
constexpr Register CP_RB_DOORBELL_CONTROL          = {0x1E8D, 0};
constexpr Register CP_RB_ACTIVE                    = {0x1F40, 0};
constexpr Register CP_GFX_MQD_BASE_ADDR            = {0x1E7E, 0};
constexpr Register CP_GFX_MQD_BASE_ADDR_HI         = {0x1E7F, 0};
constexpr Register CP_GFX_MQD_CONTROL              = {0x1E9A, 0};
constexpr Register CP_INT_CNTL_RING0               = {0x1E0A, 0};
constexpr Register CP_ME1_PIPE0_INT_CNTL           = {0x1E25, 0};

constexpr Register CP_ME_CNTL                      = {0x0803, 1};
constexpr Register CP_MEC_RS64_CNTL                = {0x2904, 1};
constexpr Register GRBM_GFX_CNTL                   = {0x0900, 1};
constexpr Register CP_STAT                         = {0x0F40, 0};
constexpr Register CP_RB0_RPTR                     = {0x0F60, 0};
constexpr Register CP_PFP_PRGRM_CNTR_START         = {0x1E44, 0};
constexpr Register CP_PFP_PRGRM_CNTR_START_HI      = {0x1E59, 0};
constexpr Register CP_ME_PRGRM_CNTR_START          = {0x1E45, 0};
constexpr Register CP_ME_PRGRM_CNTR_START_HI       = {0x1E79, 0};
constexpr Register CP_MEC_RS64_PRGRM_CNTR_START    = {0x2900, 1};
constexpr Register CP_MEC_RS64_PRGRM_CNTR_START_HI = {0x2938, 1};

// RS64 instruction/data cache base & control registers (all GC BASE_IDX 1).
constexpr Register CP_PFP_IC_BASE_LO               = {0x5840, 1};
constexpr Register CP_PFP_IC_BASE_HI               = {0x5841, 1};
constexpr Register CP_PFP_IC_BASE_CNTL             = {0x5842, 1};
constexpr Register CP_PFP_IC_OP_CNTL               = {0x5843, 1};
constexpr Register CP_ME_IC_BASE_LO                = {0x5844, 1};
constexpr Register CP_ME_IC_BASE_HI                = {0x5845, 1};
constexpr Register CP_ME_IC_BASE_CNTL              = {0x5846, 1};
constexpr Register CP_ME_IC_OP_CNTL                = {0x5847, 1};
constexpr Register CP_CPC_IC_BASE_LO               = {0x584C, 1};
constexpr Register CP_CPC_IC_BASE_HI               = {0x584D, 1};
constexpr Register CP_CPC_IC_BASE_CNTL             = {0x584E, 1};
constexpr Register CP_CPC_IC_OP_CNTL               = {0x297A, 1};
constexpr Register CP_GFX_RS64_DC_BASE0_LO         = {0x5863, 1};
constexpr Register CP_GFX_RS64_DC_BASE1_LO         = {0x5864, 1};
constexpr Register CP_GFX_RS64_DC_BASE0_HI         = {0x5865, 1};
constexpr Register CP_GFX_RS64_DC_BASE1_HI         = {0x5866, 1};
constexpr Register CP_GFX_RS64_DC_BASE_CNTL        = {0x2A08, 1};
constexpr Register CP_GFX_RS64_DC_OP_CNTL          = {0x2A09, 1};
constexpr Register CP_MEC_MDBASE_LO                = {0x5870, 1};
constexpr Register CP_MEC_MDBASE_HI                = {0x5871, 1};
constexpr Register CP_MEC_DC_BASE_CNTL             = {0x290B, 1};
constexpr Register CP_MEC_DC_OP_CNTL               = {0x290C, 1};

constexpr Register GCVM_L2_PROTECTION_FAULT_STATUS_LO32 = {0x15D0, 0};
constexpr Register GCVM_L2_PROTECTION_FAULT_STATUS_HI32 = {0x15D1, 0};
constexpr Register GCVM_L2_PROTECTION_FAULT_ADDR_LO32   = {0x15D2, 0};
constexpr Register GCVM_L2_PROTECTION_FAULT_ADDR_HI32   = {0x15D3, 0};

constexpr Register SCRATCH_REG0                    = {0x2040, 1};
constexpr Register CP_CPC_STATUS                   = {0x0E24, 0};
constexpr Register CP_PFP_INSTR_PNTR               = {0x0F45, 0};
constexpr Register CP_ME_INSTR_PNTR                = {0x0F46, 0};
constexpr Register CP_GFX_HQD_ACTIVE               = {0x1E80, 0};
constexpr Register CP_GFX_HQD_VMID                 = {0x1E81, 0};
constexpr Register CP_GFX_HQD_BASE                 = {0x1E86, 0};
constexpr Register CP_GFX_HQD_BASE_HI              = {0x1E87, 0};
constexpr Register CP_GFX_HQD_RPTR                 = {0x1E88, 0};
constexpr Register CP_GFX_HQD_WPTR                 = {0x1E91, 0};
constexpr Register CP_GFX_HQD_WPTR_HI              = {0x1E92, 0};
constexpr Register CP_GFX_HQD_MAPPED               = {0x1E94, 0};
constexpr Register CP_GFX_RS64_INSTR_PNTR0         = {0x2A44, 1};
constexpr Register CP_GFX_RS64_INSTR_PNTR1         = {0x2A45, 1};
} // namespace CPRegs

// GfxMqdOff and kGFX_MQDPageBytes are provided by amdgpu_gfx.h (via amdgpu_mes.h).

#ifndef CP_ME_CNTL__PFP_HALT__SHIFT
#define CP_ME_CNTL__PFP_HALT__SHIFT 0x1a
#define CP_ME_CNTL__PFP_HALT_MASK   0x04000000u
#define CP_ME_CNTL__ME_HALT__SHIFT  0x1c
#define CP_ME_CNTL__ME_HALT_MASK    0x10000000u
#endif

#ifndef CP_MEC_RS64_CNTL__MEC_INVALIDATE_ICACHE__SHIFT
#define CP_MEC_RS64_CNTL__MEC_INVALIDATE_ICACHE__SHIFT 0x4
#define CP_MEC_RS64_CNTL__MEC_INVALIDATE_ICACHE_MASK   0x00000010u
#define CP_MEC_RS64_CNTL__MEC_PIPE0_RESET__SHIFT       0x10
#define CP_MEC_RS64_CNTL__MEC_PIPE0_RESET_MASK         0x00010000u
#define CP_MEC_RS64_CNTL__MEC_PIPE1_RESET__SHIFT       0x11
#define CP_MEC_RS64_CNTL__MEC_PIPE1_RESET_MASK         0x00020000u
#define CP_MEC_RS64_CNTL__MEC_PIPE2_RESET__SHIFT       0x12
#define CP_MEC_RS64_CNTL__MEC_PIPE2_RESET_MASK         0x00040000u
#define CP_MEC_RS64_CNTL__MEC_PIPE3_RESET__SHIFT       0x13
#define CP_MEC_RS64_CNTL__MEC_PIPE3_RESET_MASK         0x00080000u
#define CP_MEC_RS64_CNTL__MEC_PIPE0_ACTIVE__SHIFT      0x1a
#define CP_MEC_RS64_CNTL__MEC_PIPE0_ACTIVE_MASK        0x04000000u
#define CP_MEC_RS64_CNTL__MEC_PIPE1_ACTIVE__SHIFT      0x1b
#define CP_MEC_RS64_CNTL__MEC_PIPE1_ACTIVE_MASK        0x08000000u
#define CP_MEC_RS64_CNTL__MEC_PIPE2_ACTIVE__SHIFT      0x1c
#define CP_MEC_RS64_CNTL__MEC_PIPE2_ACTIVE_MASK        0x10000000u
#define CP_MEC_RS64_CNTL__MEC_PIPE3_ACTIVE__SHIFT      0x1d
#define CP_MEC_RS64_CNTL__MEC_PIPE3_ACTIVE_MASK        0x20000000u
#define CP_MEC_RS64_CNTL__MEC_HALT__SHIFT              0x1e
#define CP_MEC_RS64_CNTL__MEC_HALT_MASK                0x40000000u
#endif

#ifndef CP_RB0_CNTL__RB_BUFSZ__SHIFT
#define CP_RB0_CNTL__RB_BUFSZ__SHIFT 0x0
#define CP_RB0_CNTL__RB_BUFSZ_MASK   0x0000003Fu
#define CP_RB0_CNTL__RB_BLKSZ__SHIFT 0x8
#define CP_RB0_CNTL__RB_BLKSZ_MASK   0x00003F00u
#endif

#ifndef CP_RB_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT
#define CP_RB_DOORBELL_CONTROL__DOORBELL_OFFSET__SHIFT 0x2
#define CP_RB_DOORBELL_CONTROL__DOORBELL_OFFSET_MASK   0x0FFFFFFCu
#define CP_RB_DOORBELL_CONTROL__DOORBELL_EN__SHIFT     0x1e
#define CP_RB_DOORBELL_CONTROL__DOORBELL_EN_MASK       0x40000000u
#endif

#ifndef CP_PFP_IC_BASE_CNTL__VMID__SHIFT
#define CP_PFP_IC_BASE_CNTL__VMID__SHIFT                       0x0
#define CP_PFP_IC_BASE_CNTL__VMID_MASK                         0x0000000Fu
#define CP_PFP_IC_BASE_CNTL__EXE_DISABLE__SHIFT                0x17
#define CP_PFP_IC_BASE_CNTL__EXE_DISABLE_MASK                  0x00800000u
#define CP_PFP_IC_BASE_CNTL__CACHE_POLICY__SHIFT               0x18
#define CP_PFP_IC_BASE_CNTL__CACHE_POLICY_MASK                 0x03000000u
#define CP_PFP_IC_OP_CNTL__INVALIDATE_CACHE__SHIFT             0x0
#define CP_PFP_IC_OP_CNTL__INVALIDATE_CACHE_MASK               0x00000001u
#define CP_PFP_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE__SHIFT    0x1
#define CP_PFP_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE_MASK      0x00000002u
#define CP_PFP_IC_OP_CNTL__PRIME_ICACHE__SHIFT                 0x4
#define CP_PFP_IC_OP_CNTL__PRIME_ICACHE_MASK                   0x00000010u
#define CP_PFP_IC_OP_CNTL__ICACHE_PRIMED__SHIFT                0x5
#define CP_PFP_IC_OP_CNTL__ICACHE_PRIMED_MASK                  0x00000020u
#endif

#ifndef CP_CPC_IC_BASE_CNTL__VMID__SHIFT
#define CP_CPC_IC_BASE_CNTL__VMID__SHIFT                       0x0
#define CP_CPC_IC_BASE_CNTL__VMID_MASK                         0x0000000Fu
#define CP_CPC_IC_BASE_CNTL__EXE_DISABLE__SHIFT                0x17
#define CP_CPC_IC_BASE_CNTL__EXE_DISABLE_MASK                  0x00800000u
#define CP_CPC_IC_BASE_CNTL__CACHE_POLICY__SHIFT               0x18
#define CP_CPC_IC_BASE_CNTL__CACHE_POLICY_MASK                 0x03000000u
#define CP_CPC_IC_OP_CNTL__INVALIDATE_CACHE__SHIFT             0x0
#define CP_CPC_IC_OP_CNTL__INVALIDATE_CACHE_MASK               0x00000001u
#define CP_CPC_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE__SHIFT    0x1
#define CP_CPC_IC_OP_CNTL__INVALIDATE_CACHE_COMPLETE_MASK      0x00000002u
#endif

#ifndef CP_GFX_RS64_DC_BASE_CNTL__VMID__SHIFT
#define CP_GFX_RS64_DC_BASE_CNTL__VMID__SHIFT                  0x0
#define CP_GFX_RS64_DC_BASE_CNTL__VMID_MASK                    0x0000000Fu
#define CP_GFX_RS64_DC_BASE_CNTL__CACHE_POLICY__SHIFT          0x18
#define CP_GFX_RS64_DC_BASE_CNTL__CACHE_POLICY_MASK            0x03000000u
#define CP_GFX_RS64_DC_OP_CNTL__INVALIDATE_DCACHE__SHIFT          0x0
#define CP_GFX_RS64_DC_OP_CNTL__INVALIDATE_DCACHE_MASK            0x00000001u
#define CP_GFX_RS64_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE__SHIFT 0x1
#define CP_GFX_RS64_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE_MASK   0x00000002u
#endif

#ifndef CP_MEC_DC_BASE_CNTL__VMID__SHIFT
#define CP_MEC_DC_BASE_CNTL__VMID__SHIFT                       0x0
#define CP_MEC_DC_BASE_CNTL__VMID_MASK                         0x0000000Fu
#define CP_MEC_DC_BASE_CNTL__CACHE_POLICY__SHIFT               0x18
#define CP_MEC_DC_BASE_CNTL__CACHE_POLICY_MASK                 0x03000000u
#define CP_MEC_DC_OP_CNTL__INVALIDATE_DCACHE__SHIFT            0x0
#define CP_MEC_DC_OP_CNTL__INVALIDATE_DCACHE_MASK              0x00000001u
#define CP_MEC_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE__SHIFT   0x1
#define CP_MEC_DC_OP_CNTL__INVALIDATE_DCACHE_COMPLETE_MASK     0x00000002u
#endif

#ifndef CP_INT_CNTL_RING0__TIME_STAMP_INT_ENABLE_MASK
#define CP_INT_CNTL_RING0__PRIV_INSTR_INT_ENABLE_MASK          0x00400000u
#define CP_INT_CNTL_RING0__PRIV_REG_INT_ENABLE_MASK            0x00800000u
#define CP_INT_CNTL_RING0__OPCODE_ERROR_INT_ENABLE_MASK        0x01000000u
#define CP_INT_CNTL_RING0__TIME_STAMP_INT_ENABLE_MASK          0x04000000u
#define CP_INT_CNTL_RING0__GENERIC0_INT_ENABLE_MASK            0x80000000u
#endif

#ifndef CP_ME1_PIPE0_INT_CNTL__TIME_STAMP_INT_ENABLE_MASK
#define CP_ME1_PIPE0_INT_CNTL__TIME_STAMP_INT_ENABLE_MASK      0x04000000u
#define CP_ME1_PIPE0_INT_CNTL__GENERIC0_INT_ENABLE_MASK        0x80000000u
#endif

constexpr uint32_t kCPRingDefaultBytes = 64u * 1024u; // 16384 dwords
constexpr uint32_t kCPWBPageBytes      = 4096u;
constexpr uint32_t kKCQ_EopBytes       = 4096u;
constexpr uint32_t kCPDoorbellStride   = 4u;

constexpr uint32_t kCPWBOffsetRptr     = 0x000u;
constexpr uint32_t kCPWBOffsetWptr     = 0x040u;
constexpr uint32_t kCPWBOffsetFence    = 0x080u;

struct CPContext {
    bool               inited;
    bool               fetch_proven;
    bool               kgq_mapped;
    bool               legacy_rb;

    SysMem             ring_mem;
    SysMem             wb_mem;
    SysMem             mqd_mem;

    uint64_t           ring_bus;
    void              *ring_cpu;
    uint32_t           ring_size_dwords;
    uint32_t           ring_ptr_mask;

    uint64_t           wb_bus;
    void              *wb_cpu;
    volatile uint32_t *rptr_cpu;
    volatile uint64_t *fence_cpu;

    uint64_t           mqd_bus;
    void              *mqd_cpu;

    uint64_t           rptr_gpu_addr;
    uint64_t           wptr_gpu_addr;
    uint64_t           fence_gpu_addr;

    uint64_t           wptr;
    uint32_t           fence_counter;
    uint32_t           doorbell_index;

    uint64_t           tmr_pfp_ic;
    uint64_t           tmr_pfp_dc;
    uint64_t           tmr_me_ic;
    uint64_t           tmr_me_dc;
    uint64_t           tmr_mec_ic;
    uint64_t           tmr_mec_dc0;
    uint64_t           tmr_mec_dc1;

    uint64_t           uc_start_pfp;
    uint64_t           uc_start_me;
    uint64_t           uc_start_mec;
};

struct ComputeQueue {
    bool               inited;
    bool               mapped;
    uint32_t           pipe;
    uint32_t           queue;
    uint32_t           doorbell_index;

    SysMem             ring_mem;
    SysMem             wb_mem;
    SysMem             mqd_mem;
    SysMem             eop_mem;
    VRAMAllocation     mqd_vram;
    uint64_t           mqd_vram_off;

    uint64_t           ring_bus;
    void              *ring_cpu;
    uint32_t           ring_size_dwords;
    uint32_t           ring_ptr_mask;

    uint64_t           wb_bus;
    void              *wb_cpu;
    volatile uint32_t *rptr_cpu;
    volatile uint64_t *fence_cpu;

    uint64_t           mqd_bus;
    uint64_t           mqd_mc;
    void              *mqd_cpu;
    uint64_t           eop_bus;

    uint64_t           rptr_gpu_addr;
    uint64_t           wptr_gpu_addr;
    uint64_t           fence_gpu_addr;

    uint64_t           wptr;
    uint32_t           fence_counter;
};

kern_return_t cp_alloc_storage(DeviceContext &dev, GMCContext &gmc, CPContext &cp);
void cp_release_storage(CPContext &cp);

uint32_t cp_ring_write(CPContext &cp, const uint32_t *src, uint32_t dwords);
uint32_t cp_emit_eop_fence(CPContext &cp);
kern_return_t cp_kick_doorbell(const DeviceContext &dev, CPContext &cp);
kern_return_t cp_wait_fence(const CPContext &cp, uint32_t fence, uint64_t timeout_us,
                            uint64_t *outObserved = nullptr, uint64_t *outElapsedUs = nullptr);
kern_return_t cp_submit_ib(const DeviceContext &dev, CPContext &cp,
                           uint64_t gpu_va, uint32_t len_dw, uint32_t vmid,
                           uint32_t *outFence);
kern_return_t cp_submit_eop_test(const DeviceContext &dev, CPContext &cp,
                                 uint64_t timeout_us, uint32_t *outFence);
kern_return_t cp_submit_write_data_test(DeviceContext &dev, GMCContext &gmc,
                                        CPContext &cp, uint64_t timeout_us);
kern_return_t cp_ring_test(const DeviceContext &dev, CPContext &cp, uint64_t timeout_us,
                           bool callerHoldsGfxOff = false);

kern_return_t cp_enable(const DeviceContext &dev, bool enable, bool mesActive = false,
                        bool waitIdle = true);
kern_return_t cp_compute_enable(const DeviceContext &dev, bool enable);
kern_return_t cp_set_doorbell_range(const DeviceContext &dev, const CPContext &cp,
                                    uint32_t mec_first_doorbell, uint32_t mec_last_doorbell);
void cp_set_eop_interrupt(const DeviceContext &dev, bool enable);

kern_return_t cp_gfx_mqd_init(const DeviceContext &dev, CPContext &cp);
kern_return_t cp_map_gfx_kgq_mes(const DeviceContext &dev, CPContext &cp, MESContext &mes,
                                 bool callerHoldsGfxOff = false);

kern_return_t cp_init_full(DeviceContext &dev, GMCContext &gmc, CPContext &cp,
                           bool legacyRb = false);

// Kernel Compute Queue (KCQ) on MEC pipe/queue via MES.
kern_return_t cp_compute_queue_alloc(DeviceContext &dev, GMCContext &gmc,
                                     ComputeQueue &cq, uint32_t pipe, uint32_t queue);
void cp_compute_queue_release(GMCContext &gmc, ComputeQueue &cq);
kern_return_t cp_compute_mqd_init(const DeviceContext &dev, ComputeQueue &cq);
kern_return_t cp_compute_mqd_publish(const DeviceContext &dev, const ComputeQueue &cq);
kern_return_t cp_compute_queue_map_mes(const DeviceContext &dev, ComputeQueue &cq, MESContext &mes,
                                       bool callerHoldsGfxOff = false);
kern_return_t cp_compute_queue_test(const DeviceContext &dev, ComputeQueue &cq, uint64_t timeout_us);

} // namespace amdgpu
