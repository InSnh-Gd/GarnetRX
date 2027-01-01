/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet contributors */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dcn41.h"
#include "dcn41_dmub.h"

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
#define MOCK_LOG_CAP     256u
#define MOCK_VRAM_BYTES  (16u * 1024u)
#define MOCK_VRAM_BASE   0x83dac00000ULL

struct mmio_op {
    char     kind;
    uint32_t addr;
    uint32_t val;
};

struct mock_hw {
    uint32_t       regs[MOCK_MMIO_DWORDS];
    struct mmio_op log[MOCK_LOG_CAP];
    uint32_t       nops;

    uint32_t       gpint_clear_after;
    uint32_t       gpint_polls;
    uint32_t       rptr_advance_after;
    uint32_t       rptr_target;
    uint32_t       rptr_polls;
    uint32_t       dead_read_addr;

    uint8_t        vram[MOCK_VRAM_BYTES];
    uint64_t       vram_base;
    bool           corrupt_readback;
    uint64_t       corrupt_mc;
    uint32_t       vram_writes;
};

static const uint32_t k_std_segs[DCN41_NUM_SEGS] = {
    0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
};

static void hw_reset(struct mock_hw *hw)
{
    memset(hw, 0, sizeof(*hw));
    hw->vram_base = MOCK_VRAM_BASE;
}

static void hw_clear_log(struct mock_hw *hw)
{
    hw->nops = 0u;
    hw->gpint_clear_after = 0u;
    hw->gpint_polls = 0u;
    hw->rptr_advance_after = 0u;
    hw->rptr_target = 0u;
    hw->rptr_polls = 0u;
    hw->dead_read_addr = 0u;
    hw->corrupt_readback = false;
    hw->corrupt_mc = 0u;
    hw->vram_writes = 0u;
}

static void hw_log_op(struct mock_hw *hw, char kind, uint32_t addr, uint32_t val)
{
    if (hw->nops < MOCK_LOG_CAP) {
        hw->log[hw->nops].kind = kind;
        hw->log[hw->nops].addr = addr;
        hw->log[hw->nops].val = val;
    }
    hw->nops++;
}

static uint32_t hw_rreg(void *ctx, uint32_t addr)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    uint32_t val = (addr < MOCK_MMIO_DWORDS) ? hw->regs[addr] : 0xffffffffu;

    if (hw->dead_read_addr != 0u && addr == hw->dead_read_addr) {
        val = 0xffffffffu;
    } else if (hw->gpint_clear_after != 0u && addr == 0x36b8u) {
        hw->gpint_polls++;
        if (hw->gpint_polls >= hw->gpint_clear_after) {
            val &= ~DCN41_DMUB_GPINT_STATUS_MASK;
            hw->regs[addr] = val;
        }
    }
    if (hw->rptr_advance_after != 0u && addr == 0x3697u) {
        hw->rptr_polls++;
        if (hw->rptr_polls >= hw->rptr_advance_after) {
            val = hw->rptr_target;
            hw->regs[addr] = val;
        }
    }
    hw_log_op(hw, 'R', addr, val);
    return val;
}

static void hw_wreg(void *ctx, uint32_t addr, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;

    if (addr < MOCK_MMIO_DWORDS) {
        hw->regs[addr] = val;
    }
    hw_log_op(hw, 'W', addr, val);
}

static void hw_udelay(void *ctx, uint32_t us)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    hw_log_op(hw, 'D', 0u, us);
}

static uint32_t vram_read32(void *ctx, uint64_t mc)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;
    uint32_t val = 0u;

    if (mc < hw->vram_base || (mc - hw->vram_base) + 4u > MOCK_VRAM_BYTES) {
        return 0xffffffffu;
    }
    memcpy(&val, &hw->vram[mc - hw->vram_base], sizeof(val));
    if (hw->corrupt_readback && mc == hw->corrupt_mc) {
        val ^= 0x00ff00ffu;
    }
    return val;
}

static void vram_write32(void *ctx, uint64_t mc, uint32_t val)
{
    struct mock_hw *hw = (struct mock_hw *)ctx;

    if (mc >= hw->vram_base && (mc - hw->vram_base) + 4u <= MOCK_VRAM_BYTES) {
        memcpy(&hw->vram[mc - hw->vram_base], &val, sizeof(val));
    }
    hw->vram_writes++;
}

