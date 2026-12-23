#include "dcn41_io.h"

#pragma GCC poison float double

struct irq_reg_binding {
    uint32_t en_reg;
    uint32_t ack_reg;
    uint32_t status_reg;
    uint32_t en_mask;
    uint32_t ack_mask;
    bool     is_hpd_edge;
};

static int irq_resolve_binding(const struct dcn41_dev *dev, struct dcn41_irq irq,
                               struct irq_reg_binding *out)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }

    out->en_reg = DCN41_BAD_OFFSET;
    out->ack_reg = DCN41_BAD_OFFSET;
    out->status_reg = DCN41_BAD_OFFSET;
    out->en_mask = 0u;
    out->ack_mask = 0u;
    out->is_hpd_edge = false;

    switch (irq.kind) {
    case DCN41_IRQ_VSTARTUP:
        if (irq.inst >= DCN41_NUM_PIPES) {
            return DCN41_E_INST;
        }
        out->en_reg = DCN41_ADDR_I(dev, DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, irq.inst);
        out->ack_reg = out->en_reg;
        out->en_mask = DCN41_M(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VSTARTUP_INT_EN);
        out->ack_mask = DCN41_M(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VSTARTUP_EVENT_CLEAR);
        break;

    case DCN41_IRQ_VUPDATE_NO_LOCK:
        if (irq.inst >= DCN41_NUM_PIPES) {
            return DCN41_E_INST;
        }
        out->en_reg = DCN41_ADDR_I(dev, DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, irq.inst);
        out->ack_reg = out->en_reg;
        out->en_mask = DCN41_M(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VUPDATE_NO_LOCK_INT_EN);
        out->ack_mask = DCN41_M(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VUPDATE_NO_LOCK_EVENT_CLEAR);
        break;

    case DCN41_IRQ_PFLIP:
        if (irq.inst >= DCN41_NUM_PIPES) {
            return DCN41_E_INST;
        }
        out->en_reg = DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, irq.inst);
        out->ack_reg = out->en_reg;
        out->en_mask = DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_INT_MASK);
        out->ack_mask = DCN41_M(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_CLEAR);
        break;

    case DCN41_IRQ_HPD:
        if (irq.inst >= DCN41_NUM_HPD) {
            return DCN41_E_INST;
        }
        out->en_reg = DCN41_ADDR_I(dev, DCN41_HPD_DC_HPD_INT_CONTROL, irq.inst);
        out->ack_reg = out->en_reg;
        out->status_reg = DCN41_ADDR_I(dev, DCN41_HPD_DC_HPD_INT_STATUS, irq.inst);
        out->en_mask = DCN41_M(DCN41_HPD_DC_HPD_INT_CONTROL, DC_HPD_INT_EN);
        out->ack_mask = DCN41_M(DCN41_HPD_DC_HPD_INT_CONTROL, DC_HPD_INT_ACK);
        out->is_hpd_edge = true;
        if (out->status_reg == DCN41_BAD_OFFSET) {
            return DCN41_E_WINDOW;
        }
        break;

    case DCN41_IRQ_HPD_RX:
        if (irq.inst >= DCN41_NUM_HPD) {
            return DCN41_E_INST;
        }
        out->en_reg = DCN41_ADDR_I(dev, DCN41_HPD_DC_HPD_INT_CONTROL, irq.inst);
        out->ack_reg = out->en_reg;
        out->en_mask = DCN41_M(DCN41_HPD_DC_HPD_INT_CONTROL, DC_HPD_RX_INT_EN);
        out->ack_mask = DCN41_M(DCN41_HPD_DC_HPD_INT_CONTROL, DC_HPD_RX_INT_ACK);
        break;

    case DCN41_IRQ_DMCUB_OUTBOX:
        if (irq.inst != 0u) {
            return DCN41_E_INST;
        }
        out->en_reg = DCN41_ADDR(dev, DCN41_DMCUB_INTERRUPT_ENABLE);
        out->ack_reg = DCN41_ADDR(dev, DCN41_DMCUB_INTERRUPT_ACK);
        out->en_mask = DCN41_M(DCN41_DMCUB_INTERRUPT_ENABLE, DMCUB_OUTBOX1_READY_INT_EN);
        out->ack_mask = DCN41_M(DCN41_DMCUB_INTERRUPT_ACK, DMCUB_OUTBOX1_READY_INT_ACK);
        break;

    default:
        return DCN41_E_ARG;
    }

    if (out->en_reg == DCN41_BAD_OFFSET || out->ack_reg == DCN41_BAD_OFFSET) {
        return DCN41_E_WINDOW;
    }
    return DCN41_OK;
}

