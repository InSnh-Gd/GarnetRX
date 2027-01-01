/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet contributors */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dcn41.h"

static unsigned g_checks = 0u;
static unsigned g_failures = 0u;

#define EXPECT_TRUE(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

#define EXPECT_EQ_U64(got, exp) do { \
    uint64_t _got = (uint64_t)(got); \
    uint64_t _exp = (uint64_t)(exp); \
    g_checks++; \
    if (_got != _exp) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == 0x%llx (expected 0x%llx)\n", \
                __FILE__, __LINE__, #got, \
                (unsigned long long)_got, (unsigned long long)_exp); \
    } \
} while (0)

#define EXPECT_EQ_INT(got, exp) do { \
    int _got = (int)(got); \
    int _exp = (int)(exp); \
    g_checks++; \
    if (_got != _exp) { \
        g_failures++; \
        fprintf(stderr, "FAIL %s:%d: %s == %d (expected %d)\n", \
                __FILE__, __LINE__, #got, _got, _exp); \
    } \
} while (0)

#define MOCK_MMIO_DWORDS 0x10000u
#define MOCK_LOG_CAP     1024u

struct mmio_op {
    char     kind;
    uint32_t addr;
    uint32_t val;
};

struct mock_hw {
    uint32_t       regs[MOCK_MMIO_DWORDS];
    struct mmio_op log[MOCK_LOG_CAP];
    uint32_t       nops;
    uint32_t       lock_poll_addr;
    uint32_t       lock_rise_on_read;
    uint32_t       lock_reads_seen;
    uint32_t       dead_read_addr;
};

static const uint32_t k_std_segs[DCN41_NUM_SEGS] = {
    0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
};

static void mock_reset(struct mock_hw *hw)
{
    memset(hw, 0, sizeof(*hw));
}

static void mock_clear_log(struct mock_hw *hw)
{
    hw->nops = 0u;
    hw->lock_poll_addr = 0u;
    hw->lock_rise_on_read = 0u;
    hw->lock_reads_seen = 0u;
    hw->dead_read_addr = 0u;
}

static void mock_record(struct mock_hw *hw, char kind, uint32_t addr, uint32_t val)
{
    if (hw->nops < MOCK_LOG_CAP) {
        hw->log[hw->nops].kind = kind;
        hw->log[hw->nops].addr = addr;
        hw->log[hw->nops].val = val;
    }
    hw->nops++;
}

static uint32_t mock_rreg(void *ctx, uint32_t dword_addr)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    uint32_t val = (dword_addr < MOCK_MMIO_DWORDS) ? hw->regs[dword_addr] : 0xffffffffu;

    if (hw->dead_read_addr != 0u && dword_addr == hw->dead_read_addr) {
        val = 0xffffffffu;
    } else if (hw->lock_rise_on_read != 0u && dword_addr == hw->lock_poll_addr) {
        hw->lock_reads_seen++;
        if (hw->lock_reads_seen >= hw->lock_rise_on_read) {
            val |= DCN41_OTG_OTG_MASTER_UPDATE_LOCK__UPDATE_LOCK_STATUS_MASK;
            if (dword_addr < MOCK_MMIO_DWORDS) {
                hw->regs[dword_addr] = val;
            }
        }
    }
    mock_record(hw, 'R', dword_addr, val);
    return val;
}

static void mock_wreg(void *ctx, uint32_t dword_addr, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;

    if (dword_addr < MOCK_MMIO_DWORDS) {
        hw->regs[dword_addr] = val;
    }
    mock_record(hw, 'W', dword_addr, val);
}

static void mock_udelay(void *ctx, uint32_t us)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    mock_record(hw, 'D', 0u, us);
}

static uint32_t count_ops(const struct mock_hw *hw, char kind)
{
    uint32_t n = 0u;
    uint32_t cap = (hw->nops < MOCK_LOG_CAP) ? hw->nops : MOCK_LOG_CAP;
    for (uint32_t i = 0u; i < cap; i++) {
        if (hw->log[i].kind == kind) {
            n++;
        }
    }
    return n;
}

static int init_std_dev(struct dcn41_dev *dev, struct mock_hw *hw)
{
    return dcn41_dev_init(dev, hw, mock_rreg, mock_wreg, mock_udelay,
                          k_std_segs, 0x100000u, 0u);
}