static uint32_t count_kind(const struct mock_hw *hw, char kind)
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

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void seed_cw4_live_idle(struct mock_hw *hw)
{
    hw->regs[0x36b6u] = DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK;
    hw->regs[0x36c0u] = 0u;
    hw->regs[0x36a3u] = DCN41_DMUB_BOOT_DAL_FW |
                        DCN41_DMUB_BOOT_MAILBOX_RDY |
                        DCN41_DMUB_BOOT_HW_POWER_INIT_DONE;
    hw->regs[0x3694u] = DCN41_DMUB_CW4_BASE;
    hw->regs[0x3695u] = DCN41_DMUB_RB_SIZE;
    hw->regs[0x3696u] = 0x40u;
    hw->regs[0x3697u] = 0x40u;
    hw->regs[0x367du] = 0xdac00000u;
    hw->regs[0x367eu] = 0x00000083u;
    hw->regs[0x3669u] = 0x04000000u; /* CW4 base bits [28:0] */
    hw->regs[0x3671u] = 0x80000000u | 0x0400ffffu;
    hw->regs[0x3661u] = 0u; /* REGION4 disabled */
    hw->regs[0x3935u] = 0x00008000u;
    hw->regs[0x3936u] = 0x000083ffu;
    hw->regs[0x3937u] = 0u;
}

static void seed_vbios_baseline(struct mock_hw *hw)
{
    hw->regs[0x36b6u] = DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK;
    hw->regs[0x36c0u] = 0u;
    hw->regs[0x368eu] = 0u;
    hw->regs[0x36a3u] = 0x00000082u; /* mailbox_rdy | hw_power_init_done, VBIOS fw */
    hw->regs[0x3694u] = DCN41_DMUB_REGION4_INBOX1_BASE;
    hw->regs[0x3695u] = 0x2000u;
    hw->regs[0x3696u] = 0x640u;
    hw->regs[0x3697u] = 0x640u;
    hw->regs[0x3671u] = 0u;
    hw->regs[0x3656u] = 0xdac00000u;
    hw->regs[0x3657u] = 0x00000083u;
    hw->regs[0x3661u] = 0x80000000u | 0x001fffffu;
    hw->regs[0x3935u] = 0x00008000u;
    hw->regs[0x3936u] = 0x000083ffu;
    hw->regs[0x3937u] = 0u;
}

static void test_probe_state_machine(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_dmub_state st;

    hw_reset(hw);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);

    /* CW4 live idle: 27 read-only accesses */
    seed_cw4_live_idle(hw);
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 27u);
    EXPECT_EQ_U64(count_kind(hw, 'R'), 27u);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 0u);
    EXPECT_EQ_U64(count_kind(hw, 'D'), 0u);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_ALIVE_IDLE);
    EXPECT_EQ_U64(st.ring_map, DCN41_DMUB_MAP_CW4);
    EXPECT_EQ_U64(st.ring_addr, MOCK_VRAM_BASE);
    EXPECT_EQ_U64(st.fb_base_mc, 0x8000000000ULL);

    /* REGION4 mapping and disabled REGION4 -> MAP_UNKNOWN */
    seed_vbios_baseline(hw);
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.ring_map, DCN41_DMUB_MAP_REGION4);
    EXPECT_EQ_U64(st.ring_addr, MOCK_VRAM_BASE);

    hw->regs[0x3661u] = 0x001fffffu; /* clear REGION4 enable bit 31 */
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.ring_map, DCN41_DMUB_MAP_UNKNOWN);

    /* ALIVE_BUSY when RPTR != WPTR */
    seed_cw4_live_idle(hw);
    hw->regs[0x3697u] = 0x0u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_ALIVE_BUSY);

    /* NOT_RUNNING when ENABLE == 0 */
    seed_cw4_live_idle(hw);
    hw->regs[0x36b6u] = 0u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_NOT_RUNNING);

    /* IN_RESET when SOFT_RESET == 1 */
    seed_cw4_live_idle(hw);
    hw->regs[0x36c0u] = DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_IN_RESET);

    /* NOT_READY: missing mailbox_rdy, missing hw_power_init_done on DAL fw, or SCRATCH0 == 0 */
    seed_cw4_live_idle(hw);
    hw->regs[0x36a3u] = DCN41_DMUB_BOOT_DAL_FW | DCN41_DMUB_BOOT_HW_POWER_INIT_DONE;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_NOT_READY);

    hw->regs[0x36a3u] = DCN41_DMUB_BOOT_DAL_FW | DCN41_DMUB_BOOT_MAILBOX_RDY;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_NOT_READY);

    hw->regs[0x36a3u] = 0u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_NOT_READY);

    /* RING_INSANE: unaligned pointers or zero size */
    seed_cw4_live_idle(hw);
    hw->regs[0x3696u] = 0x10u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_RING_INSANE);

    seed_cw4_live_idle(hw);
    hw->regs[0x3695u] = 0u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_RING_INSANE);
}

