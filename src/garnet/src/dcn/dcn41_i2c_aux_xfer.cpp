// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_i2c_aux_xfer.cpp: DCN 4.1 hardware transport for HDMI DC_I2C (lines 0..3)
// and DisplayPort DP_AUX0..3 I2C-over-AUX / native DPCD.
// All register writes pass through dcn41_allow_write(); locks are dedicated to
// DC_I2C / DP_AUX and released across inter-transaction reply delays.

#include "dcn41_i2c_aux_xfer.hpp"
#include "dcn41_ddc_pad_pure.h"
#include "dcn41_hdcp_hw_pure.h"
#include "dcn_internal.hpp"
#include "amd/native_disp.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

namespace rdna4dcn {
namespace {

IOLock *gDcnI2cLock = nullptr;
IOLock *gDcnAuxLock[rdna4ddc::kMaxAuxInsts] = {};
volatile uint32_t gAuxModesetActive[rdna4ddc::kMaxAuxInsts] = {};
volatile uint32_t gAuxDpmsBlanked[rdna4ddc::kMaxAuxInsts] = {};
volatile uint32_t gI2cModesetActive[rdna4ddcpad::kMaxDdcLines] = {};
volatile uint32_t gTransportShuttingDown = 0u;

IOLock *ensure_lock(IOLock **slot) {
    IOLock *lk = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(slot, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

uint32_t hw_rd_seg(uint32_t baseIdx, uint32_t off) {
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev || baseIdx >= DCN41_NUM_SEGS) {
        return 0xFFFFFFFFu;
    }
    if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(baseIdx, off)) {
        return 0xFFFFFFFFu;
    }
    const uint32_t absAddr = dcn41_abs_rd(&gDcn.d, off, baseIdx);
    if (absAddr == DCN41_BAD_OFFSET) return 0xFFFFFFFFu;
    return dcn_rreg(&gDcn, absAddr);
}

bool hw_wr_seg2(uint32_t off, uint32_t val, const char *tag) {
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
        return false;
    }
    if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(2u, off)) {
        return false;
    }
    if (!dcn_display_txn_ok(tag)) return false;
    const uint32_t absAddr = dcn41_abs(&gDcn.d, off, 2u);
    if (absAddr == DCN41_BAD_OFFSET) return false;
    if (!dcn41_allow_write(&gDcn.allow, absAddr, val, tag)) {
        return false;
    }
    amdgpu::WREG32(*gDcn.dev, absAddr, val);
    return true;
}

bool acquire_ddc_fast_lease(uint64_t *tokenOut) {
    if (!tokenOut) return false;
    *tokenOut = 0u;
    if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
        return true;
    }
    for (uint32_t attempt = 0u; attempt < 10u; ++attempt) {
        if (__atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) != 0u ||
            !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
            return false;
        }
        if (rdna4displaytxn::begin_fast(false, tokenOut, 0u)) {
            return true;
        }
        if (attempt + 1u < 10u) IODelay(200);
    }
    return false;
}

struct DcI2cKernelCookie {
    IOLock  *lock = nullptr;
    uint8_t  ddcLine = 0u;
    uint64_t txnToken = 0u;
    bool     locked = false;
    bool     txnHeld = false;
};

void i2c_cb_lock(void *c) {
    auto *k = static_cast<DcI2cKernelCookie *>(c);
    if (!k) return;
    if (k->lock) IOLockLock(k->lock);
    k->locked = true;
    k->txnToken = 0u;
    k->txnHeld = acquire_ddc_fast_lease(&k->txnToken);
}

void i2c_cb_unlock(void *c) {
    auto *k = static_cast<DcI2cKernelCookie *>(c);
    if (!k) return;
    if (k->txnToken != 0u) {
        rdna4displaytxn::end(k->txnToken);
        k->txnToken = 0u;
    }
    k->txnHeld = false;
    k->locked = false;
    if (k->lock) IOLockUnlock(k->lock);
}

uint32_t i2c_cb_rd(void *, uint32_t baseIdx, uint32_t off) {
    return hw_rd_seg(baseIdx, off);
}

bool i2c_cb_wr2(void *c, uint32_t off, uint32_t val) {
    const auto *k = static_cast<const DcI2cKernelCookie *>(c);
    if (!k || !k->txnHeld) return false;
    return hw_wr_seg2(off, val, "ddc-i2c");
}