static void test_dev_init(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_dev zeroed;

    mock_reset(hw);
    EXPECT_EQ_INT(init_std_dev(&dev, hw), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 0u);

    /* Reject NULL callbacks/pointers and zero window */
    EXPECT_EQ_INT(dcn41_dev_init(NULL, hw, mock_rreg, mock_wreg, mock_udelay,
                                 k_std_segs, 0x100000u, 0u), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, NULL, mock_wreg, mock_udelay,
                                 k_std_segs, 0x100000u, 0u), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, NULL, mock_udelay,
                                 k_std_segs, 0x100000u, 0u), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, NULL,
                                 k_std_segs, 0x100000u, 0u), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                 NULL, 0x100000u, 0u), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                 k_std_segs, 0u, 0u), DCN41_E_ARG);

    /* Reject any single perturbed segment unless ALLOW_OTHER_BASES is set */
    for (uint32_t idx = 0u; idx < DCN41_NUM_SEGS; idx++) {
        uint32_t alt[DCN41_NUM_SEGS];
        memcpy(alt, k_std_segs, sizeof(alt));
        alt[idx] += 4u;
        EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                     alt, 0x100000u, 0u), DCN41_E_BASES);
        EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                     alt, 0x100000u, DCN41_F_ALLOW_OTHER_BASES), DCN41_OK);
    }

    /* Window boundary: seg[2] + DCN41_MAX_OFFSET_BASE2 == 0x34c0 + 0x1d10 == 0x51d0 */
    EXPECT_EQ_U64(k_std_segs[2] + DCN41_MAX_OFFSET_BASE2, 0x51d0u);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                 k_std_segs, 0x51d0u, 0u), DCN41_E_WINDOW);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                 k_std_segs, 0x51d1u, 0u), DCN41_OK);

    /* Uninitialized device refuses operations with zero I/O */
    memset(&zeroed, 0, sizeof(zeroed));
    EXPECT_EQ_INT(dcn41_otg_unlock(&zeroed, 0u), DCN41_E_UNINIT);
    EXPECT_EQ_U64(hw->nops, 0u);
}

static void test_address_resolution_and_offsets(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_dev uninit;

    mock_reset(hw);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, mock_rreg, mock_wreg, mock_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);
    memset(&uninit, 0, sizeof(uninit));

    EXPECT_EQ_U64(DCN41_BASE_IDX_USED_MASK, 0x4u);
    EXPECT_EQ_U64(DCN41_BASE_IDX_READ_MASK, 0xEu);

    /* Read-only vs write address resolution across base indices */
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x80u, 1u), 0x00000140u);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x1b43u, 2u), 0x00005003u);
    EXPECT_EQ_U64(dcn41_abs(&dev, 0x1b43u, 2u), 0x00005003u);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10u, 3u), 0x00009010u);

    /* Rejected base indices, sentinels, uninit, NULL, and window bounds */
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10u, 0u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10u, 4u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10u, 5u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10u, 0xffffffffu), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, DCN41_BAD_OFFSET, 2u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(&uninit, 0x10u, 2u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(NULL, 0x10u, 2u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs(&uninit, 0x10u, 2u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs(NULL, 0x10u, 2u), DCN41_BAD_OFFSET);

    /* Exact window boundary on BASE_IDX 1 */
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10000u - 0xc0u, 1u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(dcn41_abs_rd(&dev, 0x10000u - 0xc0u - 1u, 1u), 0xffffu);

    /* Write resolver must reject BASE_IDX 1 and 3 over 0..0x3ff while read maps BASE_IDX 1 */
    for (uint32_t off = 0u; off <= 0x3ffu; off++) {
        EXPECT_EQ_U64(dcn41_abs(&dev, off, 1u), DCN41_BAD_OFFSET);
        EXPECT_EQ_U64(dcn41_abs(&dev, off, 3u), DCN41_BAD_OFFSET);
        EXPECT_EQ_U64(dcn41_abs_rd(&dev, off, 1u), 0xc0u + off);
    }

    /* Hand-derived hardware register offsets and field masks */
    EXPECT_EQ_U64(DCN41_OTG_OTG_CONTROL(0u), 0x1b43u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_CONTROL(1u), 0x1bc3u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_CONTROL(3u), 0x1cc3u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_CONTROL(4u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(DCN41_OTG_OTG_CONTROL__OTG_MASTER_EN_MASK, 0x1u);

    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_FRAME_COUNT(0u), 0x1b4du);
    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_FRAME_COUNT(1u), 0x1bcdu);
    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_FRAME_COUNT(3u), 0x1ccdu);
    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_FRAME_COUNT(4u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(DCN41_FRAME_COUNT_MASK, 0x00ffffffu);

    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_POSITION(0u), 0x1b4au);
    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_POSITION(1u), 0x1bcau);
    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_POSITION(3u), 0x1ccau);
    EXPECT_EQ_U64(DCN41_OTG_OTG_STATUS_POSITION(4u), DCN41_BAD_OFFSET);

    EXPECT_EQ_U64(DCN41_OTG_OTG_H_TOTAL(0u), 0x1b2au);
    EXPECT_EQ_U64(DCN41_OTG_OTG_H_TOTAL(1u), 0x1baau);
    EXPECT_EQ_U64(DCN41_OTG_OTG_H_TOTAL(3u), 0x1caau);
    EXPECT_EQ_U64(DCN41_OTG_OTG_V_TOTAL(0u), 0x1b2fu);
    EXPECT_EQ_U64(DCN41_OTG_OTG_V_TOTAL(1u), 0x1bafu);
    EXPECT_EQ_U64(DCN41_OTG_OTG_V_TOTAL(3u), 0x1cafu);

    EXPECT_EQ_U64(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS(0u), 0x1b88u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS(1u), 0x1c08u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS(3u), 0x1d08u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_MASTER_UPDATE_LOCK(0u), 0x1b89u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_MASTER_UPDATE_LOCK(1u), 0x1c09u);
    EXPECT_EQ_U64(DCN41_OTG_OTG_MASTER_UPDATE_LOCK(3u), 0x1d09u);

    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(0u), 0x060au);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(3u), 0x089eu);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(4u), DCN41_BAD_OFFSET);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH(0u), 0x060bu);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH(3u), 0x089fu);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(0u), 0x0613u);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(3u), 0x08a7u);
    EXPECT_EQ_U64(DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(4u), DCN41_BAD_OFFSET);

    EXPECT_EQ_U64(DCN41_HUBP_DCHUBP_CNTL(0u), 0x05f4u);
    EXPECT_EQ_U64(DCN41_HUBP_DCHUBP_CNTL(3u), 0x0888u);
    EXPECT_EQ_U64(DCN41_HUBP_DCHUBP_CNTL(4u), DCN41_BAD_OFFSET);

    EXPECT_EQ_U64(DCN41_DMCUB_INBOX1_WPTR, 0x01d6u);
    EXPECT_EQ_U64(DCN41_DMCUB_CNTL, 0x01f6u);
    EXPECT_EQ_U64(dcn41_abs(&dev, DCN41_DMCUB_INBOX1_WPTR, DCN41_DMCUB_INBOX1_WPTR_BASE_IDX), 0x3696u);
    EXPECT_EQ_U64(dcn41_abs(&dev, DCN41_DMCUB_CNTL, DCN41_DMCUB_CNTL_BASE_IDX), 0x36b6u);
    EXPECT_EQ_U64(hw->nops, 0u);
}