static int irq_ack_bound(struct dcn41_dev *dev, const struct irq_reg_binding *b)
{
    if (!b->is_hpd_edge) {
        return dcn41_update(dev, b->ack_reg, b->ack_mask, b->ack_mask);
    }

    uint32_t sense_delayed = 0u;
    int rc = dcn41_get(dev, b->status_reg,
                       DCN41_HPD_DC_HPD_INT_STATUS__DC_HPD_SENSE_DELAYED_MASK,
                       DCN41_HPD_DC_HPD_INT_STATUS__DC_HPD_SENSE_DELAYED__SHIFT,
                       &sense_delayed);
    if (rc != DCN41_OK) {
        return rc;
    }

    rc = dcn41_update(dev, b->ack_reg, b->ack_mask, b->ack_mask);
    if (rc != DCN41_OK) {
        return rc;
    }

    uint32_t next_polarity = (sense_delayed != 0u) ? 0u : 1u;
    return dcn41_update(dev, b->ack_reg,
                        DCN41_M(DCN41_HPD_DC_HPD_INT_CONTROL, DC_HPD_INT_POLARITY),
                        DCN41_FV(DCN41_HPD_DC_HPD_INT_CONTROL, DC_HPD_INT_POLARITY, next_polarity));
}

struct dcn41_irq dcn41_ih_to_irq(uint32_t client, uint32_t src, uint32_t ctx0)
{
    struct dcn41_irq decoded;
    decoded.kind = (uint8_t)DCN41_IRQ_NONE;
    decoded.inst = 0u;

    if (client != DCN41_IH_CLIENT_DCE) {
        return decoded;
    }

    if (src >= DCN41_IH_SRC_VSTARTUP_OTG0 && src <= DCN41_IH_SRC_VSTARTUP_OTG0 + 5u) {
        decoded.kind = (uint8_t)DCN41_IRQ_VSTARTUP;
        decoded.inst = (uint8_t)(src - DCN41_IH_SRC_VSTARTUP_OTG0);
    } else if (src >= DCN41_IH_SRC_VLINE0_OTG0 && src <= DCN41_IH_SRC_VLINE0_OTG0 + 4u) {
        decoded.kind = (uint8_t)DCN41_IRQ_VLINE0;
        decoded.inst = (uint8_t)(src - DCN41_IH_SRC_VLINE0_OTG0);
    } else if (src == DCN41_IH_SRC_VLINE0_OTG5) {
        decoded.kind = (uint8_t)DCN41_IRQ_VLINE0;
        decoded.inst = 5u;
    } else if (src >= DCN41_IH_SRC_PFLIP_HUBP0 && src <= DCN41_IH_SRC_PFLIP_HUBP0 + 5u) {
        decoded.kind = (uint8_t)DCN41_IRQ_PFLIP;
        decoded.inst = (uint8_t)(src - DCN41_IH_SRC_PFLIP_HUBP0);
    } else if (src >= DCN41_IH_SRC_VUPDATE_NO_LOCK_OTG0 &&
               src <= DCN41_IH_SRC_VUPDATE_NO_LOCK_OTG0 + 5u) {
        decoded.kind = (uint8_t)DCN41_IRQ_VUPDATE_NO_LOCK;
        decoded.inst = (uint8_t)(src - DCN41_IH_SRC_VUPDATE_NO_LOCK_OTG0);
    } else if (src == DCN41_IH_SRC_DMCUB_OUTBOX) {
        decoded.kind = (uint8_t)DCN41_IRQ_DMCUB_OUTBOX;
        decoded.inst = 0u;
    } else if (src == DCN41_IH_SRC_HPD) {
        if (ctx0 <= 5u) {
            decoded.kind = (uint8_t)DCN41_IRQ_HPD;
            decoded.inst = (uint8_t)ctx0;
        } else if (ctx0 <= 11u) {
            decoded.kind = (uint8_t)DCN41_IRQ_HPD_RX;
            decoded.inst = (uint8_t)(ctx0 - 6u);
        }
    }

