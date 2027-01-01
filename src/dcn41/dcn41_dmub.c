#include "dcn41_dmub.h"
#include "dcn41_io.h"

#pragma GCC poison float double

#define DMUB_RING_SENTINEL    0x42554d44u
#define DMUB_MC_ADDR_LIMIT    (1ull << 48)
#define DMUB_RING_MAX_BYTES   65536u
#define DMUB_CW_MAX_SPAN      0x01000000u
#define DMUB_CW4_EXACT_SPAN   16384u
#define DMUB_FW_TRAILER_BYTES 64u
#define DMUB_PSP_BLOCK_BYTES  256u
#define DMUB_PSP_VER_MASK     0x001100FFu
#define DMUB_BUS_DEAD         0xFFFFFFFFu

static void dmub_zero_mem(void *dst, size_t nbytes)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0u; i < nbytes; ++i) {
        p[i] = 0u;
    }
}

static uint32_t dmub_le32_load(const uint8_t *src)
{
    return ((uint32_t)src[0]) |
           ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

static uint16_t dmub_le16_load(const uint8_t *src)
{
    return (uint16_t)(((uint32_t)src[0]) | ((uint32_t)src[1] << 8));
}

static void dmub_le32_store(uint8_t *dst, uint32_t val)
{
    dst[0] = (uint8_t)(val & 0xFFu);
    dst[1] = (uint8_t)((val >> 8) & 0xFFu);
    dst[2] = (uint8_t)((val >> 16) & 0xFFu);
    dst[3] = (uint8_t)((val >> 24) & 0xFFu);
}

static bool dmub_ring_attached(const struct dcn41_dmub_ring *ring)
{
    if (ring == NULL) {
        return false;
    }
    if (ring->magic != DMUB_RING_SENTINEL) {
        return false;
    }
    return dcn41_ready(ring->dev) && (ring->mread != NULL) && (ring->mwrite != NULL);
}

static bool dmub_ptr_valid(uint32_t ptr, uint32_t capacity)
{
    return (capacity != 0u) &&
           ((capacity % DCN41_DMUB_CMD_SIZE) == 0u) &&
           (ptr < capacity) &&
           ((ptr % DCN41_DMUB_CMD_SIZE) == 0u);
}

static uint32_t dmub_ring_used_bytes(uint32_t wptr, uint32_t rptr, uint32_t capacity)
{
    if (wptr >= rptr) {
        return wptr - rptr;
    }
    return capacity - rptr + wptr;
}

static uint32_t dmub_cmd_word_at(const struct dcn41_dmub_cmd *cmd, uint32_t word_idx)
{
    if (word_idx == 0u) {
        return cmd->header;
    }
    return dmub_le32_load(&cmd->payload[(word_idx - 1u) * 4u]);
}

static void dmub_cmd_set_word(struct dcn41_dmub_cmd *cmd, uint32_t word_idx, uint32_t val)
{
    if (word_idx == 0u) {
        cmd->header = val;
        return;
    }
    dmub_le32_store(&cmd->payload[(word_idx - 1u) * 4u], val);
}

static bool dmub_window_valid(const struct dcn41_dmub_window *w)
{
    if (w->top <= w->base) {
        return false;
    }
    uint32_t span = w->top - w->base;
    if (span >= DMUB_CW_MAX_SPAN) {
        return false;
    }
    if (w->gpu_addr == 0u || (w->gpu_addr & 0xFFu) != 0u || w->gpu_addr >= DMUB_MC_ADDR_LIMIT) {
        return false;
    }
    if ((uint64_t)span > DMUB_MC_ADDR_LIMIT - w->gpu_addr) {
        return false;
    }
    return true;
}

bool dcn41_dmub_ring_in_vram_reservation(const struct dcn41_dmub_state *state,
                                         uint64_t vram_bytes,
                                         uint64_t res_off, uint64_t res_bytes)
{
    if (state == NULL) {
        return false;
    }
    if (state->ring_map != (uint8_t)DCN41_DMUB_MAP_CW4 &&
        state->ring_map != (uint8_t)DCN41_DMUB_MAP_REGION4) {
        return false;
    }
    if (state->fb_base_mc == 0u ||
        state->ring_addr < state->fb_base_mc ||
        state->ring_addr >= DMUB_MC_ADDR_LIMIT) {
        return false;
    }
    if (state->inbox1_size == 0u ||
        state->inbox1_size > DMUB_RING_MAX_BYTES ||
        (state->inbox1_size % DCN41_DMUB_CMD_SIZE) != 0u) {
        return false;
    }
    if (res_off > vram_bytes || res_bytes > vram_bytes - res_off) {
        return false;
    }

    uint64_t fb_rel = state->ring_addr - state->fb_base_mc;
    if (fb_rel < res_off) {
        return false;
    }
    uint64_t within_res = fb_rel - res_off;
    if (within_res > res_bytes) {
        return false;
    }
    return (uint64_t)state->inbox1_size <= (res_bytes - within_res);
}

int dcn41_dmub_probe(struct dcn41_dev *dev, struct dcn41_dmub_state *state)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (state == NULL) {
        return DCN41_E_ARG;
    }

    uint32_t addrs[27];
    addrs[0]  = DCN41_ADDR(dev, DCN41_DMCUB_CNTL);
    addrs[1]  = DCN41_ADDR(dev, DCN41_DMCUB_CNTL2);
    addrs[2]  = DCN41_ADDR(dev, DCN41_DMCUB_SEC_CNTL);
    addrs[3]  = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH0);
    addrs[4]  = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH7);
    addrs[5]  = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH14);
    addrs[6]  = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH15);
    addrs[7]  = DCN41_ADDR(dev, DCN41_DMCUB_GPINT_DATAIN1);
    addrs[8]  = DCN41_ADDR(dev, DCN41_DMCUB_UNDEFINED_ADDRESS_FAULT_ADDR);
    addrs[9]  = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_BASE_ADDRESS);
    addrs[10] = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_SIZE);
    addrs[11] = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_WPTR);
    addrs[12] = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_RPTR);
    addrs[13] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_BASE_ADDRESS);
    addrs[14] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_SIZE);
    addrs[15] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_WPTR);
    addrs[16] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_RPTR);
    addrs[17] = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_OFFSET);
    addrs[18] = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_OFFSET_HIGH);
    addrs[19] = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS);
    addrs[20] = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS);
    addrs[21] = DCN41_ADDR(dev, DCN41_DMCUB_REGION4_OFFSET);
    addrs[22] = DCN41_ADDR(dev, DCN41_DMCUB_REGION4_OFFSET_HIGH);
    addrs[23] = DCN41_ADDR(dev, DCN41_DMCUB_REGION4_TOP_ADDRESS);
    addrs[24] = DCN41_ADDR(dev, DCN41_DCN_VM_FB_LOCATION_BASE);
    addrs[25] = DCN41_ADDR(dev, DCN41_DCN_VM_FB_LOCATION_TOP);
    addrs[26] = DCN41_ADDR(dev, DCN41_DCN_VM_FB_OFFSET);

    for (uint32_t i = 0u; i < 27u; ++i) {
        if (addrs[i] == DCN41_BAD_OFFSET) {
            return DCN41_E_WINDOW;
        }
    }

    uint32_t raw[27];
    for (uint32_t i = 0u; i < 27u; ++i) {
        int rc = dcn41_read(dev, addrs[i], &raw[i]);
        if (rc != DCN41_OK) {
            return rc;
        }
    }

    dmub_zero_mem(state, sizeof(*state));
    state->cntl                = raw[0];
    state->cntl2               = raw[1];
    state->sec_cntl            = raw[2];
    state->scratch0            = raw[3];
    state->scratch7            = raw[4];
    state->scratch14           = raw[5];
    state->scratch15           = raw[6];
    state->gpint_datain1       = raw[7];
    state->fault_addr          = raw[8];
    state->inbox1_base         = raw[9];
    state->inbox1_size         = raw[10];
    state->inbox1_wptr         = raw[11];
    state->inbox1_rptr         = raw[12];
    state->outbox1_base        = raw[13];
    state->outbox1_size        = raw[14];
    state->outbox1_wptr        = raw[15];
    state->outbox1_rptr        = raw[16];
    state->cw4_offset          = raw[17];
    state->cw4_offset_high     = raw[18];
    state->cw4_base            = raw[19];
    state->cw4_top             = raw[20];
    state->region4_offset      = raw[21];
    state->region4_offset_high = raw[22];
    state->region4_top         = raw[23];
    state->fb_location_base    = raw[24];
    state->fb_location_top     = raw[25];
    state->fb_offset           = raw[26];

    state->enabled     = (uint8_t)DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, state->cntl);
    state->soft_reset  = (uint8_t)DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, state->cntl2);
    state->dal_fw      = (uint8_t)((state->scratch0 & DCN41_DMUB_BOOT_DAL_FW) != 0u ? 1u : 0u);
    state->mailbox_rdy = (uint8_t)((state->scratch0 & DCN41_DMUB_BOOT_MAILBOX_RDY) != 0u ? 1u : 0u);

    uint32_t fb_base_24 = DCN41_FG(DCN41_DCN_VM_FB_LOCATION_BASE, FB_BASE, state->fb_location_base);
    state->fb_base_mc = (uint64_t)fb_base_24 << 24;

    bool hw_pwr_done = (state->scratch0 & DCN41_DMUB_BOOT_HW_POWER_INIT_DONE) != 0u;
    bool ring_sane = (state->inbox1_size != 0u) &&
                     (state->inbox1_size <= DMUB_RING_MAX_BYTES) &&
                     ((state->inbox1_size % DCN41_DMUB_CMD_SIZE) == 0u) &&
                     (state->inbox1_wptr < state->inbox1_size) &&
                     ((state->inbox1_wptr % DCN41_DMUB_CMD_SIZE) == 0u) &&
                     (state->inbox1_rptr < state->inbox1_size) &&
                     ((state->inbox1_rptr % DCN41_DMUB_CMD_SIZE) == 0u);

    if (state->enabled == 0u) {
        state->verdict = (uint8_t)DCN41_DMUB_NOT_RUNNING;
    } else if (state->soft_reset != 0u) {
        state->verdict = (uint8_t)DCN41_DMUB_IN_RESET;
    } else if (state->mailbox_rdy == 0u || (state->dal_fw != 0u && !hw_pwr_done)) {
        state->verdict = (uint8_t)DCN41_DMUB_NOT_READY;
    } else if (!ring_sane) {
        state->verdict = (uint8_t)DCN41_DMUB_RING_INSANE;
    } else if (state->inbox1_wptr == state->inbox1_rptr) {
        state->verdict = (uint8_t)DCN41_DMUB_ALIVE_IDLE;
    } else {
        state->verdict = (uint8_t)DCN41_DMUB_ALIVE_BUSY;
    }

    uint32_t cw4_base_29 = DCN41_FG(DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS,
                                    DMCUB_REGION3_CW4_BASE_ADDRESS, state->cw4_base);
    uint32_t cw4_top_29  = DCN41_FG(DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS,
                                    DMCUB_REGION3_CW4_TOP_ADDRESS, state->cw4_top);
    uint32_t cw4_en      = DCN41_FG(DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS,
                                    DMCUB_REGION3_CW4_ENABLE, state->cw4_top);
    uint32_t inbox_masked = state->inbox1_base &
                            DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS__DMCUB_REGION3_CW4_BASE_ADDRESS_MASK;

    uint32_t r4_top_29 = DCN41_FG(DCN41_DMCUB_REGION4_TOP_ADDRESS,
                                  DMCUB_REGION4_TOP_ADDRESS, state->region4_top);
    uint32_t r4_en     = DCN41_FG(DCN41_DMCUB_REGION4_TOP_ADDRESS,
                                  DMCUB_REGION4_ENABLE, state->region4_top);

    uint64_t cw4_mc =
        ((uint64_t)(state->cw4_offset_high &
                    DCN41_DMCUB_REGION3_CW4_OFFSET_HIGH__DMCUB_REGION3_CW4_OFFSET_HIGH_MASK) << 32) |
        (uint64_t)(state->cw4_offset &
                   DCN41_DMCUB_REGION3_CW4_OFFSET__DMCUB_REGION3_CW4_OFFSET_MASK);
    uint64_t r4_mc =
        ((uint64_t)(state->region4_offset_high &
                    DCN41_DMCUB_REGION4_OFFSET_HIGH__DMCUB_REGION4_OFFSET_HIGH_MASK) << 32) |
        (uint64_t)(state->region4_offset &
                   DCN41_DMCUB_REGION4_OFFSET__DMCUB_REGION4_OFFSET_MASK);

    if (state->inbox1_size != 0u &&
        cw4_en != 0u &&
        state->inbox1_base != DCN41_DMUB_REGION4_INBOX1_BASE &&
        inbox_masked >= cw4_base_29 &&
        (uint64_t)inbox_masked + (uint64_t)state->inbox1_size - 1u <= (uint64_t)cw4_top_29) {
        state->ring_map = (uint8_t)DCN41_DMUB_MAP_CW4;
        state->ring_addr = cw4_mc + (uint64_t)(inbox_masked - cw4_base_29);
    } else if (state->inbox1_size != 0u &&
               state->inbox1_base == DCN41_DMUB_REGION4_INBOX1_BASE &&
               r4_en != 0u &&
               (uint64_t)state->inbox1_size - 1u <= (uint64_t)r4_top_29) {
        state->ring_map = (uint8_t)DCN41_DMUB_MAP_REGION4;
        state->ring_addr = r4_mc;
    } else {
        state->ring_map = (uint8_t)DCN41_DMUB_MAP_UNKNOWN;
        state->ring_addr = 0u;
    }

    return DCN41_OK;
}