static void test_vbios_baseline_and_attach(struct mock_hw *hw)
{
    static const uint32_t expected_order[27] = {
        0x36b6u, 0x36c0u, 0x368eu, 0x36a3u, 0x36aau, 0x36b1u, 0x36b2u,
        0x36b8u, 0x36bau, 0x3694u, 0x3695u, 0x3696u, 0x3697u, 0x369cu,
        0x369du, 0x369eu, 0x369fu, 0x367du, 0x367eu, 0x3669u, 0x3671u,
        0x3656u, 0x3657u, 0x3661u, 0x3935u, 0x3936u, 0x3937u
    };
    struct dcn41_dev dev;
    struct dcn41_dmub_state st;
    struct dcn41_dmub_ring ring;

    hw_reset(hw);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);
    seed_vbios_baseline(hw);
    hw_clear_log(hw);

    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(hw->nops, 27u);
    for (uint32_t i = 0u; i < 27u; i++) {
        EXPECT_EQ_INT(hw->log[i].kind, 'R');
        EXPECT_EQ_U64(hw->log[i].addr, expected_order[i]);
    }
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_ALIVE_IDLE);
    EXPECT_EQ_U64(st.ring_map, DCN41_DMUB_MAP_REGION4);
    EXPECT_EQ_U64(st.ring_addr, MOCK_VRAM_BASE);
    EXPECT_EQ_U64(st.fb_base_mc, 0x8000000000ULL);
    EXPECT_EQ_INT(dcn41_dmub_ring_attach(&ring, &dev, &st, vram_read32, vram_write32, hw), DCN41_OK);

    /* Fail closed when mailbox_rdy clears */
    hw->regs[0x36a3u] = 0x80u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_NOT_READY);
    memset(&ring, 0, sizeof(ring));
    EXPECT_TRUE(dcn41_dmub_ring_attach(&ring, &dev, &st, vram_read32, vram_write32, hw) != DCN41_OK);
    EXPECT_EQ_U64(ring.magic, 0u);

    /* Fail closed when RPTR lags WPTR */
    seed_vbios_baseline(hw);
    hw->regs[0x3697u] = 0x600u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_U64(st.verdict, DCN41_DMUB_ALIVE_BUSY);
    memset(&ring, 0, sizeof(ring));
    EXPECT_TRUE(dcn41_dmub_ring_attach(&ring, &dev, &st, vram_read32, vram_write32, hw) != DCN41_OK);
    EXPECT_EQ_U64(ring.magic, 0u);
}

static void test_gpint_mailbox(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    uint32_t resp = 0u;

    hw_reset(hw);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);

    /* Success on 3rd poll: write packed word, udelay(1) before each poll, read SCRATCH7 */
    hw_clear_log(hw);
    hw->gpint_clear_after = 3u;
    hw->regs[0x36aau] = 0x09001234u;
    EXPECT_EQ_INT(dcn41_dmub_gpint(&dev, 0x001u, 0x1234u, 10u), DCN41_OK);
    EXPECT_EQ_INT(hw->log[0].kind, 'W');
    EXPECT_EQ_U64(hw->log[0].addr, 0x36b8u);
    EXPECT_EQ_U64(hw->log[0].val, (1u << 28) | (0x001u << 16) | 0x1234u);
    EXPECT_EQ_INT(hw->log[1].kind, 'D');
    EXPECT_EQ_U64(hw->log[1].val, 1u);
    EXPECT_EQ_INT(hw->log[2].kind, 'R');
    EXPECT_EQ_U64(hw->log[2].addr, 0x36b8u);
    EXPECT_EQ_INT(dcn41_dmub_gpint_response(&dev, &resp), DCN41_OK);
    EXPECT_EQ_U64(resp, 0x09001234u);

    /* Timeout after N=5 polls: 1 + 2*N == 11 ops */
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_gpint(&dev, 0x002u, 0x0000u, 5u), DCN41_E_TIMEOUT);
    EXPECT_EQ_U64(hw->nops, 11u);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 1u);
    EXPECT_EQ_U64(count_kind(hw, 'D'), 5u);
    EXPECT_EQ_U64(count_kind(hw, 'R'), 5u);

    /* MMIO link loss (0xFFFFFFFF) exits on first GPINT poll instead of spinning limit_us */
    hw_clear_log(hw);
    hw->dead_read_addr = 0x36b8u;
    EXPECT_EQ_INT(dcn41_dmub_gpint(&dev, 0x002u, 0x0000u, 50000u), DCN41_E_HW);
    EXPECT_EQ_U64(count_kind(hw, 'D'), 1u);
    EXPECT_EQ_U64(count_kind(hw, 'R'), 1u);

    /* Out-of-range command code >= 0x1000 refused with zero I/O */
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_gpint(&dev, 0x1000u, 0u, 5u), DCN41_E_ARG);
    EXPECT_EQ_U64(hw->nops, 0u);
}

