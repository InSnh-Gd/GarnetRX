#ifndef DCN41_IO_INLINE_H
#define DCN41_IO_INLINE_H

#include "dcn41.h"

/* Pack, unpack, mask, and resolve DCN register fields and addresses */
#define DCN41_FV(REG, FIELD, val) \
    (((uint32_t)(val) << REG##__##FIELD##__SHIFT) & REG##__##FIELD##_MASK)

#define DCN41_FG(REG, FIELD, word) \
    (((uint32_t)(word) & REG##__##FIELD##_MASK) >> REG##__##FIELD##__SHIFT)

#define DCN41_M(REG, FIELD) \
    (REG##__##FIELD##_MASK)

#define DCN41_ADDR_I(dev, R, idx) \
    dcn41_abs((dev), R(idx), R##_BASE_IDX)

#define DCN41_ADDR(dev, R) \
    dcn41_abs((dev), R, R##_BASE_IDX)

static inline bool dcn41_ready(const struct dcn41_dev *d)
{
    if (d == NULL) {
        return false;
    }
    if (d->magic != DCN41_DEV_MAGIC) {
        return false;
    }
    return (d->rreg != NULL) && (d->wreg != NULL) && (d->udelay != NULL);
}

static inline int dcn41_read(struct dcn41_dev *d, uint32_t reg, uint32_t *out)
{
    if (reg == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }
    *out = d->rreg(d->cookie, reg);
    return DCN41_OK;
}

static inline int dcn41_write(struct dcn41_dev *d, uint32_t reg, uint32_t val)
{
    if (reg == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }
    d->wreg(d->cookie, reg, val);
    return DCN41_OK;
}

static inline int dcn41_update(struct dcn41_dev *d, uint32_t reg,
                               uint32_t field_mask, uint32_t shifted_val)
{
    uint32_t existing = 0u;
    int rc = dcn41_read(d, reg, &existing);
    if (rc != DCN41_OK) {
        return rc;
    }
    return dcn41_write(d, reg, (existing & ~field_mask) | shifted_val);
}

static inline int dcn41_set(struct dcn41_dev *d, uint32_t reg, uint32_t base_val,
                            uint32_t field_mask, uint32_t shifted_val)
{
    return dcn41_write(d, reg, (base_val & ~field_mask) | shifted_val);
}

static inline int dcn41_get(struct dcn41_dev *d, uint32_t reg,
                            uint32_t field_mask, uint32_t field_shift, uint32_t *out)
{
    uint32_t raw_word = 0u;
    int rc = dcn41_read(d, reg, &raw_word);
    if (rc != DCN41_OK) {
        return rc;
    }
    *out = (raw_word & field_mask) >> field_shift;
    return DCN41_OK;
}

static inline int dcn41_wait(struct dcn41_dev *d, uint32_t reg,
                             uint32_t field_mask, uint32_t field_shift,
                             uint32_t target, uint32_t wait_us, uint32_t retries)
{
    if (reg == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }
    for (uint32_t iter = 0u; ; ++iter) {
        if (iter > 0u) {
            if (wait_us >= 1000u) {
                d->udelay(d->cookie, (wait_us / 1000u) * 1000u);
            } else if (wait_us > 0u) {
                d->udelay(d->cookie, wait_us);
            }
        }
        uint32_t raw_word = 0u;
        int rc = dcn41_read(d, reg, &raw_word);
        if (rc != DCN41_OK) {
            return rc;
        }
        if (raw_word == 0xFFFFFFFFu) {
            return DCN41_E_HW;
        }
        uint32_t sampled = (raw_word & field_mask) >> field_shift;
        if (sampled == target) {
            return DCN41_OK;
        }
        if (iter == retries) {
            return DCN41_E_TIMEOUT;
        }
    }
}

#endif /* DCN41_IO_INLINE_H */