int dcn41_dmub_gpint(struct dcn41_dev *dev, uint32_t cmd_code,
                     uint16_t param, uint32_t limit_us)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (cmd_code > 0xFFFu) {
        return DCN41_E_ARG;
    }

    uint32_t reg_gpint = DCN41_ADDR(dev, DCN41_DMCUB_GPINT_DATAIN1);
    if (reg_gpint == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t request = (1u << DCN41_DMUB_GPINT_STATUS_SHIFT) |
                       ((cmd_code & 0xFFFu) << DCN41_DMUB_GPINT_COMMAND_SHIFT) |
                       (uint32_t)param;
    uint32_t cleared = request & ~DCN41_DMUB_GPINT_STATUS_MASK;

    int rc = dcn41_write(dev, reg_gpint, request);
    if (rc != DCN41_OK) {
        return rc;
    }

    for (uint32_t i = 0u; i < limit_us; ++i) {
        dev->udelay(dev->cookie, 1u);
        uint32_t cur = 0u;
        rc = dcn41_read(dev, reg_gpint, &cur);
        if (rc != DCN41_OK) {
            return rc;
        }
        if (cur == DMUB_BUS_DEAD) {
            return DCN41_E_HW;
        }
        if (cur == cleared) {
            return DCN41_OK;
        }
    }
    return DCN41_E_TIMEOUT;
}