static void test_command_builders(void)
{
    struct dcn41_dmub_cmd cmd;

    /* transmitter_control: header 0x3C000180, symclk in 10 kHz units */
    dcn41_dmub_build_transmitter_control(&cmd, 2u, 1u, 0x34u, 4u, 594000u, 3u, 1u, 5u, 0u, true);
    EXPECT_EQ_U64(cmd.header, 0x3c000180u);
    EXPECT_EQ_U64(cmd.payload[0], 2u);
    EXPECT_EQ_U64(cmd.payload[1], 1u);
    EXPECT_EQ_U64(cmd.payload[2], 0x34u);
    EXPECT_EQ_U64(cmd.payload[3], 4u);
    EXPECT_EQ_U64(read_le32(&cmd.payload[4]), 59400u);
    EXPECT_EQ_U64(cmd.payload[8], 3u);
    EXPECT_EQ_U64(cmd.payload[9], 1u);
    EXPECT_EQ_U64(cmd.payload[10], 5u);
    EXPECT_EQ_U64(cmd.payload[11], 0u);
    EXPECT_EQ_U64(cmd.payload[13], 1u);
    for (uint32_t i = 14u; i < 60u; i++) {
        EXPECT_EQ_U64(cmd.payload[i], 0u);
    }

    /* encoder_control: HDMI 10bpc (ATOM code 0x03) scales pclk by 30/24; DP leaves pclk unscaled */
    dcn41_dmub_build_encoder_control(&cmd, 2u, 1u, 3u, 4u, 148500u, 0x03u, true);
    EXPECT_EQ_U64(cmd.header, 0x0c000080u);
    EXPECT_EQ_U64(cmd.payload[0], 2u);
    EXPECT_EQ_U64(cmd.payload[1], 1u);
    EXPECT_EQ_U64(cmd.payload[2], 3u);
    EXPECT_EQ_U64(cmd.payload[3], 4u);
    EXPECT_EQ_U64(read_le32(&cmd.payload[4]), (14850u * 30u) / 24u);
    EXPECT_EQ_U64(cmd.payload[8], 0x03u);
    for (uint32_t i = 12u; i < 60u; i++) {
        EXPECT_EQ_U64(cmd.payload[i], 0u);
    }

    dcn41_dmub_build_encoder_control(&cmd, 1u, 1u, 0u, 4u, 241500u, 0x03u, false);
    EXPECT_EQ_U64(cmd.header, 0x0c000080u);
    EXPECT_EQ_U64(read_le32(&cmd.payload[4]), 24150u);

    /* set_pixel_clock: header 0x10000280 */
    dcn41_dmub_build_set_pixel_clock(&cmd, 1485000u, 1u, 2u, 3u, 0x04u, 0u, 2u);
    EXPECT_EQ_U64(cmd.header, 0x10000280u);
    EXPECT_EQ_U64(read_le32(&cmd.payload[0]), 1485000u);
    EXPECT_EQ_U64(cmd.payload[4], 1u);
    EXPECT_EQ_U64(cmd.payload[5], 2u);
    EXPECT_EQ_U64(cmd.payload[6], 3u);
    EXPECT_EQ_U64(cmd.payload[7], 0x04u);
    EXPECT_EQ_U64(cmd.payload[8], 0u);
    EXPECT_EQ_U64(cmd.payload[9], 2u);
    for (uint32_t i = 16u; i < 60u; i++) {
        EXPECT_EQ_U64(cmd.payload[i], 0u);
    }

    /* disp_power_gating: header 0x04000380 */
    dcn41_dmub_build_disp_power_gating(&cmd, 2u, true);
    EXPECT_EQ_U64(cmd.header, 0x04000380u);
    EXPECT_EQ_U64(cmd.payload[0], 2u);
    EXPECT_EQ_U64(cmd.payload[1], 1u);
    for (uint32_t i = 4u; i < 60u; i++) {
        EXPECT_EQ_U64(cmd.payload[i], 0u);
    }

    /* query_feature_caps: header 0x0E010006 */
    dcn41_dmub_build_query_feature_caps(&cmd);
    EXPECT_EQ_U64(cmd.header, 0x0e010006u);
    for (uint32_t i = 0u; i < 60u; i++) {
        EXPECT_EQ_U64(cmd.payload[i], 0u);
    }
}

