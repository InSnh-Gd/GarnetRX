// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_sdma.h, amdgpu_sdma_packets.h) and adapted for Garnet
// IOKit kernel execution with fail-closed BAR2 doorbell admission and teardown.

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"
#include "amdgpu_vram.h"
#include "sdma_tiled_pure.h"

namespace amdgpu {

struct GMCContext;
struct PSPContext;

constexpr uint32_t kSDMAInstanceCount       = 2u;
constexpr uint32_t kSDMARingDefaultBytes    = 16u * 1024u; // 4096 dwords
constexpr uint32_t kSDMAWBPageBytes         = 4096u;

constexpr uint32_t kSDMAWBRptrOffset        = 0x000u;
constexpr uint32_t kSDMAWBWptrOffset        = 0x040u;
constexpr uint32_t kSDMAWBFenceOffset       = 0x080u;
constexpr uint32_t kSDMAWBCSFenceOffset     = 0x0C0u;
constexpr uint32_t kSDMAWBExtWptrOffset     = 0x100u;
constexpr uint32_t kSDMAWBExtFenceOffset    = 0x140u;

constexpr uint32_t kSDMA1_REG_OFFSET         = 0x600u;
constexpr uint32_t kSDMA1_HYP_DEC_REG_OFFSET = 0x20u;
constexpr uint32_t kSDMA0_HYP_DEC_REG_START  = 0x5880u;
constexpr uint32_t kSDMA0_HYP_DEC_REG_END    = 0x589au;
constexpr uint32_t kSDMA_QUEUE_STRIDE        = 0x58u; /* gc_12_0_0: QUEUE0 0x80 -> QUEUE1 0xd8 -> QUEUE2 0x130 */

// SDMA packet opcodes and sub-opcodes (AMD MIT sdma_pkt_open.h).
constexpr uint32_t SDMA_OP_NOP                 = 0u;
constexpr uint32_t SDMA_OP_COPY                = 1u;
constexpr uint32_t SDMA_OP_WRITE               = 2u;
constexpr uint32_t SDMA_OP_INDIRECT            = 4u;
constexpr uint32_t SDMA_OP_FENCE               = 5u;
constexpr uint32_t SDMA_OP_TRAP                = 6u;
constexpr uint32_t SDMA_OP_POLL_REGMEM         = 8u;
constexpr uint32_t SDMA_OP_TIMESTAMP           = 13u;
constexpr uint32_t SDMA_OP_SRBM_WRITE          = 14u;

constexpr uint32_t SDMA_SUBOP_COPY_LINEAR          = 0u;
constexpr uint32_t SDMA_SUBOP_COPY_TILED_SUB_WIND  = 5u;
constexpr uint32_t SDMA_SUBOP_COPY_TILED_SUB_WINDOW = 5u;

constexpr uint32_t kSDMACopyLinearMaxBytes     = 0x00400000u;
constexpr uint32_t kSDMATiledSubWindowDwords   = 14u;
constexpr uint32_t kAddr3_64KB_2D              = 3u;

static inline constexpr uint32_t SDMA_PKT_HEADER_OP(uint32_t op) { return (op & 0xffu); }
static inline constexpr uint32_t SDMA_PKT_HEADER_SUB_OP(uint32_t sub) { return ((sub & 0xffu) << 8); }
static inline constexpr uint32_t SDMA_PKT_HEADER_CPV(uint32_t v) { return ((v & 0x1u) << 19); }

// SDMA v7.0 COPY_TILED_SUB_WINDOW packet field encoders (GFX12 / RDNA 4).
static inline constexpr uint32_t SDMA_PKT_TILED_SW_TMZ(uint32_t v) { return (v & 0x1u) << 18; }
static inline constexpr uint32_t SDMA_PKT_TILED_SW_DCC(uint32_t v) { return (v & 0x1u) << 19; }
static inline constexpr uint32_t SDMA_PKT_TILED_SW_DETILE(uint32_t v) { return (v & 0x1u) << 31; }
static inline constexpr uint32_t SDMA_PKT_TILED_SW_XY(uint32_t x, uint32_t y) {
    return (x & 0x3FFFu) | ((y & 0x3FFFu) << 16);
}
static inline constexpr uint32_t SDMA_PKT_TILED_SW_Z_W(uint32_t z, uint32_t w) {
    return (z & 0x7FFu) | ((w & 0x3FFFu) << 16);
}
static inline constexpr uint32_t SDMA_PKT_TILED_SW_HD(uint32_t h, uint32_t d) {
    return (h & 0x3FFFu) | ((d & 0x7FFu) << 16);
}
static inline constexpr uint32_t SDMA_PKT_TILED_SW_INFO(uint32_t el, uint32_t swz,
                                                        uint32_t mipMax, uint32_t mipId) {
    return (el & 0x7u) | ((swz & 0x1Fu) << 3) | ((mipMax & 0xFu) << 16) | ((mipId & 0xFu) << 24);
}
static inline constexpr uint32_t SDMA_PKT_TILED_SW_Z_PITCH(uint32_t z, uint32_t pitch) {
    return (z & 0x7FFu) | ((pitch & 0xFFFFu) << 16);
}
static inline constexpr uint32_t SDMA_PKT_TILED_SW_RECT(uint32_t w, uint32_t h) {
    return (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
}

constexpr uint32_t sdma_fence_header() {
    return SDMA_OP_FENCE | (3u << 16); // MTYPE=3 (UC)
}

constexpr uint64_t sdma_doorbell_byte_offset(uint32_t dword_index) {
    return static_cast<uint64_t>(dword_index) * 4ull;
}

constexpr uint32_t sdma_nbif_doorbell_range_offset(const DoorbellIndex &idx) {
    return idx.sdma_engine[0] << 1;
}

constexpr uint32_t sdma_nbif_doorbell_range_size(const DoorbellIndex &idx) {
    return idx.sdma_doorbell_range * kSDMAInstanceCount;
}

struct SDMAExtSlot {
    uint32_t instance;
    uint32_t queue;
    uint32_t doorbell_dword;
};

inline constexpr SDMAExtSlot kSDMAExtSlots[] = {
    { 0u, 1u, 0x202u },
    { 0u, 2u, 0x204u },
    { 1u, 1u, 0x216u },
    { 1u, 2u, 0x218u },
};

inline constexpr uint32_t kSDMAExtSlotCount =
    static_cast<uint32_t>(sizeof(kSDMAExtSlots) / sizeof(kSDMAExtSlots[0]));

// SDMA0_CNTL, the same in every supported GC family. TRAP_ENABLE gates all SDMA fence interrupts.
inline constexpr uint32_t kSDMARegCntl        = 0x000du;
inline constexpr uint32_t kSDMACntlTrapEnable = 0x00000001u;

// Per-GC-family SDMA register offset table selected at runtime from IP discovery.
struct SDMARegOffsets {
    uint32_t STATUS_REG;
    uint32_t WATCHDOG_CNTL;
    uint32_t UTCL1_CNTL;
    uint32_t UTCL1_PAGE;
    uint32_t QUEUE0_RB_CNTL;
    uint32_t QUEUE0_RB_BASE;
    uint32_t QUEUE0_RB_BASE_HI;
    uint32_t QUEUE0_RB_RPTR;
    uint32_t QUEUE0_RB_RPTR_HI;
    uint32_t QUEUE0_RB_WPTR;
    uint32_t QUEUE0_RB_WPTR_HI;
    uint32_t QUEUE0_RB_RPTR_ADDR_LO;
    uint32_t QUEUE0_RB_RPTR_ADDR_HI;
    uint32_t QUEUE0_IB_CNTL;
    uint32_t QUEUE0_DOORBELL;
    uint32_t QUEUE0_DOORBELL_OFFSET;
    uint32_t QUEUE0_RB_WPTR_POLL_ADDR_LO;
    uint32_t QUEUE0_RB_WPTR_POLL_ADDR_HI;
    uint32_t QUEUE0_MINOR_PTR_UPDATE;
    uint32_t MCU_CNTL;
};

inline constexpr SDMARegOffsets kSDMARegOffsets_gc_12_0_0 = {
    /* STATUS_REG                  */ 0x0024u,
    /* WATCHDOG_CNTL               */ 0x002bu,
    /* UTCL1_CNTL                  */ 0x0035u,
    /* UTCL1_PAGE                  */ 0x0038u,
    /* QUEUE0_RB_CNTL              */ 0x0080u,
    /* QUEUE0_RB_BASE              */ 0x0081u,
    /* QUEUE0_RB_BASE_HI           */ 0x0082u,
    /* QUEUE0_RB_RPTR              */ 0x0083u,
    /* QUEUE0_RB_RPTR_HI           */ 0x0084u,
    /* QUEUE0_RB_WPTR              */ 0x0085u,
    /* QUEUE0_RB_WPTR_HI           */ 0x0086u,
    /* QUEUE0_RB_RPTR_ADDR_LO      */ 0x0087u,
    /* QUEUE0_RB_RPTR_ADDR_HI      */ 0x0088u,
    /* QUEUE0_IB_CNTL              */ 0x0089u,
    /* QUEUE0_DOORBELL             */ 0x008fu,
    /* QUEUE0_DOORBELL_OFFSET      */ 0x0091u,
    /* QUEUE0_RB_WPTR_POLL_ADDR_LO */ 0x0098u,
    /* QUEUE0_RB_WPTR_POLL_ADDR_HI */ 0x0099u,
    /* QUEUE0_MINOR_PTR_UPDATE     */ 0x009bu,
    /* MCU_CNTL                    */ 0x588eu,
};

inline constexpr SDMARegOffsets kSDMARegOffsets_gc_12_1_0 = {
    /* STATUS_REG                  */ 0x0024u,
    /* WATCHDOG_CNTL               */ 0x002bu,
    /* UTCL1_CNTL                  */ 0x0037u,
    /* UTCL1_PAGE                  */ 0x003au,
    /* QUEUE0_RB_CNTL              */ 0x0200u,
    /* QUEUE0_RB_BASE              */ 0x0201u,
    /* QUEUE0_RB_BASE_HI           */ 0x0202u,
    /* QUEUE0_RB_RPTR              */ 0x0203u,
    /* QUEUE0_RB_RPTR_HI           */ 0x0204u,
    /* QUEUE0_RB_WPTR              */ 0x0205u,
    /* QUEUE0_RB_WPTR_HI           */ 0x0206u,
    /* QUEUE0_RB_RPTR_ADDR_LO      */ 0x0207u,
    /* QUEUE0_RB_RPTR_ADDR_HI      */ 0x0208u,
    /* QUEUE0_IB_CNTL              */ 0x0209u,
    /* QUEUE0_DOORBELL             */ 0x020fu,
    /* QUEUE0_DOORBELL_OFFSET      */ 0x0211u,
    /* QUEUE0_RB_WPTR_POLL_ADDR_LO */ 0x0218u,
    /* QUEUE0_RB_WPTR_POLL_ADDR_HI */ 0x0219u,
    /* QUEUE0_MINOR_PTR_UPDATE     */ 0x021bu,
    /* MCU_CNTL                    */ 0x588eu,
};

inline const SDMARegOffsets &sdma_pick_reg_table(const DeviceContext &dev) {
    const IPVersion gc = dev.ip.getVersion(IPBlock::GC);
    if (gc.major == 12u && gc.minor == 1u) return kSDMARegOffsets_gc_12_1_0;
    return kSDMARegOffsets_gc_12_0_0;
}

inline const SDMARegOffsets &sdma_regs(const DeviceContext &dev) {
    return sdma_pick_reg_table(dev);
}

#ifndef SDMA0_SDMA_QUEUE0_RB_CNTL__RB_ENABLE__SHIFT
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_ENABLE__SHIFT             0x0
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_ENABLE_MASK               0x00000001u
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_SIZE__SHIFT               0x1
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_SIZE_MASK                 0x0000003Eu
#define SDMA0_SDMA_QUEUE0_RB_CNTL__WPTR_POLL_ENABLE__SHIFT      0x8
#define SDMA0_SDMA_QUEUE0_RB_CNTL__WPTR_POLL_ENABLE_MASK        0x00000100u
#define SDMA0_SDMA_QUEUE0_RB_CNTL__MCU_WPTR_POLL_ENABLE__SHIFT  0xb
#define SDMA0_SDMA_QUEUE0_RB_CNTL__MCU_WPTR_POLL_ENABLE_MASK    0x00000800u
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RPTR_WRITEBACK_ENABLE__SHIFT 0xc
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RPTR_WRITEBACK_ENABLE_MASK   0x00001000u
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_PRIV__SHIFT               0x17
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_PRIV_MASK                 0x00800000u
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_VMID__SHIFT               0x18
#define SDMA0_SDMA_QUEUE0_RB_CNTL__RB_VMID_MASK                 0x0F000000u

#define SDMA0_SDMA_QUEUE0_IB_CNTL__IB_ENABLE__SHIFT             0x0
#define SDMA0_SDMA_QUEUE0_IB_CNTL__IB_ENABLE_MASK               0x00000001u

#define SDMA0_SDMA_QUEUE0_DOORBELL__ENABLE__SHIFT               0x1c
#define SDMA0_SDMA_QUEUE0_DOORBELL__ENABLE_MASK                 0x10000000u

#define SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET__OFFSET__SHIFT        0x2
#define SDMA0_SDMA_QUEUE0_DOORBELL_OFFSET__OFFSET_MASK          0x0FFFFFFCu

#define SDMA0_SDMA_MCU_CNTL__HALT__SHIFT                        0x0
#define SDMA0_SDMA_MCU_CNTL__HALT_MASK                          0x00000001u
#define SDMA0_SDMA_MCU_CNTL__RESET__SHIFT                       0x1
#define SDMA0_SDMA_MCU_CNTL__RESET_MASK                         0x00000002u

#define SDMA0_SDMA_UTCL1_CNTL__REDO_DELAY__SHIFT                0x0
#define SDMA0_SDMA_UTCL1_CNTL__REDO_DELAY_MASK                  0x0000001Fu
#define SDMA0_SDMA_UTCL1_CNTL__RESP_MODE__SHIFT                 0x9
#define SDMA0_SDMA_UTCL1_CNTL__RESP_MODE_MASK                   0x00000600u

#define SDMA0_SDMA_WATCHDOG_CNTL__QUEUE_HANG_COUNT__SHIFT       0x0
#define SDMA0_SDMA_WATCHDOG_CNTL__QUEUE_HANG_COUNT_MASK         0x000000FFu
#endif

static inline uint32_t sdma_reg_offset(const DeviceContext &ctx, uint32_t instance, uint32_t reg) {
    if (reg >= kSDMA0_HYP_DEC_REG_START && reg <= kSDMA0_HYP_DEC_REG_END) {
        const uint32_t base = ctx.ip.getBase(IPBlock::GC, 1);
        const uint32_t instAdd = (instance != 0u) ? (kSDMA1_HYP_DEC_REG_OFFSET * instance) : 0u;
        return base + reg + instAdd;
    }
    const uint32_t base = ctx.ip.get(IPBlock::GC);
    return base + reg + ((instance == 1u) ? kSDMA1_REG_OFFSET : 0u);
}

struct SDMAInstance {
    uint32_t       instance;
    bool           inited;
    bool           enabled;
    bool           doorbell_test_passed;
    bool           unresolved_fence;
    bool           dma_unconfirmed;

    VRAMAllocation ring_vram;
    SysMem         wb_mem;

    uint64_t       ring_gpu_va;
    uint64_t       ring_vram_off;
    uint32_t       ring_size_dwords;
    uint32_t       ring_ptr_mask;

    uint64_t       wb_bus;
    void          *wb_cpu;
    uint64_t       rptr_gpu_addr;
    uint64_t       wptr_poll_gpu_addr;

    uint64_t       wptr;
    uint32_t       doorbell_index;
};

struct SDMAContext {
    SDMAInstance instance[kSDMAInstanceCount];
    bool         instance_present[kSDMAInstanceCount];
    bool         microcode_loaded;
};

struct SDMACopyResult {
    bool     ran;
    uint32_t bytes;
    uint32_t mismatched;
    uint64_t elapsed_us;
};

struct SDMAQ1TestResult {
    bool     ran;
    bool     doorbell_ok;
    bool     mmio_ok;
    uint64_t doorbell_us;
    uint64_t mmio_us;
    uint64_t ring_gpu_va;
    uint32_t ring_dwords;
    uint32_t doorbell_index;
    uint32_t rb_cntl;
    uint32_t rb_rptr;
    uint32_t rb_wptr;
    uint64_t fence_gpu;
    uint32_t fence_last;
};

struct SDMASRBMTargetResult {
    uint32_t reg_dw;
    uint32_t before;
    uint32_t value;
    bool     mmio_ok;
    bool     fenced[5];
    bool     landed[5];
    uint32_t readback[5];
};

struct SDMASRBMTestResult {
    bool                 ran;
    SDMASRBMTargetResult scratch;
    SDMASRBMTargetResult ctx2;
    uint64_t             ib_gpu_va;
};

static inline uint32_t sdma_wb_read32(const DeviceContext &dev, const SDMAInstance &inst, uint32_t byteOff) {
    (void)dev;
    if (!inst.wb_cpu || byteOff + 4u > kSDMAWBPageBytes) return 0u;
    sysmem_rmb();
    return *reinterpret_cast<const volatile uint32_t *>(static_cast<const uint8_t *>(inst.wb_cpu) + byteOff);
}

static inline void sdma_wb_write32(const DeviceContext &dev, const SDMAInstance &inst,
                                   uint32_t byteOff, uint32_t value) {
    (void)dev;
    if (!inst.wb_cpu || byteOff + 4u > kSDMAWBPageBytes) return;
    *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(inst.wb_cpu) + byteOff) = value;
    sysmem_wmb();
}

static inline void sdma_wb_write64(const DeviceContext &dev, const SDMAInstance &inst,
                                   uint32_t byteOff, uint64_t value) {
    (void)dev;
    if (!inst.wb_cpu || byteOff + 8u > kSDMAWBPageBytes) return;
    *reinterpret_cast<volatile uint64_t *>(static_cast<uint8_t *>(inst.wb_cpu) + byteOff) = value;
    sysmem_wmb();
}

kern_return_t sdma_alloc_storage(DeviceContext &dev, SDMAInstance &inst, GMCContext &gmc);
void sdma_release_storage(GMCContext &gmc, SDMAInstance &inst);
kern_return_t sdma_engine_halt(const DeviceContext &dev, uint32_t instance, bool halt);
kern_return_t sdma_gfx_stop_instance(const DeviceContext &dev, uint32_t instance);
kern_return_t sdma_gfx_resume_instance(const DeviceContext &dev, SDMAInstance &inst);
kern_return_t sdma_quiesce_for_teardown(const DeviceContext &dev, SDMAInstance &inst);

uint32_t sdma_ring_write(const DeviceContext &dev, SDMAInstance &inst,
                         const uint32_t *src, uint32_t dwords);
kern_return_t sdma_kick_doorbell(const DeviceContext &dev, const SDMAInstance &inst);
kern_return_t sdma_q1_kick_doorbell_only(const DeviceContext &dev, const SDMAInstance &inst,
                                         uint64_t wptr_dwords, uint32_t doorbell_index);
bool sdma_doorbells_proven(const DeviceContext &dev, const SDMAContext &sdma);

struct SDMALinearCopyOp {
    uint64_t src_bus;
    uint64_t dst_bus;
    uint32_t byte_count;
    uint32_t meta_config { 0u };
};

kern_return_t sdma_ring_test(const DeviceContext &dev, SDMAInstance &inst, uint64_t timeout_us);
kern_return_t sdma_copy_linear_test(const DeviceContext &dev, SDMAInstance &inst,
                                    uint64_t src_bus, uint64_t dst_bus,
                                    uint32_t byte_count, uint64_t timeout_us);
kern_return_t sdma_copy_linear_batch(const DeviceContext &dev, SDMAInstance &inst,
                                     const SDMALinearCopyOp *ops, uint32_t count,
                                     uint64_t timeout_us);
kern_return_t sdma_copy_tiled_sub_window(const DeviceContext &dev, SDMAInstance &inst,
                                         const SDMATiledSubWindowOp &op,
                                         uint64_t timeout_us);
kern_return_t sdma_vram_copy_test(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst,
                                  SDMACopyResult *out);
kern_return_t sdma_vram_copy_sweep(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst);
kern_return_t sdma_q1_self_test(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst,
                                SDMAQ1TestResult *out);
kern_return_t sdma_qn_self_test(DeviceContext &dev, GMCContext &gmc, SDMAContext &sdma);
kern_return_t sdma_srbm_self_test(DeviceContext &dev, GMCContext &gmc, SDMAInstance &inst,
                                  SDMASRBMTestResult *out);

struct SDMAExtQueueConfig {
    uint64_t ring_gpu_va;
    uint32_t ring_size_dwords;
    uint64_t rptr_gpu_addr;
    uint64_t wptr_poll_gpu_addr;
    uint32_t doorbell_dword;
    uint32_t vmid;
    bool     privileged;
    bool     enable_ib;
};

bool sdma_ext_doorbell_in_nbif_range(const DeviceContext &dev, uint32_t doorbell_dword);
kern_return_t sdma_ext_queue_program(const DeviceContext &dev, uint32_t instance,
                                     uint32_t queue_idx, const SDMAExtQueueConfig &cfg,
                                     bool callerHoldsGfxOff = false);
kern_return_t sdma_ext_queue_quiesce(const DeviceContext &dev, uint32_t instance,
                                     uint32_t queue_idx, uint64_t timeout_us,
                                     bool callerHoldsGfxOff = false);
kern_return_t sdma_ext_queue_kick_doorbell(const DeviceContext &dev, uint32_t doorbell_dword,
                                           uint64_t wptr_bytes);

void sdma_log_status(const DeviceContext &dev, uint32_t instance);
kern_return_t sdma_init_full(DeviceContext &dev, PSPContext &psp, GMCContext &gmc, SDMAContext &sdma);

} // namespace amdgpu