int dcn41_dmub_gpint_response(struct dcn41_dev *dev, uint32_t *out_val)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_val == NULL) {
        return DCN41_E_ARG;
    }
    return dcn41_read(dev, DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH7), out_val);
}

int dcn41_dmub_ring_attach(struct dcn41_dmub_ring *ring, struct dcn41_dev *dev,
                           const struct dcn41_dmub_state *state,
                           dcn41_mem_read32_fn rfn, dcn41_mem_write32_fn wfn,
                           void *ctx)
{
    if (ring == NULL) {
        return DCN41_E_ARG;
    }
    dmub_zero_mem(ring, sizeof(*ring));

    if (state == NULL || rfn == NULL || wfn == NULL) {
        return DCN41_E_ARG;
    }
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (state->verdict != (uint8_t)DCN41_DMUB_ALIVE_IDLE ||
        state->ring_map == (uint8_t)DCN41_DMUB_MAP_UNKNOWN ||
        state->ring_addr == 0u) {
        return DCN41_E_STATE;
    }

    ring->dev       = dev;
    ring->mread     = rfn;
    ring->mwrite    = wfn;
    ring->mcookie   = ctx;
    ring->ring_addr = state->ring_addr;
    ring->capacity  = state->inbox1_size;
    ring->wptr      = state->inbox1_wptr;
    ring->rptr      = state->inbox1_rptr;
    ring->submitted = 0u;
    ring->reported  = 0u;
    ring->magic     = DMUB_RING_SENTINEL;
    return DCN41_OK;
}

bool dcn41_dmub_ring_full(const struct dcn41_dmub_ring *ring)
{
    if (ring == NULL || ring->capacity == 0u) {
        return true;
    }
    uint32_t used = dmub_ring_used_bytes(ring->wptr, ring->rptr, ring->capacity);
    return used == (ring->capacity - DCN41_DMUB_CMD_SIZE);
}