static void test_ring_single_and_batch(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_dmub_state st;
    struct dcn41_dmub_ring ring;
    struct dcn41_dmub_cmd cmd;
    struct dcn41_dmub_cmd out_cmd;
    struct dcn41_dmub_cmd batch[2];

    hw_reset(hw);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);
    seed_vbios_baseline(hw);
    hw->regs[0x3696u] = 0x1fc0u;
    hw->regs[0x3697u] = 0x1fc0u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_INT(dcn41_dmub_ring_attach(&ring, &dev, &st, vram_read32, vram_write32, hw), DCN41_OK);

    /* Wrap-around submit at 0x1fc0 -> WPTR wraps to 0 written last */
    dcn41_dmub_build_query_feature_caps(&cmd);
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_ring_submit(&ring, &cmd), DCN41_OK);
    EXPECT_EQ_U64(ring.wptr, 0u);
    EXPECT_EQ_U64(hw->regs[0x3696u], 0u);
    EXPECT_EQ_U64(hw->vram_writes, 16u);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 1u);
    EXPECT_EQ_INT(hw->log[hw->nops - 1u].kind, 'W');
    EXPECT_EQ_U64(hw->log[hw->nops - 1u].addr, 0x3696u);

    /* wait_idle: timeout, completion, invalid RPTR -> DCN41_E_HW without corrupting state */
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_ring_wait_idle(&ring, 3u), DCN41_E_TIMEOUT);

    hw_clear_log(hw);
    hw->regs[0x3697u] = 0x1fc1u; /* unaligned */
    EXPECT_EQ_INT(dcn41_dmub_ring_wait_idle(&ring, 2u), DCN41_E_HW);
    EXPECT_EQ_U64(ring.rptr, 0x1fc0u);

    hw->regs[0x3697u] = 0x2000u; /* >= capacity */
    EXPECT_EQ_INT(dcn41_dmub_ring_wait_idle(&ring, 2u), DCN41_E_HW);
    EXPECT_EQ_U64(ring.rptr, 0x1fc0u);

    hw->regs[0x3697u] = 0x1fc0u;
    hw->rptr_advance_after = 2u;
    hw->rptr_target = 0u;
    EXPECT_EQ_INT(dcn41_dmub_ring_wait_idle(&ring, 5u), DCN41_OK);
    EXPECT_EQ_U64(ring.rptr, 0u);

    /* return_data reads slot at (rptr - 64) % capacity == 0x1fc0 */
    hw->vram[0x1fc0u + 4u] = 0x5au;
    EXPECT_EQ_INT(dcn41_dmub_ring_return_data(&ring, &out_cmd), DCN41_OK);
    EXPECT_EQ_U64(out_cmd.header, 0x0e010006u);
    EXPECT_EQ_U64(out_cmd.payload[0], 0x5au);

    /* WPTR race detection -> DCN41_E_RACE after 1 read and 0 writes */
    hw->regs[0x3696u] = 0x40u;
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_ring_submit(&ring, &cmd), DCN41_E_RACE);
    EXPECT_EQ_U64(hw->nops, 1u);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 0u);
    hw->regs[0x3696u] = ring.wptr;

    /* VRAM readback mismatch -> DCN41_E_READBACK, 0 reg writes, WPTR unchanged */
    hw_clear_log(hw);
    hw->corrupt_readback = true;
    hw->corrupt_mc = MOCK_VRAM_BASE + ring.wptr;
    EXPECT_EQ_INT(dcn41_dmub_ring_submit(&ring, &cmd), DCN41_E_READBACK);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 0u);
    EXPECT_EQ_U64(ring.wptr, 0u);
    EXPECT_EQ_U64(hw->regs[0x3696u], 0u);

    /* Full-ring detection: 127 usable slots in 8 KiB ring */
    hw_clear_log(hw);
    for (uint32_t i = 0u; i < 127u; i++) {
        EXPECT_TRUE(!dcn41_dmub_ring_full(&ring));
        EXPECT_EQ_INT(dcn41_dmub_ring_submit(&ring, &cmd), DCN41_OK);
    }
    EXPECT_TRUE(dcn41_dmub_ring_full(&ring));
    EXPECT_EQ_INT(dcn41_dmub_ring_submit(&ring, &cmd), DCN41_E_FULL);

    /* Reset ring to 0x1fc0 for atomic batch tests */
    seed_vbios_baseline(hw);
    hw->regs[0x3696u] = 0x1fc0u;
    hw->regs[0x3697u] = 0x1fc0u;
    EXPECT_EQ_INT(dcn41_dmub_probe(&dev, &st), DCN41_OK);
    EXPECT_EQ_INT(dcn41_dmub_ring_attach(&ring, &dev, &st, vram_read32, vram_write32, hw), DCN41_OK);

    dcn41_dmub_build_disp_power_gating(&batch[0], 0u, true);
    batch[0].header |= DCN41_DMUB_HDR_MULTI_CMD_PENDING_MASK;
    dcn41_dmub_build_query_feature_caps(&batch[1]);

    EXPECT_EQ_INT(dcn41_dmub_ring_submit_batch(&ring, batch, 0u), DCN41_E_ARG);
    EXPECT_EQ_INT(dcn41_dmub_ring_submit_batch(&ring, batch, UINT32_MAX), DCN41_E_FULL);

    /* Readback failure on 2nd slot leaves hardware WPTR and ring counters untouched */
    hw_clear_log(hw);
    hw->corrupt_readback = true;
    hw->corrupt_mc = MOCK_VRAM_BASE; /* 2nd slot wraps to offset 0 */
    EXPECT_EQ_INT(dcn41_dmub_ring_submit_batch(&ring, batch, 2u), DCN41_E_READBACK);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 0u);
    EXPECT_EQ_U64(ring.wptr, 0x1fc0u);
    EXPECT_EQ_U64(ring.submitted, 0u);
    EXPECT_EQ_U64(hw->regs[0x3696u], 0x1fc0u);

    /* Valid 2-command wrap-around batch sets MULTI_CMD_PENDING on slot 0 and writes WPTR once */
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_ring_submit_batch(&ring, batch, 2u), DCN41_OK);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 1u);
    EXPECT_EQ_U64(ring.wptr, 0x40u);
    EXPECT_EQ_U64(hw->regs[0x3696u], 0x40u);
    EXPECT_EQ_U64(ring.submitted, 2u);
    EXPECT_TRUE((read_le32(&hw->vram[0x1fc0u]) & DCN41_DMUB_HDR_MULTI_CMD_PENDING_MASK) != 0u);
    EXPECT_TRUE((read_le32(&hw->vram[0x0000u]) & DCN41_DMUB_HDR_MULTI_CMD_PENDING_MASK) == 0u);

    /* Insufficient free slots returns DCN41_E_FULL */
    EXPECT_EQ_INT(dcn41_dmub_ring_submit_batch(&ring, batch, 126u), DCN41_E_FULL);
}

