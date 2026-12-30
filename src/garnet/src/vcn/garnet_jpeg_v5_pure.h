#ifndef GARNET_JPEG_V5_PURE_H
#define GARNET_JPEG_V5_PURE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include "amd/garnet_boot_default_pure.h"
extern "C" {
#endif

/*
 * VCN 5.0 / JPEG 5.0 (RDECODE_JPEG_VER_3) opt-in gate, JRBC ring packet
 * helpers, and register allowlist shared between kernel and host tests.
 */

#define GARNET_JPEG5_MAX_IB_DWORDS          128u
#define GARNET_JPEG5_MIN_IB_DWORDS          40u
#define GARNET_JPEG5_MAX_BITSTREAM_BYTES    (64u * 1024u * 1024u)
#define GARNET_JPEG5_MAX_OUTPUT_BYTES       (256u * 1024u * 1024u)
#define GARNET_JPEG5_MAX_DIM                16384u
#define GARNET_JPEG5_MAX_PITCH              65536u
#define GARNET_JPEG5_RING_FETCH_DWORDS      16u
#define GARNET_JPEG5_SUBMIT_BLOCK_DWORDS    64u
#define GARNET_JPEG5_RING_BYTES             16384u
#define GARNET_JPEG5_RING_DWORDS            (GARNET_JPEG5_RING_BYTES / 4u)
#define GARNET_JPEG5_FENCE_BYTES            4096u
#define GARNET_JPEG5_SCRATCH_BYTES          4096u
/* One kernel-owned IB per ring block, so a validated IB cannot change before it runs. */
#define GARNET_JPEG5_IB_SLOTS               (GARNET_JPEG5_RING_DWORDS / GARNET_JPEG5_SUBMIT_BLOCK_DWORDS)
#define GARNET_JPEG5_IB_SLOT_BYTES          (GARNET_JPEG5_MAX_IB_DWORDS * 4u)
#define GARNET_JPEG5_IB_ALIGN_DWORDS        16u
#define GARNET_JPEG5_VRAM_BYTES             (GARNET_JPEG5_RING_BYTES + GARNET_JPEG5_FENCE_BYTES + GARNET_JPEG5_SCRATCH_BYTES + \
                                             GARNET_JPEG5_IB_SLOTS * GARNET_JPEG5_IB_SLOT_BYTES)
#define GARNET_JPEG5_DOORBELL_ENABLE        (1u << 30)
#define GARNET_JPEG5_IH_SRCID_DECODE        153u
/* JPEG 5.0.0 has one decode engine, also on chips with two VCN instances. */
#define GARNET_JPEG5_MAX_INSTANCES          1u

#define GARNET_JPEG5_PKTJ_REG_MASK          0x0003FFFFu
#define GARNET_JPEG5_PKTJ_RES_MASK          0x00FC0000u
#define GARNET_JPEG5_PKTJ_COND_SHIFT        24u
#define GARNET_JPEG5_PKTJ_COND_MASK         0x0Fu
#define GARNET_JPEG5_PKTJ_TYPE_SHIFT        28u
#define GARNET_JPEG5_PKTJ_TYPE_MASK         0x0Fu

#define GARNET_JPEG5_PKTJ_COND0             0u
#define GARNET_JPEG5_PKTJ_COND3             3u
#define GARNET_JPEG5_PKTJ_TYPE0             0u
#define GARNET_JPEG5_PKTJ_TYPE2             2u
#define GARNET_JPEG5_PKTJ_TYPE3             3u
#define GARNET_JPEG5_PKTJ_TYPE4             4u
#define GARNET_JPEG5_PKTJ_TYPE6             6u
#define GARNET_JPEG5_PKTJ_TYPE7             7u

#define GARNET_JPEG5_PKTJ_ENCODE(reg, cond, type) \
    (((uint32_t)(reg) & GARNET_JPEG5_PKTJ_REG_MASK) | \
     (((uint32_t)(cond) & GARNET_JPEG5_PKTJ_COND_MASK) << GARNET_JPEG5_PKTJ_COND_SHIFT) | \
     (((uint32_t)(type) & GARNET_JPEG5_PKTJ_TYPE_MASK) << GARNET_JPEG5_PKTJ_TYPE_SHIFT))

/*
 * MMIO dword offsets from the VCN BASE_IDX 1 segment, for WREG32/RREG32 only.
 * The JRBC sees the same registers at other addresses (GARNET_JPEG5_MM_* and
 * GARNET_JPEG5_PKT_*); those must never be added to the MMIO base.
 */