static void test_ih_classification(void)
{
    struct dcn41_irq q;

    q = dcn41_ih_to_irq(4u, 0x3cu, 0u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_VSTARTUP);
    EXPECT_EQ_U64(q.inst, 0u);

    q = dcn41_ih_to_irq(4u, 0x3fu, 0u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_VSTARTUP);
    EXPECT_EQ_U64(q.inst, 3u);

    q = dcn41_ih_to_irq(4u, 0x57u, 0u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_VUPDATE_NO_LOCK);
    EXPECT_EQ_U64(q.inst, 0u);

    q = dcn41_ih_to_irq(4u, 0x4fu, 0u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_PFLIP);
    EXPECT_EQ_U64(q.inst, 0u);

    q = dcn41_ih_to_irq(4u, 0x55u, 0u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_NONE);

    q = dcn41_ih_to_irq(4u, 0x09u, 2u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_HPD);
    EXPECT_EQ_U64(q.inst, 2u);

    q = dcn41_ih_to_irq(4u, 0x09u, 7u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_HPD_RX);
    EXPECT_EQ_U64(q.inst, 1u);

    q = dcn41_ih_to_irq(4u, 0x09u, 12u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_NONE);

    q = dcn41_ih_to_irq(4u, 0x68u, 8u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_DMCUB_OUTBOX);
    EXPECT_EQ_U64(q.inst, 0u);

    q = dcn41_ih_to_irq(4u, 0x38u, 0u);
    EXPECT_EQ_U64(q.kind, DCN41_IRQ_VLINE0);
    EXPECT_EQ_U64(q.inst, 5u);

    for (uint32_t sid = 0u; sid < 256u; sid++) {
        EXPECT_EQ_U64(dcn41_ih_to_irq(0x0au, sid, 0u).kind, DCN41_IRQ_NONE);
        EXPECT_EQ_U64(dcn41_ih_to_irq(0x14u, sid, 0u).kind, DCN41_IRQ_NONE);
    }
    EXPECT_EQ_U64(dcn41_ih_to_irq(4u, 181u, 0u).kind, DCN41_IRQ_NONE);
    EXPECT_EQ_U64(dcn41_ih_to_irq(4u, 49u, 0u).kind, DCN41_IRQ_NONE);
    EXPECT_EQ_U64(dcn41_ih_to_irq(4u, 0u, 0u).kind, DCN41_IRQ_NONE);
}