int dcn41_dmub_ring_submit_batch(struct dcn41_dmub_ring *ring,
                                 const struct dcn41_dmub_cmd *cmds,
                                 uint32_t count)
{
    if (!dmub_ring_attached(ring)) {
        return DCN41_E_UNINIT;
    }
    if (cmds == NULL || count == 0u) {
        return DCN41_E_ARG;
    }

    uint32_t reg_wptr = DCN41_ADDR(ring->dev, DCN41_DMCUB_INBOX1_WPTR);
    uint32_t reg_rptr = DCN41_ADDR(ring->dev, DCN41_DMCUB_INBOX1_RPTR);
    if (reg_wptr == DCN41_BAD_OFFSET || reg_rptr == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t hw_wptr = 0u;
    int rc = dcn41_read(ring->dev, reg_wptr, &hw_wptr);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (hw_wptr != ring->wptr) {
        return DCN41_E_RACE;
    }

    uint32_t hw_rptr = 0u;
    rc = dcn41_read(ring->dev, reg_rptr, &hw_rptr);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (!dmub_ptr_valid(hw_rptr, ring->capacity) || !dmub_ptr_valid(ring->wptr, ring->capacity)) {
        return DCN41_E_HW;
    }
    ring->rptr = hw_rptr;

    uint32_t used = dmub_ring_used_bytes(ring->wptr, hw_rptr, ring->capacity);
    uint32_t free_slots = (ring->capacity - used) / DCN41_DMUB_CMD_SIZE;
    if (count >= free_slots) {
        return DCN41_E_FULL;
    }

    uint32_t cursor = ring->wptr;
    for (uint32_t c = 0u; c < count; ++c) {
        uint64_t slot_mc = ring->ring_addr + (uint64_t)cursor;
        for (uint32_t w = 0u; w < 16u; ++w) {
            uint32_t word = dmub_cmd_word_at(&cmds[c], w);
            ring->mwrite(ring->mcookie, slot_mc + (uint64_t)(w * 4u), word);
        }
        for (uint32_t w = 0u; w < 16u; ++w) {
            uint32_t expected = dmub_cmd_word_at(&cmds[c], w);
            uint32_t actual = ring->mread(ring->mcookie, slot_mc + (uint64_t)(w * 4u));
            if (actual != expected) {
                return DCN41_E_READBACK;
            }
        }
        cursor += DCN41_DMUB_CMD_SIZE;
        if (cursor >= ring->capacity) {
            cursor -= ring->capacity;
        }
    }

    rc = dcn41_write(ring->dev, reg_wptr, cursor);
    if (rc != DCN41_OK) {
        return rc;
    }
    ring->wptr = cursor;
    ring->submitted += count;
    return DCN41_OK;
}

int dcn41_dmub_ring_submit(struct dcn41_dmub_ring *ring,
                           const struct dcn41_dmub_cmd *cmd)
{
    return dcn41_dmub_ring_submit_batch(ring, cmd, 1u);
}

int dcn41_dmub_ring_wait_idle(struct dcn41_dmub_ring *ring, uint32_t limit_us)
{
    if (!dmub_ring_attached(ring)) {
        return DCN41_E_UNINIT;
    }
    if (!dmub_ptr_valid(ring->rptr, ring->capacity) || !dmub_ptr_valid(ring->wptr, ring->capacity)) {
        return DCN41_E_HW;
    }

    uint32_t reg_rptr = DCN41_ADDR(ring->dev, DCN41_DMCUB_INBOX1_RPTR);
    if (reg_rptr == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    for (uint32_t i = 0u; i < limit_us; ++i) {
        uint32_t hw_rptr = 0u;
        int rc = dcn41_read(ring->dev, reg_rptr, &hw_rptr);
        if (rc != DCN41_OK) {
            return rc;
        }
        if (!dmub_ptr_valid(hw_rptr, ring->capacity)) {
            return DCN41_E_HW;
        }

        uint32_t advanced = dmub_ring_used_bytes(hw_rptr, ring->rptr, ring->capacity);
        ring->reported += advanced / DCN41_DMUB_CMD_SIZE;
        ring->rptr = hw_rptr;

        if (ring->rptr == ring->wptr) {
            return DCN41_OK;
        }
        ring->dev->udelay(ring->dev->cookie, 1u);
    }
    return DCN41_E_TIMEOUT;
}

int dcn41_dmub_ring_return_data(const struct dcn41_dmub_ring *ring,
                                struct dcn41_dmub_cmd *out_cmd)
{
    if (!dmub_ring_attached(ring)) {
        return DCN41_E_UNINIT;
    }
    if (out_cmd == NULL) {
        return DCN41_E_ARG;
    }
    if (!dmub_ptr_valid(ring->rptr, ring->capacity)) {
        return DCN41_E_HW;
    }

    uint32_t prev_off = (ring->rptr == 0u)
                            ? (ring->capacity - DCN41_DMUB_CMD_SIZE)
                            : (ring->rptr - DCN41_DMUB_CMD_SIZE);
    uint64_t slot_mc = ring->ring_addr + (uint64_t)prev_off;

    for (uint32_t w = 0u; w < 16u; ++w) {
        uint32_t word = ring->mread(ring->mcookie, slot_mc + (uint64_t)(w * 4u));
        dmub_cmd_set_word(out_cmd, w, word);
    }
    return DCN41_OK;
}

uint32_t dcn41_dmub_header(uint8_t type, uint8_t sub, uint8_t bytes, bool ret)
{
    uint32_t hdr = 0u;
    hdr |= ((uint32_t)type << DCN41_DMUB_HDR_TYPE_SHIFT) & DCN41_DMUB_HDR_TYPE_MASK;
    hdr |= ((uint32_t)sub << DCN41_DMUB_HDR_SUB_TYPE_SHIFT) & DCN41_DMUB_HDR_SUB_TYPE_MASK;
    if (ret) {
        hdr |= DCN41_DMUB_HDR_RET_STATUS_MASK;
    }
    hdr |= ((uint32_t)bytes << DCN41_DMUB_HDR_PAYLOAD_BYTES_SHIFT) &
           DCN41_DMUB_HDR_PAYLOAD_BYTES_MASK;
    return hdr;
}

void dcn41_dmub_cmd_zero(struct dcn41_dmub_cmd *cmd)
{
    if (cmd == NULL) {
        return;
    }
    dmub_zero_mem(cmd, sizeof(*cmd));
}

void dcn41_dmub_build_encoder_control(struct dcn41_dmub_cmd *cmd,
                                      uint8_t digid, uint8_t action,
                                      uint8_t digmode, uint8_t lanenum,
                                      uint32_t pclk_khz, uint8_t bpc_atom,
                                      bool hdmi)
{
    if (cmd == NULL) {
        return;
    }
    dcn41_dmub_cmd_zero(cmd);

    uint32_t pclk_10khz = pclk_khz / 10u;
    if (hdmi) {
        if (bpc_atom == 0x03u) {
            pclk_10khz = (uint32_t)(((uint64_t)pclk_10khz * 30u) / 24u);
        } else if (bpc_atom == 0x04u) {
            pclk_10khz = (uint32_t)(((uint64_t)pclk_10khz * 36u) / 24u);
        } else if (bpc_atom == 0x05u) {
            pclk_10khz = (uint32_t)(((uint64_t)pclk_10khz * 48u) / 24u);
        }
    }

    cmd->header = dcn41_dmub_header(DCN41_DMUB_CMD_VBIOS,
                                    DCN41_DMUB_VBIOS_DIGX_ENCODER_CONTROL,
                                    (uint8_t)sizeof(struct dcn41_dmub_encoder_stream_setup_v1_5),
                                    false);
    cmd->payload[0] = digid;
    cmd->payload[1] = action;
    cmd->payload[2] = digmode;
    cmd->payload[3] = lanenum;
    dmub_le32_store(&cmd->payload[4], pclk_10khz);
    cmd->payload[8] = bpc_atom;
    cmd->payload[9] = 0u;
}

void dcn41_dmub_build_transmitter_control(struct dcn41_dmub_cmd *cmd,
                                          uint8_t phyid, uint8_t action,
                                          uint8_t mode_laneset, uint8_t lanenum,
                                          uint32_t pclk_khz, uint8_t hpdsel,
                                          uint8_t digfe_sel, uint8_t connobj_id,
                                          uint8_t hpo_instance, bool skip_ssc)
{
    if (cmd == NULL) {
        return;
    }
    dcn41_dmub_cmd_zero(cmd);

    cmd->header = dcn41_dmub_header(DCN41_DMUB_CMD_VBIOS,
                                    DCN41_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL,
                                    (uint8_t)sizeof(struct dcn41_dmub_transmitter_control_v1_7),
                                    false);
    cmd->payload[0]  = phyid;
    cmd->payload[1]  = action;
    cmd->payload[2]  = mode_laneset;
    cmd->payload[3]  = lanenum;
    dmub_le32_store(&cmd->payload[4], pclk_khz / 10u);
    cmd->payload[8]  = hpdsel;
    cmd->payload[9]  = digfe_sel;
    cmd->payload[10] = connobj_id;
    cmd->payload[11] = hpo_instance;
    cmd->payload[12] = 0u;
    cmd->payload[13] = skip_ssc ? 1u : 0u;
}

void dcn41_dmub_build_transmitter_control_uhbr(struct dcn41_dmub_cmd *cmd,
                                              uint8_t phyid, uint8_t action,
                                              uint8_t mode_laneset, uint8_t lanenum,
                                              uint32_t symclk_10khz, uint8_t hpdsel,
                                              uint8_t connobj_id, uint8_t hpo_instance,
                                              uint8_t txffe_lane_sel, bool skip_ssc)
{
    if (cmd == NULL) {
        return;
    }
    dcn41_dmub_cmd_zero(cmd);

    cmd->header = dcn41_dmub_header(DCN41_DMUB_CMD_VBIOS,
                                    DCN41_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL,
                                    (uint8_t)sizeof(struct dcn41_dmub_transmitter_control_v1_7),
                                    false);
    cmd->payload[0]  = phyid;
    cmd->payload[1]  = action;
    cmd->payload[2]  = mode_laneset;
    cmd->payload[3]  = lanenum;
    dmub_le32_store(&cmd->payload[4], symclk_10khz);
    cmd->payload[8]  = hpdsel;
    cmd->payload[9]  = 0u;
    cmd->payload[10] = connobj_id;
    cmd->payload[11] = hpo_instance;
    cmd->payload[12] = txffe_lane_sel;
    cmd->payload[13] = skip_ssc ? 1u : 0u;
}

void dcn41_dmub_build_set_pixel_clock(struct dcn41_dmub_cmd *cmd,
                                      uint32_t pclk_100hz, uint8_t pll_id,
                                      uint8_t enc_obj, uint8_t enc_mode,
                                      uint8_t misc, uint8_t crtc, uint8_t dcr)
{
    if (cmd == NULL) {
        return;
    }
    dcn41_dmub_cmd_zero(cmd);

    cmd->header = dcn41_dmub_header(DCN41_DMUB_CMD_VBIOS,
                                    DCN41_DMUB_VBIOS_SET_PIXEL_CLOCK,
                                    (uint8_t)sizeof(struct dcn41_dmub_set_pixel_clock_v1_7),
                                    false);
    dmub_le32_store(&cmd->payload[0], pclk_100hz);
    cmd->payload[4] = pll_id;
    cmd->payload[5] = enc_obj;
    cmd->payload[6] = enc_mode;
    cmd->payload[7] = misc;
    cmd->payload[8] = crtc;
    cmd->payload[9] = dcr;
}

void dcn41_dmub_build_disp_power_gating(struct dcn41_dmub_cmd *cmd,
                                        uint8_t pipe_id, bool en)
{
    if (cmd == NULL) {
        return;
    }
    dcn41_dmub_cmd_zero(cmd);

    cmd->header = dcn41_dmub_header(DCN41_DMUB_CMD_VBIOS,
                                    DCN41_DMUB_VBIOS_ENABLE_DISP_POWER_GATING,
                                    (uint8_t)sizeof(struct dcn41_dmub_disp_power_gating_v2_1),
                                    false);
    cmd->payload[0] = pipe_id;
    cmd->payload[1] = en ? 1u : 0u;
}

void dcn41_dmub_build_query_feature_caps(struct dcn41_dmub_cmd *cmd)
{
    if (cmd == NULL) {
        return;
    }
    dcn41_dmub_cmd_zero(cmd);

    cmd->header = dcn41_dmub_header(DCN41_DMUB_CMD_QUERY_FEATURE_CAPS,
                                    0u,
                                    (uint8_t)sizeof(struct dcn41_dmub_feature_caps),
                                    true);
}

int dcn41_dmub_fw_meta_from_blob(const uint8_t *buf, uint32_t len, uint32_t tail_off,
                                 struct dcn41_dmub_fw_meta_info *out)
{
    if (buf == NULL || out == NULL || len == 0u) {
        return DCN41_E_ARG;
    }
    if ((uint64_t)len < (uint64_t)DMUB_FW_TRAILER_BYTES + (uint64_t)tail_off) {
        return DCN41_E_ARG;
    }

    const uint8_t *meta = buf + (len - tail_off - DMUB_FW_TRAILER_BYTES);
    uint32_t magic = dmub_le32_load(meta);
    if (magic != DCN41_DMUB_FW_META_MAGIC) {
        return DCN41_E_ARG;
    }

    out->magic_value           = magic;
    out->fw_region_size        = dmub_le32_load(meta + 4u);
    out->trace_buffer_size     = dmub_le32_load(meta + 8u);
    out->fw_version            = dmub_le32_load(meta + 12u);
    out->dal_fw                = meta[16];
    out->reserved[0]           = meta[17];
    out->reserved[1]           = meta[18];
    out->reserved[2]           = meta[19];
    out->shared_state_size     = dmub_le32_load(meta + 20u);
    out->shared_state_features = dmub_le16_load(meta + 24u);
    out->reserved2             = dmub_le16_load(meta + 26u);
    out->feature_bits          = dmub_le32_load(meta + 28u);
    return DCN41_OK;
}

int dcn41_dmub_fw_meta_scan(const uint8_t *buf, uint32_t len,
                            struct dcn41_dmub_fw_meta_info *out)
{
    for (uint32_t off = 0u; off < 16u; ++off) {
        if (dcn41_dmub_fw_meta_from_blob(buf, len, off, out) == DCN41_OK) {
            return DCN41_OK;
        }
    }
    return DCN41_E_ARG;
}

int dcn41_dmub_fw_meta_from_psp(const uint8_t *signed_buf, uint32_t signed_len,
                                struct dcn41_dmub_fw_meta_info *out,
                                uint32_t *out_code_len)
{
    if (signed_buf == NULL || out == NULL ||
        signed_len < (DMUB_PSP_BLOCK_BYTES + DMUB_PSP_BLOCK_BYTES + DMUB_FW_TRAILER_BYTES)) {
        return DCN41_E_ARG;
    }

    const uint8_t *body = signed_buf + DMUB_PSP_BLOCK_BYTES;
    uint32_t body_len = signed_len - (2u * DMUB_PSP_BLOCK_BYTES);

    if (dcn41_dmub_fw_meta_scan(body, body_len, out) == DCN41_OK) {
        if (out_code_len != NULL) {
            *out_code_len = body_len;
        }
        return DCN41_OK;
    }

    if (body_len >= DMUB_PSP_BLOCK_BYTES + DMUB_FW_TRAILER_BYTES) {
        uint32_t shorter_len = body_len - DMUB_PSP_BLOCK_BYTES;
        if (dcn41_dmub_fw_meta_scan(body, shorter_len, out) == DCN41_OK) {
            if (out_code_len != NULL) {
                *out_code_len = shorter_len;
            }
            return DCN41_OK;
        }
    }

    return DCN41_E_ARG;
}

int dcn41_dmub_is_supported(struct dcn41_dev *dev, bool *out_sup)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out_sup == NULL) {
        return DCN41_E_ARG;
    }
    *out_sup = false;

    uint32_t val = 0u;
    int rc = dcn41_read(dev, DCN41_ADDR(dev, DCN41_CC_DC_PIPE_DIS), &val);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (val == DMUB_BUS_DEAD) {
        return DCN41_E_HW;
    }

    *out_sup = (DCN41_FG(DCN41_CC_DC_PIPE_DIS, DC_DMCUB_ENABLE, val) != 0u);
    return DCN41_OK;
}