uint64_t common_cb_now_us(void *) {
    return now_ns() / 1000ULL;
}

void common_cb_delay_us(void *, uint32_t us) {
    if (us >= 1000u) IOSleep(us / 1000u);
    else if (us > 0u) IODelay(us);
}

void common_cb_sleep_ms(void *, uint32_t ms) {
    if (ms > 0u) IOSleep(ms);
}

bool i2c_cb_preempted(void *c) {
    const auto *k = static_cast<const DcI2cKernelCookie *>(c);
    if (!k || (k->locked && !k->txnHeld)) return true;
    if (k->ddcLine < rdna4ddcpad::kMaxDdcLines &&
        __atomic_load_n(&gI2cModesetActive[k->ddcLine], __ATOMIC_ACQUIRE) != 0u) {
        return true;
    }
    return __atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) != 0u ||
           !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE);
}

uint32_t pad_cb_rd_seg2(void *, uint32_t off) {
    return hw_rd_seg(2u, off);
}

bool pad_cb_wr_seg2(void *, uint32_t off, uint32_t val) {
    return hw_wr_seg2(off, val, "ddc-pad");
}

void ensure_hdmi_pad_i2c_mode(IOLock *i2cLock, uint8_t ddcLine) {
    if (ddcLine >= rdna4ddcpad::kMaxDdcLines || !i2cLock) return;
    rdna4ddcpad::DdcPadHw padHw {};
    padHw.rdSeg2 = &pad_cb_rd_seg2;
    padHw.wrSeg2 = &pad_cb_wr_seg2;
    padHw.sleepMs = &common_cb_sleep_ms;

    IOLockLock(i2cLock);
    bool isAux = false;
    if (rdna4ddcpad::is_ddc_pad_aux(padHw, ddcLine, &isAux) && isAux) {
        uint64_t tok = 0u;
        if (acquire_ddc_fast_lease(&tok)) {
            (void)rdna4ddcpad::set_ddc_pad_mode(padHw, ddcLine, true);
            if (tok != 0u) rdna4displaytxn::end(tok);
        }
    }
    IOLockUnlock(i2cLock);
}

struct DpAuxKernelCookie {
    IOLock  *lock = nullptr;
    uint8_t  auxInst = 0u;
    uint64_t txnToken = 0u;
    bool     locked = false;
    bool     txnHeld = false;
};

void aux_cb_lock(void *c) {
    auto *k = static_cast<DpAuxKernelCookie *>(c);
    if (!k) return;
    if (k->lock) IOLockLock(k->lock);
    k->locked = true;
    k->txnToken = 0u;
    k->txnHeld = acquire_ddc_fast_lease(&k->txnToken);
}

void aux_cb_unlock(void *c) {
    auto *k = static_cast<DpAuxKernelCookie *>(c);
    if (!k) return;
    if (k->txnToken != 0u) {
        rdna4displaytxn::end(k->txnToken);
        k->txnToken = 0u;
    }
    k->txnHeld = false;
    k->locked = false;
    if (k->lock) IOLockUnlock(k->lock);
}

uint32_t aux_cb_rd_seg2(void *, uint32_t off) {
    return hw_rd_seg(2u, off);
}

bool aux_cb_wr_seg2(void *c, uint32_t off, uint32_t val) {
    const auto *k = static_cast<const DpAuxKernelCookie *>(c);
    if (!k || !k->txnHeld) return false;
    // Restrict writes strictly to the allowlisted DP_AUX0..3 register window.
    if (off < rdna4ddc::kSeg2AuxBase0 ||
        off >= rdna4ddc::kSeg2AuxBase0 + rdna4ddc::kMaxAuxInsts * rdna4ddc::kSeg2AuxStride) {
        return false;
    }
    return hw_wr_seg2(off, val, "ddc-aux");
}

bool aux_cb_preempted(void *c) {
    const auto *k = static_cast<const DpAuxKernelCookie *>(c);
    if (!k || (k->locked && !k->txnHeld)) return true;
    if (__atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
        return true;
    }
    if (k->auxInst >= rdna4ddc::kMaxAuxInsts) return true;
    const bool modesetActive =
        __atomic_load_n(&gAuxModesetActive[k->auxInst], __ATOMIC_ACQUIRE) != 0u;
    const bool dpmsBlanked =
        __atomic_load_n(&gAuxDpmsBlanked[k->auxInst], __ATOMIC_ACQUIRE) != 0u;
    return rdna4ddc::aux_bus_gated(modesetActive, dpmsBlanked);
}

}  // namespace