static void test_irq_sequences(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_irq vstart0 = { DCN41_IRQ_VSTARTUP, 0u };
    struct dcn41_irq bad_inst1 = { DCN41_IRQ_VSTARTUP, 4u };
    struct dcn41_irq bad_inst2 = { DCN41_IRQ_DMCUB_OUTBOX, 1u };
    struct dcn41_irq bad_kind1 = { DCN41_IRQ_VLINE0, 0u };
    struct dcn41_irq bad_kind2 = { DCN41_IRQ_NONE, 0u };
    struct dcn41_otg_irq_status st;

    mock_reset(hw);
    EXPECT_EQ_INT(init_std_dev(&dev, hw), DCN41_OK);

    /* Enable VSTARTUP on OTG0 with EVENT_OCCURRED already set: ack RMW then enable RMW */
    hw->regs[0x5048u] = 0x00000004u;
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_irq_set(&dev, vstart0, true), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 4u);
    EXPECT_EQ_INT(hw->log[0].kind, 'R');
    EXPECT_EQ_U64(hw->log[0].addr, 0x5048u);
    EXPECT_EQ_INT(hw->log[1].kind, 'W');
    EXPECT_EQ_U64(hw->log[1].addr, 0x5048u);
    EXPECT_EQ_U64(hw->log[1].val, 0x14u);
    EXPECT_EQ_INT(hw->log[2].kind, 'R');
    EXPECT_EQ_U64(hw->log[2].addr, 0x5048u);
    EXPECT_EQ_INT(hw->log[3].kind, 'W');
    EXPECT_EQ_U64(hw->log[3].addr, 0x5048u);
    EXPECT_EQ_U64(hw->log[3].val, 0x15u);

    /* Disable acks and clears INT_EN */
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_irq_set(&dev, vstart0, false), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 4u);
    EXPECT_EQ_U64(hw->log[3].val, 0x14u);

    /* Direct ack writes EVENT_CLEAR */
    hw->regs[0x5048u] = 0x00000005u;
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_irq_ack(&dev, vstart0), DCN41_OK);
    EXPECT_EQ_U64(hw->regs[0x5048u], 0x15u);

    /* Status decode of 0x900d in 1 read */
    hw->regs[0x5048u] = 0x0000900du;
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_otg_irq_status(&dev, 0u, &st), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 1u);
    EXPECT_EQ_U64(st.raw, 0x900du);
    EXPECT_EQ_U64(st.vstartup_int_en, 1u);
    EXPECT_EQ_U64(st.vstartup_occurred, 1u);
    EXPECT_EQ_U64(st.vstartup_int_status, 1u);
    EXPECT_EQ_U64(st.vupdate_no_lock_int_en, 1u);
    EXPECT_EQ_U64(st.vupdate_no_lock_occurred, 0u);
    EXPECT_EQ_U64(st.vupdate_no_lock_int_status, 1u);

    /* PCIe link-loss all-ones read fails closed instead of reporting active IRQs */
    hw->regs[0x5048u] = 0xFFFFFFFFu;
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_otg_irq_status(&dev, 0u, &st), DCN41_E_HW);
    EXPECT_EQ_U64(hw->nops, 1u);

    /* Refusals execute zero I/O */
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_irq_set(&dev, bad_inst1, true), DCN41_E_INST);
    EXPECT_EQ_INT(dcn41_irq_set(&dev, bad_inst2, true), DCN41_E_INST);
    EXPECT_EQ_INT(dcn41_irq_set(&dev, bad_kind1, true), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_irq_set(&dev, bad_kind2, true), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_irq_ack(&dev, bad_inst1), DCN41_E_INST);
    EXPECT_EQ_INT(dcn41_irq_ack(&dev, bad_kind1), DCN41_E_ARG);
    EXPECT_EQ_U64(hw->nops, 0u);
}