int dcn41_dmub_verify_reset(struct dcn41_dev *dev)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }

    uint32_t cntl = 0u;
    int rc = dcn41_read(dev, DCN41_ADDR(dev, DCN41_DMCUB_CNTL), &cntl);
    if (rc != DCN41_OK) {
        return rc;
    }
    uint32_t cntl2 = 0u;
    rc = dcn41_read(dev, DCN41_ADDR(dev, DCN41_DMCUB_CNTL2), &cntl2);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (cntl == DMUB_BUS_DEAD || cntl2 == DMUB_BUS_DEAD) {
        return DCN41_E_HW;
    }

    uint32_t en  = DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, cntl);
    uint32_t rst = DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, cntl2);
    if (en != 0u || rst == 0u) {
        return DCN41_E_STATE;
    }
    return DCN41_OK;
}

int dcn41_dmub_write_boot_options(struct dcn41_dev *dev, uint32_t opts)
{
    int rc = dcn41_dmub_verify_reset(dev);
    if (rc != DCN41_OK) {
        return rc;
    }
    return dcn41_write(dev, DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH14), opts);
}

int dcn41_dmub_stop_and_reset(struct dcn41_dev *dev, uint32_t limit_us)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }

    uint32_t r_cntl    = DCN41_ADDR(dev, DCN41_DMCUB_CNTL);
    uint32_t r_cntl2   = DCN41_ADDR(dev, DCN41_DMCUB_CNTL2);
    uint32_t r_scratch7 = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH7);
    uint32_t r_gpint   = DCN41_ADDR(dev, DCN41_DMCUB_GPINT_DATAIN1);
    if (r_cntl == DCN41_BAD_OFFSET || r_cntl2 == DCN41_BAD_OFFSET ||
        r_scratch7 == DCN41_BAD_OFFSET || r_gpint == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t cntl = 0u;
    int rc = dcn41_read(dev, r_cntl, &cntl);
    if (rc != DCN41_OK) {
        return rc;
    }
    uint32_t cntl2 = 0u;
    rc = dcn41_read(dev, r_cntl2, &cntl2);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (cntl == DMUB_BUS_DEAD || cntl2 == DMUB_BUS_DEAD) {
        return DCN41_E_HW;
    }
    if (DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, cntl) == 0u ||
        DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, cntl2) != 0u) {
        return DCN41_E_STATE;
    }
    if (limit_us == 0u) {
        return DCN41_E_ARG;
    }

    uint32_t scratch = 0u;
    rc = dcn41_read(dev, r_scratch7, &scratch);
    if (rc != DCN41_OK) {
        return rc;
    }
    uint32_t orig_gpint = 0u;
    rc = dcn41_read(dev, r_gpint, &orig_gpint);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t stop_cmd = DCN41_DMUB_GPINT_STOP_FW << DCN41_DMUB_GPINT_COMMAND_SHIFT;
    uint32_t stop_req = stop_cmd | (1u << DCN41_DMUB_GPINT_STATUS_SHIFT);

    if ((orig_gpint & DCN41_DMUB_GPINT_STATUS_MASK) != 0u ||
        (orig_gpint & DCN41_DMUB_GPINT_COMMAND_MASK) == stop_cmd ||
        scratch == DCN41_DMUB_GPINT_STOP_FW_RESPONSE ||
        scratch == DMUB_BUS_DEAD) {
        return DCN41_E_STATE;
    }

    uint32_t clear_regs[14];
    clear_regs[0]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW2_TOP_ADDRESS);
    clear_regs[1]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW3_TOP_ADDRESS);
    clear_regs[2]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS);
    clear_regs[3]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW5_TOP_ADDRESS);
    clear_regs[4]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW6_TOP_ADDRESS);
    clear_regs[5]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW7_TOP_ADDRESS);
    clear_regs[6]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION4_TOP_ADDRESS);
    clear_regs[7]  = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_RPTR);
    clear_regs[8]  = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_WPTR);
    clear_regs[9]  = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_RPTR);
    clear_regs[10] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_WPTR);
    clear_regs[11] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_RPTR);
    clear_regs[12] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_WPTR);
    clear_regs[13] = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH0);
    for (uint32_t i = 0u; i < 14u; ++i) {
        if (clear_regs[i] == DCN41_BAD_OFFSET) {
            return DCN41_E_WINDOW;
        }
    }

    rc = dcn41_write(dev, r_gpint, stop_req);
    if (rc != DCN41_OK) {
        return rc;
    }

    bool parked = false;
    int poll_err = DCN41_OK;
    for (uint32_t i = 0u; i < limit_us; ++i) {
        uint32_t cur_gpint = 0u;
        poll_err = dcn41_read(dev, r_gpint, &cur_gpint);
        if (poll_err != DCN41_OK) {
            break;
        }
        if (cur_gpint != stop_req && cur_gpint != stop_cmd && cur_gpint != orig_gpint) {
            return DCN41_E_RACE;
        }

        uint32_t cur_scratch = 0u;
        poll_err = dcn41_read(dev, r_scratch7, &cur_scratch);
        if (poll_err != DCN41_OK) {
            break;
        }

        uint32_t cur_cntl = 0u;
        poll_err = dcn41_read(dev, r_cntl, &cur_cntl);
        if (poll_err != DCN41_OK) {
            break;
        }
        if (cur_scratch == DMUB_BUS_DEAD || cur_cntl == DMUB_BUS_DEAD) {
            poll_err = DCN41_E_HW;
            break;
        }

        if (cur_gpint == stop_cmd &&
            cur_scratch == DCN41_DMUB_GPINT_STOP_FW_RESPONSE &&
            DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_PWAIT_MODE_STATUS, cur_cntl) != 0u) {
            cntl = cur_cntl;
            parked = true;
            break;
        }
        dev->udelay(dev->cookie, 1u);
    }

    if (!parked) {
        uint32_t cleanup_gpint = 0u;
        if (dcn41_read(dev, r_gpint, &cleanup_gpint) == DCN41_OK) {
            if (cleanup_gpint == stop_req || cleanup_gpint == stop_cmd) {
                (void)dcn41_write(dev, r_gpint, 0u);
            }
        }
        return (poll_err != DCN41_OK) ? poll_err : DCN41_E_TIMEOUT;
    }

    rc = dcn41_write(dev, r_cntl2,
                     cntl2 | DCN41_M(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET));
    if (rc != DCN41_OK) {
        return rc;
    }
    dev->udelay(dev->cookie, 1u);

    uint32_t rb_cntl2 = 0u;
    rc = dcn41_read(dev, r_cntl2, &rb_cntl2);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (rb_cntl2 == DMUB_BUS_DEAD ||
        DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, rb_cntl2) == 0u) {
        return DCN41_E_READBACK;
    }

    rc = dcn41_write(dev, r_cntl,
                     cntl & ~DCN41_M(DCN41_DMCUB_CNTL, DMCUB_ENABLE));
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t rb_cntl = 0u;
    rc = dcn41_read(dev, r_cntl, &rb_cntl);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (rb_cntl == DMUB_BUS_DEAD ||
        DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, rb_cntl) != 0u) {
        return DCN41_E_READBACK;
    }

    for (uint32_t i = 0u; i < 14u; ++i) {
        rc = dcn41_write(dev, clear_regs[i], 0u);
        if (rc != DCN41_OK) {
            return rc;
        }
    }

    uint32_t final_gpint = 0u;
    rc = dcn41_read(dev, r_gpint, &final_gpint);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (final_gpint == stop_cmd || final_gpint == stop_req) {
        return dcn41_write(dev, r_gpint, 0u);
    }
    if (final_gpint != 0u) {
        return DCN41_E_RACE;
    }
    return DCN41_OK;
}