    return decoded;
}

int dcn41_irq_ack(struct dcn41_dev *dev, struct dcn41_irq irq)
{
    struct irq_reg_binding b;
    int rc = irq_resolve_binding(dev, irq, &b);
    if (rc != DCN41_OK) {
        return rc;
    }
    return irq_ack_bound(dev, &b);
}

int dcn41_irq_set(struct dcn41_dev *dev, struct dcn41_irq irq, bool on)
{
    struct irq_reg_binding b;
    int rc = irq_resolve_binding(dev, irq, &b);
    if (rc != DCN41_OK) {
        return rc;
    }
    rc = irq_ack_bound(dev, &b);
    if (rc != DCN41_OK) {
        return rc;
    }
    return dcn41_update(dev, b.en_reg, b.en_mask, on ? b.en_mask : 0u);
}

int dcn41_otg_irq_status(struct dcn41_dev *dev, uint32_t pipe,
                         struct dcn41_otg_irq_status *out)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t word = 0u;
    int rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, pipe), &word);
    if (rc != DCN41_OK) {
        return rc;
    }
    if (word == 0xFFFFFFFFu) {
        return DCN41_E_HW;
    }

    out->raw = word;
    out->vstartup_int_en =
        (uint8_t)DCN41_FG(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VSTARTUP_INT_EN, word);
    out->vstartup_occurred =
        (uint8_t)DCN41_FG(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VSTARTUP_EVENT_OCCURRED, word);
    out->vstartup_int_status =
        (uint8_t)DCN41_FG(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VSTARTUP_INT_STATUS, word);
    out->vupdate_no_lock_int_en =
        (uint8_t)DCN41_FG(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VUPDATE_NO_LOCK_INT_EN, word);
    out->vupdate_no_lock_occurred =
        (uint8_t)DCN41_FG(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VUPDATE_NO_LOCK_EVENT_OCCURRED, word);
    out->vupdate_no_lock_int_status =
        (uint8_t)DCN41_FG(DCN41_OTG_OTG_GLOBAL_SYNC_STATUS, VUPDATE_NO_LOCK_INT_STATUS, word);
    return DCN41_OK;
}

int dcn41_hubp_flip_irq_status(struct dcn41_dev *dev, uint32_t pipe,
                               struct dcn41_flip_irq_status *out)
{
    if (!dcn41_ready(dev)) {
        return DCN41_E_UNINIT;
    }
    if (out == NULL) {
        return DCN41_E_ARG;
    }
    if (pipe >= DCN41_NUM_PIPES) {
        return DCN41_E_INST;
    }

    uint32_t word = 0u;
    int rc = dcn41_read(dev, DCN41_ADDR_I(dev, DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, pipe), &word);
    if (rc != DCN41_OK) {
        return rc;
    }

    out->raw = word;
    out->int_mask =
        (uint8_t)DCN41_FG(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_INT_MASK, word);
    out->int_type =
        (uint8_t)DCN41_FG(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_INT_TYPE, word);
    out->occurred =
        (uint8_t)DCN41_FG(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_OCCURRED, word);
    out->int_status =
        (uint8_t)DCN41_FG(DCN41_HUBPREQ_DCSURF_SURFACE_FLIP_INTERRUPT, SURFACE_FLIP_INT_STATUS, word);
    return DCN41_OK;
}