static void test_hubp_paths(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    bool pending = true;
    bool in_blank = false;
    uint64_t earliest = 0u;

    mock_reset(hw);
    EXPECT_EQ_INT(init_std_dev(&dev, hw), DCN41_OK);

    /* Linear preflight: pipe 0 TILING_CONFIG=0x3aa7, SURFACE_CONTROL=0x3ad2 */
    hw->regs[0x3aa7u] = 0x00000010u; /* SW_MODE == 0 with upper reserved bit set */
    hw->regs[0x3ad2u] = 0x00000001u; /* TMZ only, DCC bits clear */
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_hubp_require_linear(&dev, 0u), DCN41_OK);
    EXPECT_EQ_U64(count_ops(hw, 'W'), 0u);
    EXPECT_EQ_U64(count_ops(hw, 'D'), 0u);

    hw->regs[0x3aa7u] = 0x00000003u; /* non-zero SW_MODE (SW_64KB_2D) */
    EXPECT_EQ_INT(dcn41_hubp_require_linear(&dev, 0u), DCN41_E_STATE);
    EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_OK);

    hw->regs[0x3aa7u] = 0x00000002u; /* unsupported SW_4KB_2D */
    EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_E_STATE);

    hw->regs[0x3aa7u] = 0x00000080u; /* SW_LINEAR with upper bit preserved */
    EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_OK);
    EXPECT_EQ_INT(dcn41_hubp_set_sw_mode(&dev, 0u, 3u), DCN41_OK);
    EXPECT_EQ_U64(hw->regs[0x3aa7u], 0x00000083u);
    EXPECT_EQ_INT(dcn41_hubp_set_sw_mode(&dev, 0u, 0u), DCN41_OK);
    EXPECT_EQ_U64(hw->regs[0x3aa7u], 0x00000080u);
    EXPECT_EQ_INT(dcn41_hubp_set_sw_mode(&dev, 0u, 2u), DCN41_E_ARG);
    mock_clear_log(hw);

    hw->regs[0x3aa7u] = 0u;
    hw->regs[0x3ad2u] = 0x00000002u; /* PRIMARY_SURFACE_DCC_EN */
    EXPECT_EQ_INT(dcn41_hubp_require_linear(&dev, 0u), DCN41_E_STATE);
    EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_E_STATE);

    hw->regs[0x3ad2u] = 0x00000200u; /* SECONDARY_SURFACE_DCC_EN */
    EXPECT_EQ_INT(dcn41_hubp_require_linear(&dev, 0u), DCN41_E_STATE);

    hw->regs[0x3aa7u] = 0xffffffffu;
    hw->regs[0x3ad2u] = 0u;
    EXPECT_EQ_INT(dcn41_hubp_require_linear(&dev, 0u), DCN41_E_HW);

    hw->regs[0x3aa7u] = 0u;
    hw->regs[0x3ad2u] = 0xffffffffu;
    EXPECT_EQ_INT(dcn41_hubp_require_linear(&dev, 0u), DCN41_E_HW);
    EXPECT_EQ_U64(count_ops(hw, 'W'), 0u);

    /* Pending before any flip request returns DCN41_E_NOREQ */
    EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, 0u, &pending, &earliest), DCN41_E_NOREQ);

    /* Scanout window and VSync flip: 12 ops, HIGH before LOW */
    EXPECT_EQ_INT(dcn41_dev_set_scanout_window(&dev, 0x8000000000ULL, 0x8400000000ULL), DCN41_OK);
    hw->regs[0x3aa7u] = 0u;
    hw->regs[0x3ad2u] = 0u;
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x8012345600ULL, 0u, false, false), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 12u);
    {
        int hi_idx = -1;
        int lo_idx = -1;
        for (uint32_t i = 0u; i < hw->nops; i++) {
            if (hw->log[i].kind == 'W' && hw->log[i].addr == 0x3acbu) {
                hi_idx = (int)i;
            }
            if (hw->log[i].kind == 'W' && hw->log[i].addr == 0x3acau) {
                lo_idx = (int)i;
            }
        }
        EXPECT_TRUE(hi_idx >= 0 && lo_idx > hi_idx);
    }

    /* Immediate flip skips VMID RMW -> 10 ops */
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x8020000000ULL, 0u, false, true), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 10u);

    /* Pending states: mismatch -> pending; match + bit set -> pending; match + clear -> done */
    hw->regs[0x3adcu] = 0x10000000u;
    hw->regs[0x3addu] = 0x00000080u;
    hw->regs[0x3ad3u] = 0u;
    EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, 0u, &pending, &earliest), DCN41_OK);
    EXPECT_TRUE(pending);
    EXPECT_EQ_U64(earliest, 0x8010000000ULL);

    hw->regs[0x3adcu] = 0x20000000u;
    hw->regs[0x3addu] = 0x00000080u;
    hw->regs[0x3ad3u] = 0x00000100u; /* SURFACE_FLIP_PENDING */
    EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, 0u, &pending, &earliest), DCN41_OK);
    EXPECT_TRUE(pending);

    hw->regs[0x3ad3u] = 0u;
    EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, 0u, &pending, &earliest), DCN41_OK);
    EXPECT_TRUE(!pending);

    /* Power-gated pipe returns OK + pending=false with zero I/O */
    dev.hubp_power_gated[0] = 1u;
    pending = true;
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, 0u, &pending, &earliest), DCN41_OK);
    EXPECT_TRUE(!pending);
    EXPECT_EQ_U64(hw->nops, 0u);
    dev.hubp_power_gated[0] = 0u;

    /* Refusals execute zero I/O */
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0u, 0u, false, false), DCN41_E_ADDR);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, (1ULL << 48), 0u, false, false), DCN41_E_ADDR);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 4u, 0x8020000000ULL, 0u, false, false), DCN41_E_INST);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x8020000000ULL, 16u, false, false), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x7000000000ULL, 0u, false, false), DCN41_E_ADDR);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x8400000000ULL, 0u, false, false), DCN41_E_ADDR);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x001000000040ULL, 15u, false, false), DCN41_E_ADDR);
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, (1ULL << 48), 15u, false, false), DCN41_E_ADDR);
    EXPECT_EQ_U64(hw->nops, 0u);

    /* Non-zero VMID (GPUVM) accepts canonical 256B-aligned GPU VAs outside physical scanout bounds. */
    EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x001000000000ULL, 15u, false, false), DCN41_OK);

    /* Exact flip set validation and clearing */
    {
        uint64_t bad_three[3] = { 0x8000100000ULL, 0x8000200000ULL, 0x8000300000ULL };
        uint64_t outside[1] = { 0x7000100000ULL };
        uint64_t pair[2] = { 0x8001000000ULL, 0x8002000000ULL };

        EXPECT_EQ_INT(dcn41_dev_set_flip_exact(&dev, bad_three, 3u), DCN41_E_ARG);
        EXPECT_EQ_INT(dcn41_dev_set_flip_exact(&dev, outside, 1u), DCN41_E_ARG);
        EXPECT_EQ_INT(dcn41_dev_set_flip_exact(&dev, NULL, 1u), DCN41_E_ARG);
        EXPECT_EQ_INT(dcn41_dev_set_flip_exact(&dev, pair, 2u), DCN41_OK);

        mock_clear_log(hw);
        EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x8003000000ULL, 0u, false, true), DCN41_E_ADDR);
        EXPECT_EQ_U64(hw->nops, 0u);

        EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, pair[1], 0u, false, true), DCN41_OK);

        /* Clearing exact set restores window-only checks */
        EXPECT_EQ_INT(dcn41_dev_set_flip_exact(&dev, NULL, 0u), DCN41_OK);
        EXPECT_EQ_INT(dcn41_hubp_program_flip(&dev, 0u, 0x8003000000ULL, 0u, false, true), DCN41_OK);
    }

    /* Dead-read resilience across all 4 pipes */
    for (uint32_t pipe = 0u; pipe < DCN41_NUM_PIPES; pipe++) {
        uint32_t pri_lo = 0x34c0u + DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS(pipe);
        uint32_t pri_hi = 0x34c0u + DCN41_HUBPREQ_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH(pipe);
        uint32_t ear_lo = 0x34c0u + DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE(pipe);
        uint32_t ear_hi = 0x34c0u + DCN41_HUBPREQ_DCSURF_SURFACE_EARLIEST_INUSE_HIGH(pipe);
        uint32_t flp_ct = 0x34c0u + DCN41_HUBPREQ_DCSURF_FLIP_CONTROL(pipe);
        uint64_t out_addr = 0x1122334455667788ULL;
        uint64_t out_ear = 0x99aabbccddeeff00ULL;
        bool out_pend = true;

        dev.hubp_request_valid[pipe] = 1u;
        dev.hubp_request_addr[pipe] = 0x8000000000ULL;

        /* Valid 0xffffffff low dword succeeds */
        hw->regs[pri_lo] = 0xffffffffu;
        hw->regs[pri_hi] = 0x00000080u;
        mock_clear_log(hw);
        EXPECT_EQ_INT(dcn41_hubp_read_primary_addr(&dev, pipe, &out_addr), DCN41_OK);
        EXPECT_EQ_U64(out_addr, 0x00000080ffffffffULL);
        EXPECT_EQ_U64(count_ops(hw, 'W'), 0u);
        EXPECT_EQ_U64(count_ops(hw, 'D'), 0u);

        /* 0xffffffff primary-high -> DCN41_E_HW without clobbering out_addr */
        out_addr = 0xdeadbeef12345678ULL;
        hw->regs[pri_hi] = 0xffffffffu;
        mock_clear_log(hw);
        EXPECT_EQ_INT(dcn41_hubp_read_primary_addr(&dev, pipe, &out_addr), DCN41_E_HW);
        EXPECT_EQ_U64(out_addr, 0xdeadbeef12345678ULL);
        EXPECT_EQ_U64(count_ops(hw, 'W'), 0u);
        EXPECT_EQ_U64(count_ops(hw, 'D'), 0u);

        /* 0xffffffff earliest-high -> DCN41_E_HW without clobbering outputs */
        hw->regs[ear_lo] = 0u;
        hw->regs[ear_hi] = 0xffffffffu;
        hw->regs[flp_ct] = 0u;
        out_pend = true;
        out_ear = 0xabcdef0123456789ULL;
        mock_clear_log(hw);
        EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, pipe, &out_pend, &out_ear), DCN41_E_HW);
        EXPECT_TRUE(out_pend);
        EXPECT_EQ_U64(out_ear, 0xabcdef0123456789ULL);
        EXPECT_EQ_U64(count_ops(hw, 'W'), 0u);
        EXPECT_EQ_U64(count_ops(hw, 'D'), 0u);

        /* 0xffffffff flip-control -> DCN41_E_HW without clobbering outputs */
        hw->regs[ear_hi] = 0x80u;
        hw->regs[flp_ct] = 0xffffffffu;
        mock_clear_log(hw);
        EXPECT_EQ_INT(dcn41_hubp_is_flip_pending(&dev, pipe, &out_pend, &out_ear), DCN41_E_HW);
        EXPECT_TRUE(out_pend);
        EXPECT_EQ_U64(out_ear, 0xabcdef0123456789ULL);
        EXPECT_EQ_U64(count_ops(hw, 'W'), 0u);
        EXPECT_EQ_U64(count_ops(hw, 'D'), 0u);
    }

    /* HUBP_IN_BLANK decoding (bit 3) */
    hw->regs[0x3ab4u] = 0u;
    EXPECT_EQ_INT(dcn41_hubp_in_blank(&dev, 0u, &in_blank), DCN41_OK);
    EXPECT_TRUE(!in_blank);
    hw->regs[0x3ab4u] = 0x00000008u;
    EXPECT_EQ_INT(dcn41_hubp_in_blank(&dev, 0u, &in_blank), DCN41_OK);
    EXPECT_TRUE(in_blank);

    /* GFX12 Inline DCC + mcache programming and supported tiling checks */
    {
        uint32_t tile_reg = 0x34c0u + DCN41_HUBP_DCSURF_TILING_CONFIG(0u);
        uint32_t sctl_reg = 0x34c0u + DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL(0u);
        uint32_t mcfg_reg = 0x34c0u + DCN41_HUBP_DCHUBP_MCACHEID_CONFIG(0u);
        uint32_t mspl_reg = 0x34c0u + DCN41_HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE(0u);

        /* Linear + DCC=0 -> OK; Linear + DCC=1 -> DCN41_E_STATE */
        hw->regs[tile_reg] = 0u;
        hw->regs[sctl_reg] = 0u;
        EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_OK);
        hw->regs[sctl_reg] = DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK;
        EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_E_STATE);

        /* SW_64KB_2D (3) + PRIMARY_SURFACE_DCC_EN=1 -> OK; SECONDARY_SURFACE_DCC_EN=1 -> DCN41_E_STATE */
        hw->regs[tile_reg] = 3u;
        EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_OK);
        hw->regs[sctl_reg] = DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK |
                             DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__SECONDARY_SURFACE_DCC_EN_MASK;
        EXPECT_EQ_INT(dcn41_hubp_require_supported_tiling(&dev, 0u), DCN41_E_STATE);

        /* Program DCC=1 + mcache IDs (first=0, second=1, split=1920) */
        hw->regs[sctl_reg] = 0u;
        EXPECT_EQ_INT(dcn41_hubp_set_dcc_mcache(&dev, 0u, true, 0u, 1u, 1920u), DCN41_OK);
        EXPECT_EQ_U64(hw->regs[sctl_reg] & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK,
                      DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK);
        EXPECT_EQ_U64((hw->regs[mcfg_reg] & DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_REG_READ_1H_P0_MASK) >>
                      DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_REG_READ_1H_P0__SHIFT, 0u);
        EXPECT_EQ_U64((hw->regs[mcfg_reg] & DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_REG_READ_2H_P0_MASK) >>
                      DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_REG_READ_2H_P0__SHIFT, 1u);
        EXPECT_EQ_U64((hw->regs[mcfg_reg] & DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_MALL_PREF_1H_P0_MASK) >>
                      DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_MALL_PREF_1H_P0__SHIFT, 0xFu);
        EXPECT_EQ_U64((hw->regs[mcfg_reg] & DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_MALL_PREF_2H_P0_MASK) >>
                      DCN41_HUBP_DCHUBP_MCACHEID_CONFIG__MCACHEID_MALL_PREF_2H_P0__SHIFT, 0xFu);
        EXPECT_EQ_U64(hw->regs[mspl_reg] & DCN41_HUBP_DCSURF_VIEWPORT_MCACHE_SPLIT_COORDINATE__VIEWPORT_MCACHE_SPLIT_COORDINATE_MASK,
                      1920u);

        /* Reject invalid mcache ID > 15 or bad pipe */
        EXPECT_EQ_INT(dcn41_hubp_set_dcc_mcache(&dev, 0u, true, 16u, 1u, 1920u), DCN41_E_ARG);
        EXPECT_EQ_INT(dcn41_hubp_set_dcc_mcache(&dev, DCN41_NUM_PIPES, true, 0u, 1u, 1920u), DCN41_E_INST);

        /* Disable DCC -> clears PRIMARY_SURFACE_DCC_EN and resets mcache regs to 0xFFFFFFFF */
        EXPECT_EQ_INT(dcn41_hubp_set_dcc_mcache(&dev, 0u, false, 0xFu, 0xFu, 0xFFFFu), DCN41_OK);
        EXPECT_EQ_U64(hw->regs[sctl_reg] & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK, 0u);
        EXPECT_EQ_U64(hw->regs[mcfg_reg], 0xFFFFFFFFu);
        EXPECT_EQ_U64(hw->regs[mspl_reg], 0xFFFFFFFFu);
    }
}