#define GARNET_JPEG5_MMIO_IPX_DLDO_CONFIG      0x0000u
#define GARNET_JPEG5_MMIO_IPX_DLDO_STATUS      0x0001u
#define GARNET_JPEG5_MMIO_JPEG_POWER_STATUS    0x0003u
#define GARNET_JPEG5_MMIO_JPEG_DB_CTRL         0x0068u
#define GARNET_JPEG5_MMIO_GFX10_ADDR_CONFIG    0x060au
#define GARNET_JPEG5_MMIO_JRBC_RB_WPTR         0x0640u
#define GARNET_JPEG5_MMIO_JRBC_RB_CNTL         0x0641u
#define GARNET_JPEG5_MMIO_JRBC_STATUS          0x0649u
#define GARNET_JPEG5_MMIO_JRBC_RB_RPTR         0x064au
#define GARNET_JPEG5_MMIO_JRBC_RB_SIZE         0x0653u
#define GARNET_JPEG5_MMIO_LMI_JRBC_RB_VMID     0x0665u
#define GARNET_JPEG5_MMIO_LMI_JRBC_RB_BAR_LO   0x0669u
#define GARNET_JPEG5_MMIO_LMI_JRBC_RB_BAR_HI   0x066au
#define GARNET_JPEG5_MMIO_JMI_CNTL             0x06ceu
#define GARNET_JPEG5_MMIO_JPEG_SYS_INT_EN      0x0701u
#define GARNET_JPEG5_MMIO_JPEG_CGC_GATE        0x0720u
#define GARNET_JPEG5_MMIO_JPEG_CGC_CTRL        0x0721u
#define GARNET_JPEG5_MMIO_LAST                 GARNET_JPEG5_MMIO_JPEG_CGC_CTRL

#define GARNET_JPEG5_DLDO_ONO1_ON              (1u << 4)
#define GARNET_JPEG5_DLDO_ONO1_OFF             (2u << 4)
#define GARNET_JPEG5_DLDO_STATUS_ONO1          (1u << 2)
#define GARNET_JPEG5_POWER_STATUS_ANTI_HANG    (1u << 0)
#define GARNET_JPEG5_RB_NO_FETCH               (1u << 0)
#define GARNET_JPEG5_RB_RPTR_WR_EN             (1u << 1)
#define GARNET_JPEG5_JMI_SOFT_RESET            (1u << 0)
#define GARNET_JPEG5_SYS_INT_DJRBC0            (1u << 8)
#define GARNET_JPEG5_CGC_GATE_BLOCKS           0x00000701u
#define GARNET_JPEG5_CGC_CTRL_DEC_MODE         (1u << 16)
#define GARNET_JPEG5_CGC_CTRL_ENC_MODE         (1u << 24)

/* Register addresses inside kernel ring packets. */
#define GARNET_JPEG5_PKT_GPCOM_CMD             0x404du
#define GARNET_JPEG5_PKT_GPCOM_DATA0           0x404eu
#define GARNET_JPEG5_PKT_GPCOM_DATA1           0x404fu
#define GARNET_JPEG5_PKT_JRBC_IB_SIZE          0x4082u
#define GARNET_JPEG5_PKT_JRBC_RB_REF_DATA      0x4084u
#define GARNET_JPEG5_PKT_JRBC_RB_COND_RD_TIMER 0x4085u
#define GARNET_JPEG5_PKT_JRBC_STATUS           0x4089u
#define GARNET_JPEG5_PKT_LMI_JRBC_IB_VMID      0x40a4u
#define GARNET_JPEG5_PKT_LMI_JPEG_VMID         0x40a6u
#define GARNET_JPEG5_PKT_LMI_RB_MEM_WR_BAR_LO  0x40abu
#define GARNET_JPEG5_PKT_LMI_RB_MEM_WR_BAR_HI  0x40acu
#define GARNET_JPEG5_PKT_LMI_IB_BAR_LO         0x40b6u
#define GARNET_JPEG5_PKT_LMI_IB_BAR_HI         0x40b7u
#define GARNET_JPEG5_PKT_LMI_RB_MEM_RD_BAR_LO  0x42d4u
#define GARNET_JPEG5_PKT_LMI_RB_MEM_RD_BAR_HI  0x42d5u
#define GARNET_JPEG5_PKT_EXTERNAL_REG_WRITE    0x18000u
#define GARNET_JPEG5_PKT_EXTERNAL_REG          0x1bfffu
#define GARNET_JPEG5_MMHUB_DEEPSLEEP_IB        0x69004u /* byte address, MMHUB 4.1.0 */
#define GARNET_JPEG5_MMHUB_DEEPSLEEP_JPEG      0x00010000u