static void populate_meta(uint8_t *dst)
{
    memset(dst, 0, sizeof(struct dcn41_dmub_fw_meta_info));
    write_le32(&dst[0], DCN41_DMUB_FW_META_MAGIC);
    write_le32(&dst[4], 0x00040000u);
    write_le32(&dst[8], 0x00002000u);
    write_le32(&dst[12], 0x09001f00u);
    dst[16] = 1u;
    write_le32(&dst[20], 0x00004000u);
    write_le16(&dst[24], 0x0003u);
    write_le32(&dst[28], 0x00000007u);
}

static void test_fw_meta_parser(void)
{
    uint8_t blob[128];
    struct dcn41_dmub_fw_meta_info info;

    /* Explicit offset 0x24 succeeds; mismatched 0x23 fails; scan(0..15) rejects 0x24 */
    memset(blob, 0, sizeof(blob));
    populate_meta(&blob[sizeof(blob) - 0x24u - 64u]);
    EXPECT_EQ_INT(dcn41_dmub_fw_meta_from_blob(blob, (uint32_t)sizeof(blob), 0x24u, &info), DCN41_OK);
    EXPECT_EQ_U64(info.magic_value, DCN41_DMUB_FW_META_MAGIC);
    EXPECT_EQ_U64(info.fw_version, 0x09001f00u);
    EXPECT_EQ_U64(info.dal_fw, 1u);

    EXPECT_TRUE(dcn41_dmub_fw_meta_from_blob(blob, (uint32_t)sizeof(blob), 0x23u, &info) != DCN41_OK);
    EXPECT_TRUE(dcn41_dmub_fw_meta_scan(blob, (uint32_t)sizeof(blob), &info) != DCN41_OK);

    /* Scan finds offset 15 */
    memset(blob, 0, sizeof(blob));
    populate_meta(&blob[sizeof(blob) - 15u - 64u]);
    EXPECT_EQ_INT(dcn41_dmub_fw_meta_scan(blob, (uint32_t)sizeof(blob), &info), DCN41_OK);
    EXPECT_EQ_U64(info.fw_region_size, 0x00040000u);

    /* Undersized 63-byte blob refused */
    EXPECT_TRUE(dcn41_dmub_fw_meta_from_blob(blob, 63u, 0u, &info) != DCN41_OK);
    EXPECT_TRUE(dcn41_dmub_fw_meta_scan(blob, 63u, &info) != DCN41_OK);
}