static void test_otg_operations(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_otg_position pos;
    uint32_t fcnt = 0u;
    uint32_t w = 777u;
    uint32_t h = 888u;
    uint32_t ht = 0u;
    uint32_t vt = 0u;
    bool en = true;

    mock_reset(hw);
    EXPECT_EQ_INT(init_std_dev(&dev, hw), DCN41_OK);

    /* OTG lock timeout on pipe 2: programs LOCK_SEL=2, polls 200x5us (1000us), and MUST release lock bit */
    mock_clear_log(hw);
    EXPECT_EQ_INT(dcn41_otg_lock(&dev, 2u), DCN41_E_TIMEOUT);
    {
        uint32_t ctrl2_addr = 0x34c0u + DCN41_OTG_OTG_GLOBAL_CONTROL2(2u);
        uint32_t lock_addr = 0x34c0u + DCN41_OTG_OTG_MASTER_UPDATE_LOCK(2u);
        uint32_t lock_reads = 0u;
        uint32_t delays = 0u;
        uint32_t sel = (hw->regs[ctrl2_addr] &
                        DCN41_OTG_OTG_GLOBAL_CONTROL2__OTG_MASTER_UPDATE_LOCK_SEL_MASK) >>
                       DCN41_OTG_OTG_GLOBAL_CONTROL2__OTG_MASTER_UPDATE_LOCK_SEL__SHIFT;

        EXPECT_EQ_U64(sel, 2u);
        EXPECT_EQ_U64(hw->regs[lock_addr] &
                      DCN41_OTG_OTG_MASTER_UPDATE_LOCK__OTG_MASTER_UPDATE_LOCK_MASK, 0u);
        for (uint32_t i = 0u; i < hw->nops; i++) {
            if (hw->log[i].kind == 'D') {
                EXPECT_EQ_U64(hw->log[i].val, 5u);
                delays++;
            } else if (hw->log[i].kind == 'R' && hw->log[i].addr == lock_addr) {
                lock_reads++;
            }
        }
        /* 201 status poll reads + 200 udelay(5) before rollback unlock write */
        EXPECT_EQ_U64(delays, 200u);
        EXPECT_TRUE(lock_reads == 201u || lock_reads == 202u);
    }

    /* OTG lock succeeds when status bit rises past the old 100us window (read 40 ~= 195us) */
    mock_clear_log(hw);
    hw->lock_poll_addr = 0x34c0u + DCN41_OTG_OTG_MASTER_UPDATE_LOCK(1u);
    hw->lock_rise_on_read = 40u;
    EXPECT_EQ_INT(dcn41_otg_lock(&dev, 1u), DCN41_OK);

    /* OTG unlock clears lock bit */
    EXPECT_EQ_INT(dcn41_otg_unlock(&dev, 1u), DCN41_OK);
    EXPECT_EQ_U64(hw->regs[0x34c0u + DCN41_OTG_OTG_MASTER_UPDATE_LOCK(1u)] & 1u, 0u);

    /* MMIO link loss (0xFFFFFFFF) during OTG lock poll fails closed with DCN41_E_HW and zero udelay spins */
    {
        uint32_t lock_addr = 0x34c0u + DCN41_OTG_OTG_MASTER_UPDATE_LOCK(3u);
        uint32_t delays = 0u;
        mock_clear_log(hw);
        hw->dead_read_addr = lock_addr;
        EXPECT_EQ_INT(dcn41_otg_lock(&dev, 3u), DCN41_E_HW);
        for (uint32_t i = 0u; i < hw->nops; i++) {
            if (hw->log[i].kind == 'D') {
                delays++;
            }
        }
        EXPECT_EQ_U64(delays, 0u);
        hw->dead_read_addr = 0u;
    }

    /* Position and 24-bit frame count */
    hw->regs[0x500au] = (1234u << 16) | 567u;
    hw->regs[0x500cu] = 568u;
    EXPECT_EQ_INT(dcn41_otg_get_position(&dev, 0u, &pos), DCN41_OK);
    EXPECT_EQ_U64(pos.horizontal_count, 1234u);
    EXPECT_EQ_U64(pos.vertical_count, 567u);
    EXPECT_EQ_U64(pos.nominal_vcount, 568u);

    hw->regs[0x500du] = 0xff123456u;
    EXPECT_EQ_INT(dcn41_otg_get_frame_count(&dev, 0u, &fcnt), DCN41_OK);
    EXPECT_EQ_U64(fcnt, 0x00123456u);

    /* Active size: disabled leaves w/h untouched, enabled computes blank_start - blank_end */
    hw->regs[0x5003u] = 0u;
    hw->regs[0x4febu] = (112u << 16) | 2672u;
    hw->regs[0x4ff8u] = (38u << 16) | 1478u;
    EXPECT_EQ_INT(dcn41_otg_get_active_size(&dev, 0u, &en, &w, &h), DCN41_OK);
    EXPECT_TRUE(!en);
    EXPECT_EQ_U64(w, 777u);
    EXPECT_EQ_U64(h, 888u);

    hw->regs[0x5003u] = 1u;
    EXPECT_EQ_INT(dcn41_otg_get_active_size(&dev, 0u, &en, &w, &h), DCN41_OK);
    EXPECT_TRUE(en);
    EXPECT_EQ_U64(w, 2560u);
    EXPECT_EQ_U64(h, 1440u);

    /* Totals (raw 15-bit OTG_H_TOTAL / OTG_V_TOTAL register fields) */
    hw->regs[0x4feau] = 0x80000000u | 2719u;
    hw->regs[0x4fefu] = 0x80000000u | 1480u;
    EXPECT_EQ_INT(dcn41_otg_get_totals(&dev, 0u, &ht, &vt), DCN41_OK);
    EXPECT_EQ_U64(ht, 2719u);
    EXPECT_EQ_U64(vt, 1480u);
}