int dcn41_dmub_prepare_cold_reset(struct dcn41_dev *dev)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }

    uint32_t r_cntl  = DCN41_ADDR(dev, DCN41_DMCUB_CNTL);
    uint32_t r_cntl2 = DCN41_ADDR(dev, DCN41_DMCUB_CNTL2);
    uint32_t r_gpint = DCN41_ADDR(dev, DCN41_DMCUB_GPINT_DATAIN1);
    if (r_cntl == DCN41_BAD_OFFSET || r_cntl2 == DCN41_BAD_OFFSET ||
        r_gpint == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t clear_regs[14];
    clear_regs[0]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW2_TOP_ADDRESS);
    clear_regs[1]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW3_TOP_ADDRESS);
    clear_regs[2]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS);
    clear_regs[3]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW5_TOP_ADDRESS);
    clear_regs[4]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW6_TOP_ADDRESS);
    clear_regs[5]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW7_TOP_ADDRESS);
    clear_regs[6]  = DCN41_ADDR(dev, DCN41_DMCUB_REGION4_TOP_ADDRESS);
    clear_regs[7]  = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_RPTR);
    clear_regs[8]  = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_WPTR);
    clear_regs[9]  = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_RPTR);
    clear_regs[10] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_WPTR);
    clear_regs[11] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_RPTR);
    clear_regs[12] = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_WPTR);
    clear_regs[13] = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH0);
    for (uint32_t i = 0u; i < 14u; ++i) {
        if (clear_regs[i] == DCN41_BAD_OFFSET) {
            return DCN41_E_WINDOW;
        }
    }

    uint32_t cntl = 0u;
    int rc = dcn41_read(dev, r_cntl, &cntl);
    if (rc != DCN41_OK) {
        return rc;
    }
    uint32_t cntl2 = 0u;
    rc = dcn41_read(dev, r_cntl2, &cntl2);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (cntl == DMUB_BUS_DEAD || cntl2 == DMUB_BUS_DEAD) {
        return DCN41_E_HW;
    }
    /* Refuse with zero writes if DMUB is currently running out of reset. */
    if (DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, cntl) != 0u &&
        DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, cntl2) == 0u) {
        return DCN41_E_STATE;
    }

    if (DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, cntl2) == 0u) {
        rc = dcn41_write(dev, r_cntl2,
                         cntl2 | DCN41_M(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET));
        if (rc != DCN41_OK) {
            return rc;
        }
        dev->udelay(dev->cookie, 1u);
    }
    uint32_t rb_cntl2 = 0u;
    rc = dcn41_read(dev, r_cntl2, &rb_cntl2);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (rb_cntl2 == DMUB_BUS_DEAD ||
        DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, rb_cntl2) == 0u) {
        return DCN41_E_READBACK;
    }

    if (DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, cntl) != 0u) {
        rc = dcn41_write(dev, r_cntl,
                         cntl & ~DCN41_M(DCN41_DMCUB_CNTL, DMCUB_ENABLE));
        if (rc != DCN41_OK) {
            return rc;
        }
    }
    uint32_t rb_cntl = 0u;
    rc = dcn41_read(dev, r_cntl, &rb_cntl);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (rb_cntl == DMUB_BUS_DEAD ||
        DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, rb_cntl) != 0u) {
        return DCN41_E_READBACK;
    }

    for (uint32_t i = 0u; i < 14u; ++i) {
        rc = dcn41_write(dev, clear_regs[i], 0u);
        if (rc != DCN41_OK) {
            return rc;
        }
    }
    return dcn41_write(dev, r_gpint, 0u);
}

