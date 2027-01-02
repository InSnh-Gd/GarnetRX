// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_DMUBCMD_FLOW_H
#define GARNET_DCN_DMUBCMD_FLOW_H

#include <stdint.h>
#include "dmubcmd.h"

namespace rdna4dm {

struct Probe {
    rdna4dm_pre pre {};
    uint32_t r4Enabled = 0u;
    uint32_t r4Lo = 0u;
    uint32_t r4Hi = 0u;
    uint64_t fbBaseMc = 0ULL;
    uint64_t vramSize = 0ULL;
};

inline uint32_t window_base(const Probe &p, uint64_t *base) {
    return rdna4dr_region4_base(p.r4Lo, p.r4Hi, p.r4Enabled, p.fbBaseMc, p.vramSize, base);
}

template <class E>
inline rdna4dm_send_out send(E &e,
                             uint32_t hdr,
                             uint32_t d1,
                             uint32_t d2,
                             uint32_t replaySrc = RDNA4DM_NO_REPLAY,
                             uint32_t tplId = RDNA4DM_TPL_NONE) {
    rdna4dm_send_out o {};
    o.status = RDNA4DR_BAD_ARG;
    o.hdr = hdr;
    o.d1 = d1;
    o.d2 = d2;
    o.base = ~0ULL;

    const bool isReplay = (replaySrc != RDNA4DM_NO_REPLAY);
    const bool isTemplate = (tplId != RDNA4DM_TPL_NONE);
    const struct rdna4dm_tpl *tplPtr = rdna4dm_tpl_get(tplId);

    // Stage 1: pure allowlist gate prior to any MMIO or VRAM touch.
    uint32_t gateRc = 0u;
    if (isTemplate) {
        if (isReplay || !tplPtr) {
            gateRc = RDNA4DR_PAYLOAD_REFUSED;
        } else {
            hdr = tplPtr->dw[0];
            d1 = tplPtr->dw[1];
            d2 = tplPtr->dw[2];
            o.hdr = hdr;
            o.d1 = d1;
            o.d2 = d2;
        }
    } else if (!isReplay) {
        gateRc = rdna4dm_slot_check(hdr, d1, d2);
    } else if ((replaySrc % RDNA4DM_SLOT_BYTES) != 0u || replaySrc >= RDNA4DM_RING_SIZE) {
        gateRc = RDNA4DR_REPLAY_REFUSED;
    }
    if (gateRc != 0u) {
        o.status = gateRc;
        return o;
    }

    // Stage 2: probe live DMCUB state and derive REGION4 VRAM window base.
    Probe p {};
    if (!e.probe(&p)) {
        o.status = RDNA4DR_NO_DEVICE;
        return o;
    }
    uint64_t base = ~0ULL;
    const uint32_t winRc = window_base(p, &base);
    o.base = base;
    if (winRc != RDNA4DR_OK) {
        o.status = winRc;
        return o;
    }

    // Stage 3: validate live ring readiness, size, idle state, and non-wrap.
    const uint32_t preRc = rdna4dm_precheck(&p.pre);
    if (preRc != 0u) {
        o.status = preRc;
        return o;
    }
    const uint32_t wptr0 = p.pre.wptr;
    const uint32_t rptr0 = p.pre.rptr;
    const uint32_t next = wptr0 + RDNA4DM_SLOT_BYTES;
    o.old_wptr = wptr0;
    o.new_wptr = next;
    o.rptr_start = rptr0;
    o.rptr_end = rptr0;

    uint32_t slot[RDNA4DM_SLOT_DWORDS] = {};
    uint32_t back[RDNA4DM_SLOT_DWORDS] = {};
    if (isReplay) {
        if ((replaySrc + RDNA4DM_SLOT_BYTES) > wptr0) {
            o.status = RDNA4DR_REPLAY_REFUSED;
            return o;
        }
        if (!e.rd(base + replaySrc, slot, RDNA4DM_SLOT_DWORDS)) {
            o.status = RDNA4DR_VRAM_READ_FAILED;
            return o;
        }
        hdr = slot[0];
        d1 = slot[1];
        d2 = slot[2];
        o.hdr = hdr;
        o.d1 = d1;
        o.d2 = d2;
        const uint32_t replayRc = rdna4dm_slot_check(slot[0], slot[1], slot[2]);
        if (replayRc != 0u) {
            o.status = replayRc;
            return o;
        }
    } else if (isTemplate) {
        rdna4dm_tpl_slot(slot, tplPtr);
        const uint32_t tplRc = rdna4dm_tpl_slot_check(slot);
        if (tplRc != 0u) {
            o.status = tplRc;
            return o;
        }
    } else {
        rdna4dm_build_slot(slot, hdr, d1, d2);
    }

    // Stage 4-5: stage slot in VRAM and verify bit-exact readback before moving WPTR.
    if (!e.wr(base + wptr0, slot, RDNA4DM_SLOT_DWORDS)) {
        o.status = RDNA4DR_SLOT_WRITE_FAILED;
        return o;
    }
    if (!e.rd(base + wptr0, back, RDNA4DM_SLOT_DWORDS)) {
        o.status = RDNA4DR_VRAM_READ_FAILED;
        return o;
    }
    for (unsigned i = 0u; i < RDNA4DM_SLOT_DWORDS; ++i) {
        if (back[i] != slot[i]) {
            o.status = RDNA4DR_READBACK_MISMATCH;
            return o;
        }
    }

    // Stage 6: confirm inbox pointers remain idle at wptr0.
    if (e.wptr() != wptr0) {
        o.status = RDNA4DR_RING_BUSY;
        return o;
    }
    if (e.rptr() != wptr0) {
        o.status = RDNA4DR_RING_BUSY;
        return o;
    }

    // Stage 7-8: sample frame counter witness and advance DMCUB_INBOX1_WPTR once.
    o.frames0 = e.frames();
    const uint64_t startUs = e.now_us();
    if (!e.wrWptr(next)) {
        o.status = RDNA4DR_WPTR_REFUSED;
        o.frames1 = e.frames();
        return o;
    }
    o.sent = 1u;

    // Stage 9: bounded completion poll with zero retries.
    bool done = false;
    uint32_t curRptr = rptr0;
    const uint32_t pollMax = rdna4dm_poll_max_for(slot[0]);
    for (uint32_t n = 0; n < pollMax; n++) {
        o.polls += 1u;
        curRptr = e.rptr();
        if (curRptr == 0xFFFFFFFFu) {
            break;
        }
        if (curRptr == next) {
            done = true;
            break;
        }
        e.delay_us(RDNA4DM_POLL_STEP_US);
    }
    o.rptr_end = curRptr;
    o.frames1 = e.frames();
    o.elapsed_us = static_cast<uint32_t>(e.now_us() - startUs);
    if (!done) { o.status = RDNA4DR_POLL_TIMEOUT; return o; }

    // Stage 10: synchronize VBIOS ring tracking dwords (+0x3114..+0x311c) and verify.
    const uint32_t vars[3] = { RDNA4DM_VAR_CMDSIZE_VALUE, rptr0, next };
    uint32_t readVars[3] = { 0u, 0u, 0u };
    const bool varsOk = e.wr(base + RDNA4DM_VAR_LASTSIZE, vars, 3u) &&
                        e.rd(base + RDNA4DM_VAR_LASTSIZE, readVars, 3u) &&
                        readVars[0] == vars[0] && readVars[1] == vars[1] && readVars[2] == vars[2];
    if (!varsOk) {
        o.status = RDNA4DR_VARS_FAILED;
        return o;
    }
    o.vars = 1u;
    o.status = RDNA4DR_OK;
    return o;
}

struct ModeResult {
    uint32_t status = RDNA4DR_BAD_ARG;
    uint32_t saved = 0u;
    uint32_t dirty = 0u;
    uint64_t base = ~0ULL;
    uint32_t block[RDNA4DM_MODE_DWORDS] = {};
    uint32_t before[RDNA4DM_MODE_DWORDS] = {};
};

template <class E>
inline ModeResult mode(E &e, uint64_t opCode, rdna4dm_mode_state &state) {
    ModeResult out {};
    out.saved = state.saved;
    out.dirty = state.dirty;

    const uint32_t gateRc = rdna4dm_mode_gate(opCode, &state);
    if (gateRc != 0u) {
        out.status = gateRc;
        return out;
    }

    Probe p {};
    if (!e.probe(&p)) {
        out.status = RDNA4DR_NO_DEVICE;
        return out;
    }
    uint64_t winBase = ~0ULL;
    const uint32_t winRc = window_base(p, &winBase);
    out.base = winBase;
    if (winRc != RDNA4DR_OK) {
        out.status = winRc;
        return out;
    }
    if (!p.pre.enabled || p.pre.soft_reset) {
        out.status = RDNA4DR_DMUB_NOT_READY;
        return out;
    }
    if (opCode != RDNA4DM_MODE_SAVE) {
        const uint32_t idleRc = rdna4dm_idle_gate(&p.pre);
        if (idleRc != 0u) {
            out.status = idleRc;
            return out;
        }
    }
    if (!e.rd(winBase + RDNA4DM_MODE_BLOCK, out.before, RDNA4DM_MODE_DWORDS)) {
        out.status = RDNA4DR_VRAM_READ_FAILED;
        return out;
    }

    if (opCode == RDNA4DM_MODE_SAVE) {
        for (unsigned idx = 0u; idx < RDNA4DM_MODE_DWORDS; ++idx) {
            state.buf[idx] = out.before[idx];
            out.block[idx] = out.before[idx];
        }
        state.saved = 1u;
        state.dirty = 0u;
        out.saved = 1u;
        out.dirty = 0u;
        out.status = RDNA4DR_OK;
        return out;
    }

    uint32_t payload[RDNA4DM_MODE_DWORDS] = {};
    rdna4dm_mode_words(opCode, &state, payload);
    if (opCode != RDNA4DM_MODE_RESTORE) {
        state.dirty = 1u;
        out.dirty = 1u;
    }
    if (!e.wr(winBase + RDNA4DM_MODE_BLOCK, payload, RDNA4DM_MODE_DWORDS)) {
        out.status = RDNA4DR_SLOT_WRITE_FAILED;
        return out;
    }
    if (!e.rd(winBase + RDNA4DM_MODE_BLOCK, out.block, RDNA4DM_MODE_DWORDS)) {
        out.status = RDNA4DR_VRAM_READ_FAILED;
        return out;
    }
    for (unsigned idx = 0u; idx < RDNA4DM_MODE_DWORDS; ++idx) {
        if (out.block[idx] != payload[idx]) {
            out.status = RDNA4DR_READBACK_MISMATCH;
            return out;
        }
    }
    if (opCode == RDNA4DM_MODE_RESTORE) {
        state.dirty = 0u;
        out.dirty = 0u;
    }
    out.status = RDNA4DR_OK;
    return out;
}

struct CtxResult {
    uint32_t status = RDNA4DR_BAD_ARG;
    uint32_t before = 0u;
    uint32_t after = 0u;
    uint32_t ctx = 0u;
    uint32_t value = 0u;
    uint64_t base = ~0ULL;
};

template <class E>
inline CtxResult ctx(E &e, uint64_t arg) {
    CtxResult out {};
    out.ctx = static_cast<uint32_t>(arg & 0xFFFFu);
    out.value = static_cast<uint32_t>(arg >> 32);

    const uint32_t gateRc = rdna4dm_ctx_gate(arg);
    if (gateRc != 0u) {
        out.status = gateRc;
        return out;
    }

    Probe p {};
    if (!e.probe(&p)) {
        out.status = RDNA4DR_NO_DEVICE;
        return out;
    }
    uint64_t winBase = ~0ULL;
    const uint32_t winRc = window_base(p, &winBase);
    out.base = winBase;
    if (winRc != RDNA4DR_OK) {
        out.status = winRc;
        return out;
    }
    if (!p.pre.enabled || p.pre.soft_reset) {
        out.status = RDNA4DR_DMUB_NOT_READY;
        return out;
    }
    const uint32_t idleRc = rdna4dm_idle_gate(&p.pre);
    if (idleRc != 0u) {
        out.status = idleRc;
        return out;
    }

    const uint64_t markerOff = winBase + out.ctx + RDNA4DM_CTX_STATUS;
    if (!e.rd(markerOff, &out.before, 1u)) {
        out.status = RDNA4DR_VRAM_READ_FAILED;
        return out;
    }
    if (!e.wr(markerOff, &out.value, 1u)) {
        out.status = RDNA4DR_SLOT_WRITE_FAILED;
        return out;
    }
    if (!e.rd(markerOff, &out.after, 1u)) {
        out.status = RDNA4DR_VRAM_READ_FAILED;
        return out;
    }
    out.status = (out.after == out.value) ? static_cast<uint32_t>(RDNA4DR_OK)
                                          : static_cast<uint32_t>(RDNA4DR_READBACK_MISMATCH);
    return out;
}

} // namespace rdna4dm

#endif // GARNET_DCN_DMUBCMD_FLOW_H