static void test_refresh_math(void)
{
    EXPECT_EQ_U64(dcn41_frame_delta(100u, 700u), 600u);
    EXPECT_EQ_U64(dcn41_frame_delta(0xfffff0u, 0x10u), 0x20u);

    EXPECT_EQ_U64(dcn41_refresh_mhz(0u, 600u, 10000000000ULL), 60000ULL);
    EXPECT_EQ_U64(dcn41_refresh_mhz(0u, 1650u, 10000000000ULL), 165000ULL);
    EXPECT_EQ_U64(dcn41_refresh_mhz(0u, 0xffffffu, 1ULL),
                  0xffffffULL * 1000000000000ULL);
    EXPECT_EQ_U64(dcn41_refresh_mhz(0u, 100u, 0ULL), 0ULL);

    EXPECT_EQ_U64(dcn41_nominal_refresh_mhz(1485000u, 2200u, 1125u), 60000ULL);
    EXPECT_EQ_U64(dcn41_nominal_refresh_mhz(2415000u, 2720u, 1481u), 59951ULL);
    EXPECT_EQ_U64(dcn41_nominal_refresh_mhz(1485000u, 0u, 1125u), 0ULL);
    EXPECT_EQ_U64(dcn41_nominal_refresh_mhz(1485000u, 2200u, 0u), 0ULL);
}

int main(void)
{
    static struct mock_hw hw;

    test_dev_init(&hw);
    test_address_resolution_and_offsets(&hw);
    test_ih_classification();
    test_irq_sequences(&hw);
    test_hubp_paths(&hw);
    test_otg_operations(&hw);
    test_refresh_math();

    printf("test_dcn41: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