static void test_handoff_helpers(struct mock_hw *hw)
{
    struct dcn41_dev dev;
    struct dcn41_dmub_handoff_windows cfg;
    bool sup = false;

    hw_reset(hw);
    EXPECT_EQ_INT(dcn41_dev_init(&dev, hw, hw_rreg, hw_wreg, hw_udelay,
                                 k_std_segs, 0x10000u, 0u), DCN41_OK);

    /* dcn41_dmub_is_supported */
    hw->regs[0x358au] = DCN41_CC_DC_PIPE_DIS__DC_DMCUB_ENABLE_MASK;
    EXPECT_EQ_INT(dcn41_dmub_is_supported(&dev, &sup), DCN41_OK);
    EXPECT_TRUE(sup);

    hw->regs[0x358au] = 0u;
    EXPECT_EQ_INT(dcn41_dmub_is_supported(&dev, &sup), DCN41_OK);
    EXPECT_TRUE(!sup);

    hw->regs[0x358au] = UINT32_MAX;
    EXPECT_EQ_INT(dcn41_dmub_is_supported(&dev, &sup), DCN41_E_HW);
    EXPECT_EQ_INT(dcn41_dmub_is_supported(&dev, NULL), DCN41_E_ARG);

    /* dcn41_dmub_verify_reset */
    hw->regs[0x36b6u] = 0u;
    hw->regs[0x36c0u] = DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK;
    EXPECT_EQ_INT(dcn41_dmub_verify_reset(&dev), DCN41_OK);

    hw->regs[0x36b6u] = DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK;
    EXPECT_EQ_INT(dcn41_dmub_verify_reset(&dev), DCN41_E_STATE);

    hw->regs[0x36b6u] = 0u;
    hw->regs[0x36c0u] = 0u;
    EXPECT_EQ_INT(dcn41_dmub_verify_reset(&dev), DCN41_E_STATE);

    hw->regs[0x36b6u] = UINT32_MAX;
    EXPECT_EQ_INT(dcn41_dmub_verify_reset(&dev), DCN41_E_HW);

    /* dcn41_dmub_write_boot_options: refused with 0 writes when running; writes SCRATCH14 in reset */
    hw->regs[0x36b6u] = DCN41_DMCUB_CNTL__DMCUB_ENABLE_MASK;
    hw->regs[0x36c0u] = 0u;
    hw->regs[0x36b1u] = 0u;
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_write_boot_options(&dev, DCN41_DMUB_BOOT_OPT_Z10_DISABLE), DCN41_E_STATE);
    EXPECT_EQ_U64(count_kind(hw, 'W'), 0u);

    hw->regs[0x36b6u] = 0u;
    hw->regs[0x36c0u] = DCN41_DMCUB_CNTL2__DMCUB_SOFT_RESET_MASK;
    hw_clear_log(hw);
    EXPECT_EQ_INT(dcn41_dmub_write_boot_options(&dev, DCN41_DMUB_BOOT_OPT_Z10_DISABLE), DCN41_OK);
    EXPECT_EQ_U64(hw->regs[0x36b1u], DCN41_DMUB_BOOT_OPT_Z10_DISABLE);

    /* dcn41_dmub_program_windows clears stale REGION4_TOP and all ring RPTR/WPTR registers */
    hw->regs[0x3661u] = 0x801fffffu;
    hw->regs[0x3696u] = 0x100u;
    hw->regs[0x3697u] = 0x100u;
    hw->regs[0x369eu] = 0x200u;
    hw->regs[0x369fu] = 0x200u;
    hw->regs[0x369au] = 0x300u;
    hw->regs[0x369bu] = 0x300u;

    memset(&cfg, 0, sizeof(cfg));
    cfg.cw3.gpu_addr = 0x83da800000ULL;
    cfg.cw3.base = DCN41_DMUB_CW3_BASE;
    cfg.cw3.top = DCN41_DMUB_CW3_BASE + 0x4000u;
    cfg.cw4.gpu_addr = 0x83dac00000ULL;
    cfg.cw4.base = DCN41_DMUB_CW4_BASE;
    cfg.cw4.top = DCN41_DMUB_CW4_BASE + 16384u;
    cfg.cw5.gpu_addr = 0x83dad00000ULL;
    cfg.cw5.base = DCN41_DMUB_CW5_BASE;
    cfg.cw5.top = DCN41_DMUB_CW5_BASE + 0x2000u;
    cfg.cw6.gpu_addr = 0x83dae00000ULL;
    cfg.cw6.base = DCN41_DMUB_CW6_BASE;
    cfg.cw6.top = DCN41_DMUB_CW6_BASE + 0x4000u;
    cfg.region6.gpu_addr = 0x83dae00000ULL;
    cfg.region6.base = DCN41_DMUB_CW6_BASE;
    cfg.region6.top = DCN41_DMUB_CW6_BASE + 0x4000u;
    cfg.inbox1_base = DCN41_DMUB_CW4_BASE;
    cfg.inbox1_size = DCN41_DMUB_RB_SIZE;
    cfg.outbox1_base = DCN41_DMUB_CW4_BASE + DCN41_DMUB_RB_SIZE;
    cfg.outbox1_size = DCN41_DMUB_RB_SIZE;
    cfg.outbox0_base = DCN41_DMUB_OUTBOX0_TRACE_BASE;
    cfg.outbox0_size = 0x2000u - DCN41_DMUB_TRACE_ENTRY_OFFSET;

    EXPECT_EQ_INT(dcn41_dmub_program_windows(&dev, &cfg), DCN41_OK);
    EXPECT_EQ_U64(hw->regs[0x3661u], 0u);
    EXPECT_EQ_U64(hw->regs[0x3696u], 0u);
    EXPECT_EQ_U64(hw->regs[0x3697u], 0u);
    EXPECT_EQ_U64(hw->regs[0x369eu], 0u);
    EXPECT_EQ_U64(hw->regs[0x369fu], 0u);
    EXPECT_EQ_U64(hw->regs[0x369au], 0u);
    EXPECT_EQ_U64(hw->regs[0x369bu], 0u);
    EXPECT_EQ_U64(hw->regs[0x3694u], cfg.inbox1_base);
    EXPECT_EQ_U64(hw->regs[0x3695u], cfg.inbox1_size);
}

int main(void)
{
    static struct mock_hw hw;

    test_probe_state_machine(&hw);
    test_vbios_baseline_and_attach(&hw);
    test_gpint_mailbox(&hw);
    test_command_builders();
    test_ring_single_and_batch(&hw);
    test_fw_meta_parser();
    test_handoff_helpers(&hw);

    printf("test_dcn41_dmub: %u checks, %u failures\n", g_checks, g_failures);
    return (g_failures == 0u) ? 0 : 1;
}