void ddc_transport_init() {
    (void)ensure_lock(&gDcnI2cLock);
    for (uint32_t i = 0u; i < rdna4ddc::kMaxAuxInsts; ++i) {
        (void)ensure_lock(&gDcnAuxLock[i]);
    }
    // Every display attach comes through here. Only a restart after shutdown may clear the gates:
    // the other displays may be in a modeset or blanked, and their AUX must stay closed.
    if (__atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) == 0u) return;
    for (uint32_t i = 0u; i < rdna4ddc::kMaxAuxInsts; ++i) {
        __atomic_store_n(&gAuxModesetActive[i], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gAuxDpmsBlanked[i], 0u, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0u; i < rdna4ddcpad::kMaxDdcLines; ++i) {
        __atomic_store_n(&gI2cModesetActive[i], 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gTransportShuttingDown, 0u, __ATOMIC_RELEASE);
}

void ddc_transport_shutdown() {
    __atomic_store_n(&gTransportShuttingDown, 1u, __ATOMIC_RELEASE);
    for (uint32_t i = 0u; i < rdna4ddc::kMaxAuxInsts; ++i) {
        __atomic_store_n(&gAuxModesetActive[i], 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gAuxDpmsBlanked[i], 1u, __ATOMIC_RELEASE);
    }
    for (uint32_t i = 0u; i < rdna4ddcpad::kMaxDdcLines; ++i) {
        __atomic_store_n(&gI2cModesetActive[i], 1u, __ATOMIC_RELEASE);
    }
    // Keep allocated IOLocks intact across shutdown so any racing waiter cannot UAF.
}

void ddc_aux_set_modeset_active(uint8_t auxInst, bool active) {
    if (auxInst >= rdna4ddc::kMaxAuxInsts) return;
    if (active) {
        __atomic_fetch_add(&gAuxModesetActive[auxInst], 1u, __ATOMIC_ACQ_REL);
        return;
    }
    uint32_t cur = __atomic_load_n(&gAuxModesetActive[auxInst], __ATOMIC_ACQUIRE);
    while (cur > 0u) {
        if (__atomic_compare_exchange_n(&gAuxModesetActive[auxInst], &cur, cur - 1u,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
}

void ddc_aux_set_dpms_blanked(uint8_t auxInst, bool blanked) {
    if (auxInst >= rdna4ddc::kMaxAuxInsts) return;
    __atomic_store_n(&gAuxDpmsBlanked[auxInst], blanked ? 1u : 0u, __ATOMIC_RELEASE);
}

void ddc_i2c_set_modeset_active(uint8_t ddcLine, bool active) {
    if (ddcLine >= rdna4ddcpad::kMaxDdcLines) return;
    if (active) {
        __atomic_fetch_add(&gI2cModesetActive[ddcLine], 1u, __ATOMIC_ACQ_REL);
        return;
    }
    uint32_t cur = __atomic_load_n(&gI2cModesetActive[ddcLine], __ATOMIC_ACQUIRE);
    while (cur > 0u) {
        if (__atomic_compare_exchange_n(&gI2cModesetActive[ddcLine], &cur, cur - 1u,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
}

ScopedI2cBusLock::ScopedI2cBusLock() {
    IOLock *lock = ensure_lock(&gDcnI2cLock);
    if (!lock) return;
    IOLockLock(lock);
    lock_ = lock;
}

ScopedI2cBusLock::~ScopedI2cBusLock() {
    if (lock_) IOLockUnlock(static_cast<IOLock *>(lock_));
}

ScopedAuxExclusive::ScopedAuxExclusive(uint8_t auxInst)
    : lease_(rdna4peer::kLeaseLocalDisplay) {
    if (!lease_.ok || auxInst >= rdna4ddc::kMaxAuxInsts) return;
    IOLock *lock = ensure_lock(&gDcnAuxLock[auxInst]);
    if (!lock) return;
    IOLockLock(lock);
    lock_ = lock;
    held_ = true;
}

ScopedAuxExclusive::~ScopedAuxExclusive() {
    if (lock_) IOLockUnlock(static_cast<IOLock *>(lock_));
}

rdna4ddc::TransportResult ddc_execute_xfer(const DdcBusTarget &target,
                                           const rdna4ddc::TransportReq &req) {
    rdna4ddc::TransportResult res {};
    if (__atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
        res.status = rdna4ddc::XferStatus::kNotReady;
        return res;
    }

    if (target.isDp) {
        if (target.auxInst >= rdna4ddc::kMaxAuxInsts || target.hpdInst >= rdna4ddc::kMaxAuxInsts) {
            res.status = rdna4ddc::XferStatus::kBadArg;
            return res;
        }
        IOLock *auxLock = ensure_lock(&gDcnAuxLock[target.auxInst]);
        if (!auxLock) {
            res.status = rdna4ddc::XferStatus::kNotReady;
            return res;
        }
        DpAuxKernelCookie cookie { auxLock, target.auxInst };
        rdna4ddc::DpAuxHw hw {};
        hw.cookie = &cookie;
        hw.lock = &aux_cb_lock;
        hw.unlock = &aux_cb_unlock;
        hw.rdSeg2 = &aux_cb_rd_seg2;
        hw.wrSeg2 = &aux_cb_wr_seg2;
        hw.nowUs = &common_cb_now_us;
        hw.delayUs = &common_cb_delay_us;
        hw.sleepMs = &common_cb_sleep_ms;
        hw.isPreempted = &aux_cb_preempted;
        return rdna4ddc::dp_aux_execute(hw, target.auxInst, target.hpdInst, target.mstActive, req);
    }

    if (target.ddcLine >= rdna4ddc::kMaxDdcLines) {
        res.status = rdna4ddc::XferStatus::kBadArg;
        return res;
    }
    if (target.ddcLine < rdna4ddcpad::kMaxDdcLines &&
        __atomic_load_n(&gI2cModesetActive[target.ddcLine], __ATOMIC_ACQUIRE) != 0u) {
        res.status = rdna4ddc::XferStatus::kPreempted;
        return res;
    }
    IOLock *i2cLock = ensure_lock(&gDcnI2cLock);
    if (!i2cLock) {
        res.status = rdna4ddc::XferStatus::kNotReady;
        return res;
    }
    ensure_hdmi_pad_i2c_mode(i2cLock, target.ddcLine);

    DcI2cKernelCookie cookie { i2cLock, target.ddcLine };
    rdna4ddc::DcI2cHw hw {};
    hw.cookie = &cookie;
    hw.lock = &i2c_cb_lock;
    hw.unlock = &i2c_cb_unlock;
    hw.rd = &i2c_cb_rd;
    hw.wr2 = &i2c_cb_wr2;
    hw.nowUs = &common_cb_now_us;
    hw.delayUs = &common_cb_delay_us;
    hw.sleepMs = &common_cb_sleep_ms;
    hw.isPreempted = &i2c_cb_preempted;
    return rdna4ddc::dc_i2c_execute(hw, target.ddcLine, req);
}

rdna4ddc::XferStatus ddc_get_vcp(const DdcBusTarget &target, uint8_t vcp,
                                 rdna4ddc::VcpReply *outReply) {
    if (!outReply) return rdna4ddc::XferStatus::kBadArg;
    *outReply = rdna4ddc::VcpReply {};

    uint8_t tx[rdna4ddc::kGetVcpTxLen] {};
    uint8_t rx[rdna4ddc::kGetVcpReplyLen] {};
    rdna4ddc::encode_get_vcp(vcp, tx);

    rdna4ddc::TransportReq req {};
    req.sendType = rdna4ddc::kTxnSimple;
    req.replyType = rdna4ddc::kTxnDdcCiReply;
    req.sendAddress = rdna4ddc::kDdcAddrWrite8;
    req.replyAddress = rdna4ddc::kDdcAddrRead8;
    req.minReplyDelayMs = rdna4ddc::kGetVcpDelayMs;
    req.sendBuf = tx;
    req.sendBytes = sizeof(tx);
    req.replyBuf = rx;
    req.replyBytes = sizeof(rx);

    const rdna4ddc::TransportResult r = ddc_execute_xfer(target, req);
    if (r.status != rdna4ddc::XferStatus::kOk) return r.status;
    if (!rdna4ddc::decode_vcp_reply(rx, r.replyBytesDone, vcp, outReply)) {
        return (outReply->resultCode == 0x01u)
                   ? rdna4ddc::XferStatus::kVcpUnsupported
                   : rdna4ddc::XferStatus::kBadChecksum;
    }
    return rdna4ddc::XferStatus::kOk;
}

rdna4ddc::XferStatus ddc_set_vcp(const DdcBusTarget &target, uint8_t vcp, uint16_t value) {
    uint8_t tx[rdna4ddc::kSetVcpTxLen] {};
    rdna4ddc::encode_set_vcp(vcp, value, tx);

    rdna4ddc::TransportReq req {};
    req.sendType = rdna4ddc::kTxnSimple;
    req.replyType = rdna4ddc::kTxnNone;
    req.sendAddress = rdna4ddc::kDdcAddrWrite8;
    req.sendBuf = tx;
    req.sendBytes = sizeof(tx);

    return ddc_execute_xfer(target, req).status;
}

rdna4ddc::XferStatus ddc_save_settings(const DdcBusTarget &target) {
    uint8_t tx[rdna4ddc::kSaveTxLen] {};
    rdna4ddc::encode_save_settings(tx);

    rdna4ddc::TransportReq req {};
    req.sendType = rdna4ddc::kTxnSimple;
    req.replyType = rdna4ddc::kTxnNone;
    req.sendAddress = rdna4ddc::kDdcAddrWrite8;
    req.sendBuf = tx;
    req.sendBytes = sizeof(tx);

    return ddc_execute_xfer(target, req).status;
}

bool hdcp_dpcd_read(const DdcBusTarget &target, uint32_t dpcdAddr, uint8_t *buf, uint32_t len) {
    if (!target.isDp || !buf || len == 0u || dpcdAddr > 0xFFFFFu) return false;
    uint32_t off = 0u;
    while (off < len) {
        const uint32_t rem = len - off;
        const uint32_t chunk = (rem > rdna4ddc::kAuxMaxChunk) ? rdna4ddc::kAuxMaxChunk : rem;
        if (dpcdAddr + off + chunk > 0x100000u) return false;
        rdna4ddc::TransportReq req {};
        req.sendType      = rdna4ddc::kTxnNone;
        req.replyType     = rdna4ddc::kTxnDpNative;
        req.replyAddress  = dpcdAddr + off;
        req.replyBuf      = buf + off;
        req.replyBytes    = chunk;
        req.fromUserspace = false;
        const rdna4ddc::TransportResult r = ddc_execute_xfer(target, req);
        if (r.status != rdna4ddc::XferStatus::kOk || r.replyBytesDone != chunk) {
            return false;
        }
        off += chunk;
    }
    return true;
}

bool hdcp_dpcd_write(const DdcBusTarget &target, uint32_t dpcdAddr, const uint8_t *buf, uint32_t len) {
    if (!target.isDp || !buf || len == 0u || dpcdAddr > 0xFFFFFu) return false;
    uint32_t off = 0u;
    while (off < len) {
        const uint32_t rem = len - off;
        const uint32_t chunk = (rem > rdna4ddc::kAuxMaxChunk) ? rdna4ddc::kAuxMaxChunk : rem;
        if (dpcdAddr + off + chunk > 0x100000u) return false;
        rdna4ddc::TransportReq req {};
        req.sendType      = rdna4ddc::kTxnDpNative;
        req.replyType     = rdna4ddc::kTxnNone;
        req.sendAddress   = dpcdAddr + off;
        req.sendBuf       = buf + off;
        req.sendBytes     = chunk;
        req.fromUserspace = false;
        const rdna4ddc::TransportResult r = ddc_execute_xfer(target, req);
        if (r.status != rdna4ddc::XferStatus::kOk || r.sendBytesDone != chunk) {
            return false;
        }
        off += chunk;
    }
    return true;
}

bool hdcp_i2c_read(uint8_t ddcLine, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len) {
    if (!buf || len == 0u || ddcLine >= rdna4ddcpad::kMaxDdcLines) return false;
    if (__atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
        return false;
    }
    if (__atomic_load_n(&gI2cModesetActive[ddcLine], __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }

    garnet::dcn::hdcp_hw::HdcpI2cChunkPlan plan {};
    if (!garnet::dcn::hdcp_hw::plan_hdmi_i2c_chunks(offset, len, /*isWrite=*/false, plan)) {
        return false;
    }

    IOLock *i2cLock = ensure_lock(&gDcnI2cLock);
    if (!i2cLock) return false;
    ensure_hdmi_pad_i2c_mode(i2cLock, ddcLine);

    DcI2cKernelCookie cookie { i2cLock, ddcLine };
    rdna4ddc::DcI2cHw hw {};
    hw.cookie      = &cookie;
    hw.lock        = &i2c_cb_lock;
    hw.unlock      = &i2c_cb_unlock;
    hw.rd          = &i2c_cb_rd;
    hw.wr2         = &i2c_cb_wr2;
    hw.nowUs       = &common_cb_now_us;
    hw.delayUs     = &common_cb_delay_us;
    hw.sleepMs     = &common_cb_sleep_ms;
    hw.isPreempted = &i2c_cb_preempted;

    const uint8_t norm7 = rdna4ddc::normalize_i2c_addr7(addr7);
    const uint8_t wr8 = rdna4ddc::i2c_write_addr8(norm7);
    const uint8_t rd8 = rdna4ddc::i2c_read_addr8(norm7);

    bool ok = true;
    i2c_cb_lock(&cookie);
    if (i2c_cb_preempted(&cookie)) {
        ok = false;
    } else {
        for (uint32_t i = 0u; i < plan.count; ++i) {
            const auto &c = plan.chunks[i];
            const rdna4ddc::XferStatus st = rdna4ddc::detail::dc_i2c_run_burst_locked(
                hw, ddcLine, rdna4ddc::kStandardI2cSpeedKhz,
                /*hasWrite=*/c.hasSubAddr, wr8, /*hasSubAddr=*/c.hasSubAddr, c.subAddr,
                nullptr, 0u,
                /*hasRead=*/true, rd8, buf + c.bufOffset, c.len);
            if (st != rdna4ddc::XferStatus::kOk) {
                ok = false;
                break;
            }
        }
    }
    i2c_cb_unlock(&cookie);
    return ok;
}

bool hdcp_i2c_write(uint8_t ddcLine, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len) {
    if (!buf || len == 0u || ddcLine >= rdna4ddcpad::kMaxDdcLines) return false;
    if (__atomic_load_n(&gTransportShuttingDown, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
        return false;
    }
    if (__atomic_load_n(&gI2cModesetActive[ddcLine], __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }

    garnet::dcn::hdcp_hw::HdcpI2cChunkPlan plan {};
    if (!garnet::dcn::hdcp_hw::plan_hdmi_i2c_chunks(offset, len, /*isWrite=*/true, plan)) {
        return false;
    }

    IOLock *i2cLock = ensure_lock(&gDcnI2cLock);
    if (!i2cLock) return false;
    ensure_hdmi_pad_i2c_mode(i2cLock, ddcLine);

    DcI2cKernelCookie cookie { i2cLock, ddcLine };
    rdna4ddc::DcI2cHw hw {};
    hw.cookie      = &cookie;
    hw.lock        = &i2c_cb_lock;
    hw.unlock      = &i2c_cb_unlock;
    hw.rd          = &i2c_cb_rd;
    hw.wr2         = &i2c_cb_wr2;
    hw.nowUs       = &common_cb_now_us;
    hw.delayUs     = &common_cb_delay_us;
    hw.sleepMs     = &common_cb_sleep_ms;
    hw.isPreempted = &i2c_cb_preempted;

    const uint8_t norm7 = rdna4ddc::normalize_i2c_addr7(addr7);
    const uint8_t wr8 = rdna4ddc::i2c_write_addr8(norm7);

    bool ok = true;
    i2c_cb_lock(&cookie);
    if (i2c_cb_preempted(&cookie)) {
        ok = false;
    } else {
        for (uint32_t i = 0u; i < plan.count; ++i) {
            const auto &c = plan.chunks[i];
            const rdna4ddc::XferStatus st = rdna4ddc::detail::dc_i2c_run_burst_locked(
                hw, ddcLine, rdna4ddc::kStandardI2cSpeedKhz,
                /*hasWrite=*/true, wr8, /*hasSubAddr=*/c.hasSubAddr, c.subAddr,
                buf + c.bufOffset, c.len,
                /*hasRead=*/false, 0u, nullptr, 0u);
            if (st != rdna4ddc::XferStatus::kOk) {
                ok = false;
                break;
            }
        }
    }
    i2c_cb_unlock(&cookie);
    return ok;
}

}  // namespace rdna4dcn