/* Register addresses inside a user IB; checked by validate_jpeg5_ib(). */
#define GARNET_JPEG5_MM_CNTL                0x4000u
#define GARNET_JPEG5_MM_RB_BASE             0x4001u
#define GARNET_JPEG5_MM_RB_WPTR             0x4002u
#define GARNET_JPEG5_MM_RB_RPTR             0x4003u
#define GARNET_JPEG5_MM_RB_SIZE             0x4004u
#define GARNET_JPEG5_MM_INT_EN              0x400au
#define GARNET_JPEG5_MM_INT_STAT            0x400bu
#define GARNET_JPEG5_MM_TIER_CNTL2_1        0x400eu
#define GARNET_JPEG5_MM_FC_VUP_COEF_CNTL0   0x4010u
#define GARNET_JPEG5_MM_FC_VUP_COEF_CNTL1   0x4011u
#define GARNET_JPEG5_MM_FC_VUP_COEF_CNTL2   0x4012u
#define GARNET_JPEG5_MM_FC_VUP_COEF_CNTL3   0x4013u
#define GARNET_JPEG5_MM_FC_HUP_COEF_CNTL0   0x4014u
#define GARNET_JPEG5_MM_FC_HUP_COEF_CNTL1   0x4015u
#define GARNET_JPEG5_MM_FC_HUP_COEF_CNTL2   0x4016u
#define GARNET_JPEG5_MM_FC_HUP_COEF_CNTL3   0x4017u
#define GARNET_JPEG5_MM_FC_R_COEF           0x4018u
#define GARNET_JPEG5_MM_FC_G_COEF           0x4019u
#define GARNET_JPEG5_MM_FC_B_COEF           0x401au
#define GARNET_JPEG5_MM_ROI_CROP_START      0x401bu
#define GARNET_JPEG5_MM_ROI_CROP_STRIDE     0x401cu
#define GARNET_JPEG5_MM_OUTBUF_CNTL_1       0x4040u
#define GARNET_JPEG5_MM_OUTBUF_WPTR_1       0x4041u
#define GARNET_JPEG5_MM_OUTBUF_RPTR_1       0x4042u
#define GARNET_JPEG5_MM_PITCH_1             0x4043u
#define GARNET_JPEG5_MM_UV_PITCH_1          0x4044u
#define GARNET_JPEG5_MM_DEC_Y_TILING_1      0x4048u
#define GARNET_JPEG5_MM_DEC_UV_TILING_1     0x4049u
#define GARNET_JPEG5_MM_DEC_ADDR_MODE_1     0x404bu
#define GARNET_JPEG5_MM_DEC_SOFT_RST_1      0x4051u
#define GARNET_JPEG5_MM_FC_SPS_INFO         0x4052u
#define GARNET_JPEG5_MM_JRBC_COND_RD_TIMER  0x408eu
#define GARNET_JPEG5_MM_JRBC_REF_DATA       0x408fu
#define GARNET_JPEG5_MM_LMI_RD_BAR_LO_1     0x40b2u
#define GARNET_JPEG5_MM_LMI_RD_BAR_HI_1     0x40b3u
#define GARNET_JPEG5_MM_LMI_WR_BAR_LO_1     0x40b4u
#define GARNET_JPEG5_MM_LMI_WR_BAR_HI_1     0x40b5u
#define GARNET_JPEG5_MM_FC_TIMEOUT_CNT      0x4183u
#define GARNET_JPEG5_MM_LUMA_BASE0_0        0x41c0u
#define GARNET_JPEG5_MM_CHROMA_BASE0_0      0x41c1u
#define GARNET_JPEG5_MM_CHROMAV_BASE0_0     0x41c2u

/* Hardware submission defaults ON; explicit boot-arg garnet-jpeg=0 disables. */
static inline uint32_t garnet_jpeg_boot_default(int present, uint32_t value) {
#ifdef __cplusplus
    return garnetboot::on_unless_zero(present != 0, value) ? 1u : 0u;
#else
    return (!present || value != 0u) ? 1u : 0u;
#endif
}