static int dmub_write_cw(struct dcn41_dev *dev, const struct dcn41_dmub_window *w,
                         uint32_t r_off, uint32_t r_hi, uint32_t r_base, uint32_t r_top,
                         uint32_t base_mask, uint32_t top_mask, uint32_t en_mask)
{
    int rc = dcn41_write(dev, r_off, (uint32_t)(w->gpu_addr & 0xFFFFFF00u));
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = dcn41_write(dev, r_hi, (uint32_t)((w->gpu_addr >> 32) & 0xFFFFu));
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = dcn41_write(dev, r_base, w->base & base_mask);
    if (rc != DCN41_OK) {
        return rc;
    }
    return dcn41_write(dev, r_top, (w->top & top_mask) | en_mask);
}

static int dmub_write_uncached_region(struct dcn41_dev *dev, const struct dcn41_dmub_window *w,
                                      uint32_t r_off, uint32_t r_hi, uint32_t r_top,
                                      uint32_t top_mask, uint32_t en_mask)
{
    int rc = dcn41_write(dev, r_off, (uint32_t)(w->gpu_addr & 0xFFFFFF00u));
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = dcn41_write(dev, r_hi, (uint32_t)((w->gpu_addr >> 32) & 0xFFFFu));
    if (rc != DCN41_OK) {
        return rc;
    }
    uint32_t limit = (w->top - w->base) - 1u;
    return dcn41_write(dev, r_top, (limit & top_mask) | en_mask);
}

static int dmub_write_mailbox(struct dcn41_dev *dev,
                              uint32_t r_base, uint32_t r_size,
                              uint32_t r_rptr, uint32_t r_wptr,
                              uint32_t base_val, uint32_t size_val)
{
    int rc = dcn41_write(dev, r_base, base_val);
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = dcn41_write(dev, r_size, size_val);
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = dcn41_write(dev, r_rptr, 0u);
    if (rc != DCN41_OK) {
        return rc;
    }
    return dcn41_write(dev, r_wptr, 0u);
}