static inline int garnet_jpeg_hw_admit(int bootArgOn, int vcnReady, int suspended, int hung) {
    return (bootArgOn != 0 && vcnReady != 0 && suspended == 0 && hung == 0) ? 1 : 0;
}

static inline int garnet_jpeg5_reg_write_allowed(uint32_t reg) {
    switch (reg) {
    case GARNET_JPEG5_MM_CNTL:
    case GARNET_JPEG5_MM_RB_BASE:
    case GARNET_JPEG5_MM_RB_WPTR:
    case GARNET_JPEG5_MM_RB_SIZE:
    case GARNET_JPEG5_MM_INT_EN:
    case GARNET_JPEG5_MM_TIER_CNTL2_1:
    case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL0:
    case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL1:
    case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL2:
    case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL3:
    case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL0:
    case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL1:
    case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL2:
    case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL3:
    case GARNET_JPEG5_MM_FC_R_COEF:
    case GARNET_JPEG5_MM_FC_G_COEF:
    case GARNET_JPEG5_MM_FC_B_COEF:
    case GARNET_JPEG5_MM_ROI_CROP_START:
    case GARNET_JPEG5_MM_ROI_CROP_STRIDE:
    case GARNET_JPEG5_MM_OUTBUF_CNTL_1:
    case GARNET_JPEG5_MM_OUTBUF_RPTR_1:
    case GARNET_JPEG5_MM_PITCH_1:
    case GARNET_JPEG5_MM_UV_PITCH_1:
    case GARNET_JPEG5_MM_DEC_Y_TILING_1:
    case GARNET_JPEG5_MM_DEC_UV_TILING_1:
    case GARNET_JPEG5_MM_DEC_ADDR_MODE_1:
    case GARNET_JPEG5_MM_DEC_SOFT_RST_1:
    case GARNET_JPEG5_MM_FC_SPS_INFO:
    case GARNET_JPEG5_MM_JRBC_COND_RD_TIMER:
    case GARNET_JPEG5_MM_JRBC_REF_DATA:
    case GARNET_JPEG5_MM_LMI_RD_BAR_LO_1:
    case GARNET_JPEG5_MM_LMI_RD_BAR_HI_1:
    case GARNET_JPEG5_MM_LMI_WR_BAR_LO_1:
    case GARNET_JPEG5_MM_LMI_WR_BAR_HI_1:
    case GARNET_JPEG5_MM_FC_TIMEOUT_CNT:
    case GARNET_JPEG5_MM_LUMA_BASE0_0:
    case GARNET_JPEG5_MM_CHROMA_BASE0_0:
    case GARNET_JPEG5_MM_CHROMAV_BASE0_0:
        return 1;
    default:
        return 0;
    }
}

static inline int garnet_jpeg5_reg_wait_allowed(uint32_t reg) {
    switch (reg) {
    case GARNET_JPEG5_MM_DEC_SOFT_RST_1:
    case GARNET_JPEG5_MM_RB_RPTR:
    case GARNET_JPEG5_MM_OUTBUF_WPTR_1:
    case GARNET_JPEG5_MM_INT_STAT:
        return 1;
    default:
        return 0;
    }
}

static inline int garnet_jpeg5_ring_reserve(uint32_t rptr, uint32_t wptr,
                                            uint32_t ringDwords, uint32_t needDwords,
                                            uint32_t *outOffset) {
    if (!outOffset || ringDwords < 32u || (ringDwords & (ringDwords - 1u)) != 0u) return 0;
    if (needDwords == 0u || needDwords >= ringDwords || (needDwords & 1u) != 0u) return 0;
    if ((rptr & 1u) != 0u || (wptr & 1u) != 0u) return 0;
    const uint32_t mask = ringDwords - 1u;
    const uint32_t used = (wptr - rptr) & mask;
    /* Keep at least 2 dwords free so full and empty ring states never alias. */
    if (used + needDwords + 2u > ringDwords) return 0;
    *outOffset = wptr & mask;
    return 1;
}

typedef struct garnet_jpeg5_vram_layout {
    uint64_t ring;
    uint64_t fence;
    uint64_t scratch;
    uint64_t ibs;
} garnet_jpeg5_vram_layout_t;

static inline int garnet_jpeg5_make_vram_layout(uint64_t baseVa, uint64_t bytes,
                                                garnet_jpeg5_vram_layout_t *out) {
    if (!out || baseVa == 0ull || (baseVa & 4095ull) != 0ull || bytes < GARNET_JPEG5_VRAM_BYTES) {
        return 0;
    }
    if (baseVa > UINT64_MAX - GARNET_JPEG5_VRAM_BYTES) return 0;
    out->ring    = baseVa;
    out->fence   = baseVa + GARNET_JPEG5_RING_BYTES;
    out->scratch = out->fence + GARNET_JPEG5_FENCE_BYTES;
    out->ibs     = out->scratch + GARNET_JPEG5_SCRATCH_BYTES;
    return 1;
}

static inline uint32_t garnet_jpeg5_doorbell_ctrl(uint32_t doorbellIndex) {
    return (doorbellIndex << 2) | GARNET_JPEG5_DOORBELL_ENABLE;
}

/*
 * Refcounted SMU PowerUpJpeg (0x2C) / PowerDownJpeg (0x2D) power-gating state.
 * Callers hold the VCN/JPEG device lock across all transitions.
 */
typedef struct garnet_jpeg_pg_state {
    uint32_t refcount;
    uint32_t powered;
    uint32_t suspended;
    uint32_t power_up_count;
    uint32_t power_down_count;
    uint32_t power_err_count;
    uint64_t idle_deadline;
} garnet_jpeg_pg_state_t;

static inline void garnet_jpeg_pg_init(garnet_jpeg_pg_state_t *st) {
    if (!st) return;
    st->refcount = 0u;
    st->powered = 0u;
    st->suspended = 0u;
    st->power_up_count = 0u;
    st->power_down_count = 0u;
    st->power_err_count = 0u;
    st->idle_deadline = 0ull;
}

/*
 * Acquire a JPEG power reference. Returns 1 on success; sets *needPowerUp = 1
 * when the caller must issue SMU PowerUpJpeg (0x2C) and then call
 * garnet_jpeg_pg_commit_powerup(). Fails closed (0) when suspended or saturated.
 */
static inline int garnet_jpeg_pg_acquire(garnet_jpeg_pg_state_t *st, int *needPowerUp) {
    if (!st || !needPowerUp) return 0;
    *needPowerUp = 0;
    if (st->suspended != 0u || st->refcount == UINT32_MAX) return 0;
    st->idle_deadline = 0ull;
    if (st->powered == 0u) {
        *needPowerUp = 1;
        return 1;
    }
    ++st->refcount;
    return 1;
}

static inline void garnet_jpeg_pg_commit_powerup(garnet_jpeg_pg_state_t *st, int ok) {
    if (!st) return;
    if (ok) {
        st->powered = 1u;
        ++st->refcount;
        ++st->power_up_count;
        st->idle_deadline = 0ull;
    } else {
        ++st->power_err_count;
    }
}

static inline void garnet_jpeg_pg_release(garnet_jpeg_pg_state_t *st, uint64_t now, uint64_t idleDelay) {
    if (!st) return;
    if (st->refcount > 0u) --st->refcount;
    if (st->refcount == 0u && st->powered != 0u) {
        st->idle_deadline = (now <= UINT64_MAX - idleDelay) ? (now + idleDelay) : UINT64_MAX;
    }
}

static inline int garnet_jpeg_pg_idle_ready(const garnet_jpeg_pg_state_t *st,
                                            uint64_t now, uint64_t retired, uint64_t emitted) {
    if (!st) return 0;
    return (st->powered != 0u && st->suspended == 0u && st->refcount == 0u &&
            st->idle_deadline != 0ull && now >= st->idle_deadline && retired == emitted) ? 1 : 0;
}

static inline void garnet_jpeg_pg_commit_powerdown(garnet_jpeg_pg_state_t *st, int ok) {
    if (!st) return;
    if (ok) {
        st->powered = 0u;
        st->refcount = 0u;
        st->idle_deadline = 0ull;
        ++st->power_down_count;
    } else {
        ++st->power_err_count;
    }
}

static inline void garnet_jpeg_pg_suspend(garnet_jpeg_pg_state_t *st) {
    if (!st) return;
    st->suspended = 1u;
    st->idle_deadline = 0ull;
}

static inline void garnet_jpeg_pg_resume(garnet_jpeg_pg_state_t *st, int hwReset) {
    if (!st) return;
    st->suspended = 0u;
    st->idle_deadline = 0ull;
    if (hwReset) {
        st->powered = 0u;
        st->refcount = 0u;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_JPEG_V5_PURE_H */