int dcn41_dmub_program_windows(struct dcn41_dev *dev,
                               const struct dcn41_dmub_handoff_windows *cfg)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (cfg == NULL) {
        return DCN41_E_ARG;
    }

    if (cfg->inbox1_base != DCN41_DMUB_CW4_BASE ||
        cfg->inbox1_size != DCN41_DMUB_RB_SIZE ||
        cfg->outbox1_base != DCN41_DMUB_CW4_BASE + DCN41_DMUB_RB_SIZE ||
        cfg->outbox1_size != DCN41_DMUB_RB_SIZE ||
        cfg->outbox0_base != DCN41_DMUB_OUTBOX0_TRACE_BASE ||
        cfg->outbox0_size == 0u ||
        cfg->cw3.base != DCN41_DMUB_CW3_BASE ||
        cfg->cw4.base != DCN41_DMUB_CW4_BASE ||
        cfg->cw5.base != DCN41_DMUB_CW5_BASE ||
        cfg->cw6.base != DCN41_DMUB_CW6_BASE ||
        cfg->region6.base != DCN41_DMUB_CW6_BASE) {
        return DCN41_E_ARG;
    }

    if (!dmub_window_valid(&cfg->cw3) ||
        !dmub_window_valid(&cfg->cw4) ||
        !dmub_window_valid(&cfg->cw5) ||
        !dmub_window_valid(&cfg->cw6) ||
        !dmub_window_valid(&cfg->region6)) {
        return DCN41_E_ARG;
    }

    if ((cfg->cw4.top - cfg->cw4.base) != DMUB_CW4_EXACT_SPAN ||
        (cfg->cw5.top - cfg->cw5.base) <= DCN41_DMUB_TRACE_ENTRY_OFFSET ||
        cfg->outbox0_size != (cfg->cw5.top - cfg->cw5.base) - DCN41_DMUB_TRACE_ENTRY_OFFSET) {
        return DCN41_E_ARG;
    }

    int rc = dcn41_dmub_verify_reset(dev);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t r_cw3_off  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW3_OFFSET);
    uint32_t r_cw3_hi   = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW3_OFFSET_HIGH);
    uint32_t r_cw3_base = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW3_BASE_ADDRESS);
    uint32_t r_cw3_top  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW3_TOP_ADDRESS);

    uint32_t r_cw4_off  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_OFFSET);
    uint32_t r_cw4_hi   = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_OFFSET_HIGH);
    uint32_t r_cw4_base = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS);
    uint32_t r_cw4_top  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS);

    uint32_t r_cw5_off  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW5_OFFSET);
    uint32_t r_cw5_hi   = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW5_OFFSET_HIGH);
    uint32_t r_cw5_base = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW5_BASE_ADDRESS);
    uint32_t r_cw5_top  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW5_TOP_ADDRESS);

    uint32_t r_r5_off   = DCN41_ADDR(dev, DCN41_DMCUB_REGION5_OFFSET);
    uint32_t r_r5_hi    = DCN41_ADDR(dev, DCN41_DMCUB_REGION5_OFFSET_HIGH);
    uint32_t r_r5_top   = DCN41_ADDR(dev, DCN41_DMCUB_REGION5_TOP_ADDRESS);

    uint32_t r_cw6_off  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW6_OFFSET);
    uint32_t r_cw6_hi   = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW6_OFFSET_HIGH);
    uint32_t r_cw6_base = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW6_BASE_ADDRESS);
    uint32_t r_cw6_top  = DCN41_ADDR(dev, DCN41_DMCUB_REGION3_CW6_TOP_ADDRESS);

    uint32_t r_r6_off   = DCN41_ADDR(dev, DCN41_DMCUB_REGION6_OFFSET);
    uint32_t r_r6_hi    = DCN41_ADDR(dev, DCN41_DMCUB_REGION6_OFFSET_HIGH);
    uint32_t r_r6_top   = DCN41_ADDR(dev, DCN41_DMCUB_REGION6_TOP_ADDRESS);

    uint32_t r_r4_top   = DCN41_ADDR(dev, DCN41_DMCUB_REGION4_TOP_ADDRESS);

    uint32_t r_ob0_base = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_BASE_ADDRESS);
    uint32_t r_ob0_size = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_SIZE);
    uint32_t r_ob0_rptr = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_RPTR);
    uint32_t r_ob0_wptr = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX0_WPTR);

    uint32_t r_ib1_base = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_BASE_ADDRESS);
    uint32_t r_ib1_size = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_SIZE);
    uint32_t r_ib1_rptr = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_RPTR);
    uint32_t r_ib1_wptr = DCN41_ADDR(dev, DCN41_DMCUB_INBOX1_WPTR);

    uint32_t r_ob1_base = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_BASE_ADDRESS);
    uint32_t r_ob1_size = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_SIZE);
    uint32_t r_ob1_rptr = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_RPTR);
    uint32_t r_ob1_wptr = DCN41_ADDR(dev, DCN41_DMCUB_OUTBOX1_WPTR);

    uint32_t all_regs[35] = {
        r_cw3_off, r_cw3_hi, r_cw3_base, r_cw3_top,
        r_cw4_off, r_cw4_hi, r_cw4_base, r_cw4_top,
        r_cw5_off, r_cw5_hi, r_cw5_base, r_cw5_top,
        r_r5_off,  r_r5_hi,  r_r5_top,
        r_cw6_off, r_cw6_hi, r_cw6_base, r_cw6_top,
        r_r6_off,  r_r6_hi,  r_r6_top,
        r_r4_top,
        r_ob0_base, r_ob0_size, r_ob0_rptr, r_ob0_wptr,
        r_ib1_base, r_ib1_size, r_ib1_rptr, r_ib1_wptr,
        r_ob1_base, r_ob1_size, r_ob1_rptr, r_ob1_wptr
    };
    for (uint32_t i = 0u; i < 35u; ++i) {
        if (all_regs[i] == DCN41_BAD_OFFSET) {
            return DCN41_E_WINDOW;
        }
    }

    rc = dmub_write_cw(dev, &cfg->cw3, r_cw3_off, r_cw3_hi, r_cw3_base, r_cw3_top,
                       DCN41_DMCUB_REGION3_CW3_BASE_ADDRESS__DMCUB_REGION3_CW3_BASE_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW3_TOP_ADDRESS__DMCUB_REGION3_CW3_TOP_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW3_TOP_ADDRESS__DMCUB_REGION3_CW3_ENABLE_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_cw(dev, &cfg->cw4, r_cw4_off, r_cw4_hi, r_cw4_base, r_cw4_top,
                       DCN41_DMCUB_REGION3_CW4_BASE_ADDRESS__DMCUB_REGION3_CW4_BASE_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_TOP_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW4_TOP_ADDRESS__DMCUB_REGION3_CW4_ENABLE_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_cw(dev, &cfg->cw5, r_cw5_off, r_cw5_hi, r_cw5_base, r_cw5_top,
                       DCN41_DMCUB_REGION3_CW5_BASE_ADDRESS__DMCUB_REGION3_CW5_BASE_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW5_TOP_ADDRESS__DMCUB_REGION3_CW5_TOP_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW5_TOP_ADDRESS__DMCUB_REGION3_CW5_ENABLE_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_uncached_region(dev, &cfg->cw5, r_r5_off, r_r5_hi, r_r5_top,
                                    DCN41_DMCUB_REGION5_TOP_ADDRESS__DMCUB_REGION5_TOP_ADDRESS_MASK,
                                    DCN41_DMCUB_REGION5_TOP_ADDRESS__DMCUB_REGION5_ENABLE_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_cw(dev, &cfg->cw6, r_cw6_off, r_cw6_hi, r_cw6_base, r_cw6_top,
                       DCN41_DMCUB_REGION3_CW6_BASE_ADDRESS__DMCUB_REGION3_CW6_BASE_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW6_TOP_ADDRESS__DMCUB_REGION3_CW6_TOP_ADDRESS_MASK,
                       DCN41_DMCUB_REGION3_CW6_TOP_ADDRESS__DMCUB_REGION3_CW6_ENABLE_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_uncached_region(dev, &cfg->region6, r_r6_off, r_r6_hi, r_r6_top,
                                    DCN41_DMCUB_REGION6_TOP_ADDRESS__DMCUB_REGION6_TOP_ADDRESS_MASK,
                                    DCN41_DMCUB_REGION6_TOP_ADDRESS__DMCUB_REGION6_ENABLE_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_write(dev, r_r4_top, 0u);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_mailbox(dev, r_ob0_base, r_ob0_size, r_ob0_rptr, r_ob0_wptr,
                            cfg->outbox0_base, cfg->outbox0_size);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dmub_write_mailbox(dev, r_ib1_base, r_ib1_size, r_ib1_rptr, r_ib1_wptr,
                            cfg->inbox1_base, cfg->inbox1_size);
    if (rc != DCN41_OK) {
        return rc;
    }

    return dmub_write_mailbox(dev, r_ob1_base, r_ob1_size, r_ob1_rptr, r_ob1_wptr,
                              cfg->outbox1_base, cfg->outbox1_size);
}

int dcn41_dmub_release_and_wait(struct dcn41_dev *dev, uint32_t psp_ver,
                                uint32_t limit_us)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (limit_us == 0u) {
        return DCN41_E_ARG;
    }

    uint32_t r_cntl      = DCN41_ADDR(dev, DCN41_DMCUB_CNTL);
    uint32_t r_cntl2     = DCN41_ADDR(dev, DCN41_DMCUB_CNTL2);
    uint32_t r_mmhub_rst = DCN41_ADDR(dev, DCN41_MMHUBBUB_SOFT_RESET);
    uint32_t r_scratch15 = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH15);
    uint32_t r_scratch0  = DCN41_ADDR(dev, DCN41_DMCUB_SCRATCH0);
    if (r_cntl == DCN41_BAD_OFFSET || r_cntl2 == DCN41_BAD_OFFSET ||
        r_mmhub_rst == DCN41_BAD_OFFSET || r_scratch15 == DCN41_BAD_OFFSET ||
        r_scratch0 == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }

    uint32_t cntl = 0u;
    int rc = dcn41_read(dev, r_cntl, &cntl);
    if (rc != DCN41_OK) {
        return rc;
    }
    uint32_t cntl2 = 0u;
    rc = dcn41_read(dev, r_cntl2, &cntl2);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (cntl == DMUB_BUS_DEAD || cntl2 == DMUB_BUS_DEAD) {
        return DCN41_E_HW;
    }
    if (DCN41_FG(DCN41_DMCUB_CNTL, DMCUB_ENABLE, cntl) != 0u ||
        DCN41_FG(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET, cntl2) == 0u) {
        return DCN41_E_STATE;
    }

    uint32_t mmhub_rst = 0u;
    rc = dcn41_read(dev, r_mmhub_rst, &mmhub_rst);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (mmhub_rst == DMUB_BUS_DEAD) {
        return DCN41_E_HW;
    }
    rc = dcn41_write(dev, r_mmhub_rst,
                     mmhub_rst & ~DCN41_M(DCN41_MMHUBBUB_SOFT_RESET, DMUIF_SOFT_RESET));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_write(dev, r_scratch15, psp_ver & DMUB_PSP_VER_MASK);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_write(dev, r_cntl,
                     cntl |
                     DCN41_M(DCN41_DMCUB_CNTL, DMCUB_ENABLE) |
                     DCN41_M(DCN41_DMCUB_CNTL, DMCUB_TRACEPORT_EN));
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_write(dev, r_cntl2,
                     cntl2 & ~DCN41_M(DCN41_DMCUB_CNTL2, DMCUB_SOFT_RESET));
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t ready_bits = DCN41_DMUB_BOOT_DAL_FW |
                          DCN41_DMUB_BOOT_MAILBOX_RDY |
                          DCN41_DMUB_BOOT_HW_POWER_INIT_DONE;
    for (uint32_t i = 0u; i < limit_us; ++i) {
        uint32_t boot = 0u;
        rc = dcn41_read(dev, r_scratch0, &boot);
        if (rc != DCN41_OK) {
            return rc;
        }
        if (boot == DMUB_BUS_DEAD) {
            return DCN41_E_HW;
        }
        if ((boot & ready_bits) == ready_bits) {
            return DCN41_OK;
        }
        dev->udelay(dev->cookie, 1u);
    }
    return DCN41_E_TIMEOUT;
}
