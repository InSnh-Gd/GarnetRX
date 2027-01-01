// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn_hdmi_modeset.h"
#include "dcn_internal.hpp"
#include "dcn41_i2c_aux_xfer.hpp"
#include "amd/amdgpu_smu.h"

namespace rdna4dcn {
namespace {

volatile uint32_t gFrlOptInLatch = rdna4hdmi::kLatchUnset;
volatile uint32_t gHdmiY420Latch = rdna4hdmi::kLatchUnset;
volatile uint32_t gHdmiAllmLatch = rdna4hdmi::kLatchUnset;
volatile uint32_t gHdmiDscForceLatch = 0xFFFFFFFFu;

struct HdmiLeaseHolder {
    uint64_t token { 0ull };
    uint64_t acquiredNs { 0ull };

    bool ensure() {
        if (token != 0ull) return true;
        if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalDisplay, 0ull)) return true;
        for (uint32_t retry = 0u; retry < 80u; ++retry) {
            uint64_t tok = 0ull;
            if (rdna4displaytxn::begin(rdna4peer::kLeaseLocalDisplay, 0ull, &tok)) {
                token = tok;
                acquiredNs = now_ns();
                return true;
            }
            IOSleep(1);
        }
        return false;
    }

    void release() {
        if (token != 0ull) {
            rdna4displaytxn::end(token);
            token = 0ull;
            acquiredNs = 0ull;
        }
    }

    void releaseIfHeldLongerThan(uint64_t maxHoldNs) {
        if (token == 0ull || acquiredNs == 0ull) return;
        const uint64_t curNs = now_ns();
        if (curNs >= acquiredNs && (curNs - acquiredNs) >= maxHoldNs) {
            release();
        }
    }

    ~HdmiLeaseHolder() { release(); }
    HdmiLeaseHolder() = default;
    HdmiLeaseHolder(const HdmiLeaseHolder &) = delete;
    HdmiLeaseHolder &operator=(const HdmiLeaseHolder &) = delete;
};

struct ScopedHdmiLeaseRelease {
    HdmiLeaseHolder *lease { nullptr };
    explicit ScopedHdmiLeaseRelease(HdmiLeaseHolder *l) : lease(l) {}
    ~ScopedHdmiLeaseRelease() {
        if (lease) lease->release();
    }
    ScopedHdmiLeaseRelease(const ScopedHdmiLeaseRelease &) = delete;
    ScopedHdmiLeaseRelease &operator=(const ScopedHdmiLeaseRelease &) = delete;
};

struct HdmiAuditTag {
    const char *label;
    GarnetDriver *drv { nullptr };
    HdmiLeaseHolder *lease { nullptr };
    uint32_t maxDispClkKhz { 0u };
    uint32_t maxDppClkKhz { 0u };
    uint32_t otg { 0xFFFFFFFFu };
    uint32_t link { 0xFFFFFFFFu };
    uint32_t hpd { 0xFFFFFFFFu };
    uint32_t lastScdcStatus { 0u };
    uint32_t lastScdcArb { 0u };
    uint32_t lastScdcSwStatus { 0u };
};

struct ScopedHdmiDdcModesetGuard {
    uint8_t ddcLine { 0xFFu };
    explicit ScopedHdmiDdcModesetGuard(uint32_t line) {
        if (line < rdna4ddcpad::kMaxDdcLines) {
            ddcLine = static_cast<uint8_t>(line);
            ddc_i2c_set_modeset_active(ddcLine, true);
        }
    }
    ~ScopedHdmiDdcModesetGuard() {
        if (ddcLine < rdna4ddcpad::kMaxDdcLines) {
            ddc_i2c_set_modeset_active(ddcLine, false);
        }
    }
    ScopedHdmiDdcModesetGuard(const ScopedHdmiDdcModesetGuard &) = delete;
    ScopedHdmiDdcModesetGuard &operator=(const ScopedHdmiDdcModesetGuard &) = delete;
};

static inline bool dcn_hw_ready() {
    return __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && gDcn.dev != nullptr;
}

static inline bool is_odm_pwr_hazard(uint32_t segIdx, uint32_t regOff) {
    return segIdx == 2u && regOff == rdna4hdmi::kSeg2OdmMemPwrCtrl2Hazard;
}

static inline bool hdmi_reg_needs_rmw_lease(uint32_t segIdx, uint32_t regOff) {
    return segIdx == 1u ||
           (segIdx == 2u && (regOff == rdna4hdmiauto::kSeg2DccgGateDisable3 ||
                             regOff == rdna4modeset::kSeg2DcIpReqCntl));
}

uint32_t hdmi_read_register(void *opaque, uint32_t segIdx, uint32_t regOff) {
    if (!dcn_hw_ready() || segIdx >= DCN41_NUM_SEGS || is_odm_pwr_hazard(segIdx, regOff)) {
        return 0xFFFFFFFFu;
    }
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    if (audit && audit->lease && hdmi_reg_needs_rmw_lease(segIdx, regOff)) {
        if (!audit->lease->ensure()) {
            return 0xFFFFFFFFu;
        }
    }
    const uint32_t absDword = dcn41_abs_rd(&gDcn.d, regOff, segIdx);
    if (absDword == DCN41_BAD_OFFSET) {
        return 0xFFFFFFFFu;
    }
    return dcn_rreg(&gDcn, absDword);
}

bool hdmi_write_register(void *opaque, uint32_t segIdx, uint32_t regOff, uint32_t regVal) {
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    if (!dcn_hw_ready() || segIdx >= DCN41_NUM_SEGS || is_odm_pwr_hazard(segIdx, regOff)) {
        return false;
    }
    if (audit && audit->lease && !audit->lease->ensure()) {
        return false;
    }
    if (!dcn_display_txn_ok("hdmi modeset register write")) {
        return false;
    }
    // dcn41_abs() is restricted to seg2; resolve seg1/2/3 via dcn41_abs_rd() then enforce dcn41_allow_write().
    const uint32_t absDword = dcn41_abs_rd(&gDcn.d, regOff, segIdx);
    if (absDword == DCN41_BAD_OFFSET) {
        return false;
    }
    const char *tagStr = (audit && audit->label) ? audit->label : "hdmi-modeset";
    if (!dcn41_allow_write(&gDcn.allow, absDword, regVal, tagStr)) {
        RDNA4LOG("hdmi-modeset: blocked write seg%u+%#x (abs %#010x) = %#010x",
                 segIdx, regOff, absDword, regVal);
        return false;
    }
    amdgpu::WREG32(*gDcn.dev, absDword, regVal);
    return true;
}

uint64_t hdmi_clock_us(void *) {
    return now_ns() / 1000ULL;
}

void hdmi_spin_us(void *opaque, uint32_t microsecs) {
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    if (microsecs >= 1000u) {
        // Release exclusive display lease across >=1 ms waits (verifyFrames, polls) so
        // IH VBL/HPD ACKs and primary scanout flips are never stalled.
        if (audit && audit->lease) {
            audit->lease->release();
        }
        IOSleep(microsecs / 1000u);
    } else if (audit && audit->lease) {
        // Also yield the exclusive lease if repeated sub-ms register polls have held
        // it for >= 1 ms so VBL/VUPDATE ACKs do not latch and starve.
        audit->lease->releaseIfHeldLongerThan(1000000ULL);
    }
    const uint32_t rem = microsecs % 1000u;
    if (rem > 0u) {
        dcn_udelay(nullptr, rem);
    }
}

bool hdmi_send_dmub(void *opaque, const uint32_t cmdWords[16]) {
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    if (audit && audit->lease && !audit->lease->ensure()) {
        return false;
    }
    ScopedHdmiLeaseRelease releaseOnExit(audit ? audit->lease : nullptr);
    return dmubSubmitRaw(audit ? audit->drv : nullptr, cmdWords);
}

bool hdmi_raise_clocks(void *opaque, uint32_t dispClkKhz, uint32_t dppClkKhz) {
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    // Drop exclusive display lease before taking SmuSeq inside smu_dal_set_display_clocks.
    if (audit && audit->lease) {
        audit->lease->release();
    }
    auto *dev = (audit && audit->drv) ? audit->drv->deviceContext() : nullptr;
    if (!dev || !dev->rmmio || !dev->smuOnline) {
        return true;
    }

    const uint32_t otgIdx = audit ? audit->otg : 0xFFFFFFFFu;
    // Skip SMU RPC only when our last SMU-requested hard-min already covers need
    // (never live DFS, which can sit transiently above a lowered hard-min).
    if (amdgpu::smu_dal_requested_clocks_satisfy(dispClkKhz, dppClkKhz)) {
        amdgpu::smu_dal_record_pipe_display_clocks(otgIdx, dispClkKhz, dppClkKhz);
        return true;
    }

    // Validate requested target against DPM ceiling (not un-clamped live DFS quantization).
    if (audit->maxDispClkKhz > 0u && dispClkKhz > audit->maxDispClkKhz) {
        return false;
    }
    if (audit->maxDppClkKhz > 0u && dppClkKhz > audit->maxDppClkKhz) {
        return false;
    }

    // Never undercut an active or unrecorded boot clock floor during a raise; clamp to DPM ceilings.
    uint32_t reqDisp = dispClkKhz;
    uint32_t reqDpp  = dppClkKhz;
    uint32_t prevReqDisp = 0u, prevReqDpp = 0u;
    if (amdgpu::smu_dal_requested_display_clocks(&prevReqDisp, &prevReqDpp)) {
        if (prevReqDisp > reqDisp) reqDisp = prevReqDisp;
        if (prevReqDpp > reqDpp)   reqDpp  = prevReqDpp;
    } else {
        const uint32_t pllReq = amdgpu::RREG32(*dev, rdna4dal::kRegPllReq);
        const uint32_t dfs0 = amdgpu::RREG32(*dev, rdna4dal::kRegDfs0);
        const uint32_t dfs1 = amdgpu::RREG32(*dev, rdna4dal::kRegDfs1);
        const uint32_t dent = readSeg(1u, rdna4dal::kDmuDentistOff);
        const rdna4dal::Decoded live = rdna4dal::decode_clocks(pllReq, dfs0, dfs1, dent);
        if (live.ok && live.dispKhz > reqDisp) reqDisp = live.dispKhz;
        if (live.ok && live.dppKhz > reqDpp)   reqDpp  = live.dppKhz;
    }
    if (audit->maxDispClkKhz > 0u && reqDisp > audit->maxDispClkKhz) {
        reqDisp = audit->maxDispClkKhz;
    }
    if (audit->maxDppClkKhz > 0u && reqDpp > audit->maxDppClkKhz) {
        reqDpp = audit->maxDppClkKhz;
    }
    if (reqDisp > dispClkKhz || reqDpp > dppClkKhz) {
        const kern_return_t rc = amdgpu::smu_dal_set_display_clocks(
            *dev, reqDisp, reqDpp, audit->maxDispClkKhz, audit->maxDppClkKhz);
        if (rc == kIOReturnSuccess) {
            amdgpu::smu_dal_record_pipe_display_clocks(otgIdx, dispClkKhz, dppClkKhz);
            return true;
        }
        return false;
    }
    return amdgpu::smu_dal_set_pipe_display_clocks(
               *dev, otgIdx, dispClkKhz, dppClkKhz, audit->maxDispClkKhz, audit->maxDppClkKhz) == kIOReturnSuccess;
}

struct ScdcI2cBus {
    bool blocked { false };

    uint32_t rd(uint32_t segIdx, uint32_t regOff) {
        const uint32_t absDword = dcn41_abs_rd(&gDcn.d, regOff, segIdx);
        return (absDword == DCN41_BAD_OFFSET) ? 0xFFFFFFFFu : dcn_rreg(&gDcn, absDword);
    }

    void wr2(uint32_t regOff, uint32_t regVal) {
        if (!dcn_display_txn_ok("hdmi scdc i2c write")) {
            blocked = true;
            return;
        }
        const uint32_t absDword = dcn41_abs(&gDcn.d, regOff, 2u);
        if (absDword == DCN41_BAD_OFFSET || !dcn41_allow_write(&gDcn.allow, absDword, regVal, "hdmi-scdc")) {
            blocked = true;
            return;
        }
        amdgpu::WREG32(*gDcn.dev, absDword, regVal);
    }

    bool refused() const { return blocked; }
    void delay_us(uint32_t microsecs) { dcn_udelay(nullptr, microsecs); }
};

void hdmi_scdc_last_err(void *opaque, uint32_t *statusOut, uint32_t *arbOut, uint32_t *swOut) {
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    if (statusOut) *statusOut = audit ? audit->lastScdcStatus : 0u;
    if (arbOut) *arbOut = audit ? audit->lastScdcArb : 0u;
    if (swOut) *swOut = audit ? audit->lastScdcSwStatus : 0u;
}

bool hdmi_i2c_read_slave_bytes(void *opaque, uint32_t lineIdx, uint8_t slaveAddr7,
                               uint8_t offsetByte, uint8_t *dstBuf, uint32_t byteLen) {
    auto *audit = static_cast<HdmiAuditTag *>(opaque);
    if (!dstBuf || byteLen == 0u || byteLen > RDNA4DR_EDID_BLOCK ||
        slaveAddr7 == 0u || slaveAddr7 > 0x7Fu) {
        if (audit) {
            audit->lastScdcStatus = RDNA4DR_BAD_ARG;
            audit->lastScdcArb = 0u;
            audit->lastScdcSwStatus = 0u;
        }
        return false;
    }
    // Enforce strict gDcnI2cLock -> display-lease order (matching ddc_execute_xfer).
    if (audit && audit->lease) {
        audit->lease->release();
    }
    ScopedI2cBusLock i2cLock;
    if (audit && audit->lease && !audit->lease->ensure()) {
        audit->lastScdcStatus = RDNA4DR_BUSY;
        audit->lastScdcArb = 0u;
        audit->lastScdcSwStatus = 0u;
        return false;
    }
    ScopedHdmiLeaseRelease releaseOnExit(audit ? audit->lease : nullptr);
    ScdcI2cBus bus {};
    const rdna4dr::DdcResult res = rdna4dr::i2c_reg_read_any_line(bus, lineIdx, slaveAddr7, offsetByte, byteLen);
    if (audit) {
        audit->lastScdcStatus = res.status;
        audit->lastScdcArb = res.arb;
        audit->lastScdcSwStatus = res.swStatus;
    }
    if (res.status != RDNA4DR_OK) {
        return false;
    }
    for (uint32_t idx = 0u; idx < byteLen; ++idx) {
        dstBuf[idx] = res.data[idx];
    }
    return true;
}

bool hdmi_scdc_read_bytes(void *opaque, uint32_t lineIdx, uint8_t offsetByte, uint8_t *dstBuf, uint32_t byteLen) {
    if (byteLen > RDNA4DR_SCDC_LEN_MAX) {
        auto *audit = static_cast<HdmiAuditTag *>(opaque);
        if (audit) {
            audit->lastScdcStatus = RDNA4DR_BAD_ARG;
            audit->lastScdcArb = 0u;
            audit->lastScdcSwStatus = 0u;
        }
        return false;
    }
    return hdmi_i2c_read_slave_bytes(opaque, lineIdx, static_cast<uint8_t>(RDNA4DR_SCDC_ADDR_W >> 1), offsetByte, dstBuf, byteLen);
}

static uint32_t scdc_wake_and_arbitrate(ScdcI2cBus &bus, uint32_t setupReg, uint32_t *arbOut) {
    uint32_t arb = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
    if (arbOut) *arbOut = arb;
    uint32_t entryRc = rdna4dr_arb_entry(arb);
    if (entryRc != 0u) {
        return entryRc;
    }

    bus.wr2(RDNA4DR_I2C_CONTROL, 0u);
    const uint32_t pwrCtrl = bus.rd(2u, RDNA4DR_DIO_MEM_PWR_CTRL);
    if (pwrCtrl != 0xFFFFFFFFu && (pwrCtrl & 1u) != 0u) {
        bus.wr2(RDNA4DR_DIO_MEM_PWR_CTRL, pwrCtrl & ~1u);
        for (int tries = 0; tries < 10; ++tries) {
            const uint32_t pwrSt = bus.rd(2u, RDNA4DR_DIO_MEM_PWR_STATUS);
            if (pwrSt == 0xFFFFFFFFu || (pwrSt & 1u) == 0u) {
                break;
            }
            bus.delay_us(1u);
        }
    }
    bus.wr2(setupReg, bus.rd(2u, setupReg) | RDNA4DR_SETUP_CLK_EN);
    if (bus.refused()) {
        if (arbOut) *arbOut = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
        return RDNA4DR_WRITE_REFUSED;
    }

    const uint32_t arbBefore = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
    if (arbOut) *arbOut = arbBefore;
    entryRc = rdna4dr_arb_entry(arbBefore);
    if (entryRc != 0u) {
        return entryRc;
    }
    bus.wr2(RDNA4DR_I2C_ARBITRATION, arbBefore | RDNA4DR_ARB_SW_USE_REQ);
    arb = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
    if (arbOut) *arbOut = arb;
    if (!rdna4dr_arb_granted(arb)) {
        const uint32_t curArb = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
        bus.wr2(RDNA4DR_I2C_ARBITRATION, curArb | RDNA4DR_ARB_SW_DONE_USING);
        return bus.refused() ? RDNA4DR_WRITE_REFUSED : RDNA4DR_NOT_GRANTED;
    }
    return RDNA4DR_OK;
}

static void scdc_program_speed(ScdcI2cBus &bus, uint32_t speedReg) {
    const uint32_t divReg = bus.rd(1u, RDNA4DR_MICROSECOND_TIME_BASE_DIV);
    const uint32_t xtalMhz = divReg & 0x7Fu;
    if (divReg == 0xFFFFFFFFu || xtalMhz == 0u) {
        return;
    }
    uint32_t refDiv = (divReg >> 8) & 0x7Fu;
    if (refDiv == 0u) {
        refDiv = 2u;
    }
    const uint32_t prescale = (xtalMhz * 1000u / refDiv) / 100u;
    bus.wr2(speedReg, (prescale << 16) | (2u << 8) | 2u);
}

bool hdmi_i2c_write_slave_bytes(void *opaque, uint32_t lineIdx, uint8_t slaveAddr7,
                                uint8_t offsetByte, const uint8_t *srcBuf, uint32_t byteLen) {
    auto *audit = static_cast<HdmiAuditTag *>(opaque);
    if (!srcBuf || byteLen == 0u || byteLen > 4u || slaveAddr7 == 0u || slaveAddr7 > 0x7Fu ||
        !rdna4dr_eddc_line_ok(lineIdx) || !dcn_hw_ready()) {
        if (audit) {
            audit->lastScdcStatus = dcn_hw_ready() ? RDNA4DR_BAD_ARG : RDNA4DR_NO_DEVICE;
            audit->lastScdcArb = 0u;
            audit->lastScdcSwStatus = 0u;
        }
        return false;
    }
    // Enforce strict gDcnI2cLock -> display-lease order (matching ddc_execute_xfer).
    if (audit && audit->lease) {
        audit->lease->release();
    }
    ScopedI2cBusLock i2cLock;
    if (audit && audit->lease && !audit->lease->ensure()) {
        audit->lastScdcStatus = RDNA4DR_BUSY;
        audit->lastScdcArb = 0u;
        audit->lastScdcSwStatus = 0u;
        return false;
    }
    ScopedHdmiLeaseRelease releaseOnExit(audit ? audit->lease : nullptr);

    ScdcI2cBus bus {};
    const uint32_t setupReg = RDNA4DR_I2C_DDC1_SETUP + 2u * lineIdx;
    const uint32_t speedReg = RDNA4DR_I2C_DDC1_SPEED + 2u * lineIdx;
    uint32_t arbSnap = 0u;
    uint32_t swSnap = 0u;
    const uint32_t arbRc = scdc_wake_and_arbitrate(bus, setupReg, &arbSnap);
    if (arbRc != RDNA4DR_OK) {
        if (audit) {
            audit->lastScdcStatus = arbRc;
            audit->lastScdcArb = arbSnap;
            audit->lastScdcSwStatus = 0u;
        }
        return false;
    }

    uint32_t xferRc = RDNA4DR_TIMEOUT;
    do {
        const uint32_t ddcSelBits = lineIdx << RDNA4DR_CTL_DDC_SELECT_SHIFT;
        bus.wr2(setupReg, RDNA4DR_SETUP_VALUE);
        bus.wr2(RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SW_STATUS_RESET | ddcSelBits);

        const uint32_t curArb = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
        bus.wr2(RDNA4DR_I2C_ARBITRATION, (curArb | RDNA4DR_ARB_SW_USE_REQ) & ~RDNA4DR_ARB_NO_QUEUED_SW_GO);
        scdc_program_speed(bus, speedReg);

        // Single write transaction to 7-bit I2C slave (wire write byte = slaveAddr7 << 1).
        const uint32_t wireWriteAddr = static_cast<uint32_t>(slaveAddr7) << 1u;
        const uint32_t payloadCount = byteLen + 1u;
        const uint32_t txnDesc = RDNA4DR_TXN_STOP_ON_NACK | RDNA4DR_TXN_START | RDNA4DR_TXN_STOP |
                                 ((payloadCount & 0xFFu) << RDNA4DR_TXN_COUNT_SHIFT);
        bus.wr2(RDNA4DR_I2C_TRANSACTION0, txnDesc);
        bus.wr2(RDNA4DR_I2C_DATA, RDNA4DR_DATA_INDEX_WRITE | (wireWriteAddr << RDNA4DR_DATA_SHIFT));
        bus.wr2(RDNA4DR_I2C_DATA, static_cast<uint32_t>(offsetByte) << RDNA4DR_DATA_SHIFT);
        for (uint32_t idx = 0u; idx < byteLen; ++idx) {
            bus.wr2(RDNA4DR_I2C_DATA, static_cast<uint32_t>(srcBuf[idx]) << RDNA4DR_DATA_SHIFT);
        }
        if (bus.refused()) {
            xferRc = RDNA4DR_WRITE_REFUSED;
            break;
        }

        bus.wr2(RDNA4DR_I2C_CONTROL, ddcSelBits);
        bus.wr2(RDNA4DR_I2C_CONTROL, ddcSelBits | RDNA4DR_CTL_GO);
        if (bus.refused()) {
            xferRc = RDNA4DR_WRITE_REFUSED;
            break;
        }

        for (uint32_t step = 0u; step < RDNA4DR_DDC_POLL_PER_TXN; ++step) {
            swSnap = bus.rd(2u, RDNA4DR_I2C_SW_STATUS);
            const int verdict = rdna4dr_sw_status_verdict(swSnap);
            if (verdict == 0) {
                xferRc = RDNA4DR_OK;
                break;
            }
            if (verdict > 0) {
                xferRc = static_cast<uint32_t>(verdict);
                break;
            }
            bus.delay_us(RDNA4DR_DDC_POLL_STEP_US);
        }
        arbSnap = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
    } while (false);

    bus.wr2(RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SOFT_RESET | RDNA4DR_CTL_SW_STATUS_RESET);
    bus.wr2(setupReg, 0u);
    bus.wr2(RDNA4DR_I2C_ARBITRATION, bus.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
    // Confirm DC_I2C_ARBITRATION settles to idle before releasing gDcnI2cLock so back-to-back
    // I2C operations never observe a transient SW_BUSY immediately after SW_DONE_USING.
    for (uint32_t settle = 0u; settle < 50u; ++settle) {
        const uint32_t arbAfter = bus.rd(2u, RDNA4DR_I2C_ARBITRATION);
        if (arbAfter == 0xFFFFFFFFu || rdna4dr_arb_entry(arbAfter) == 0u) break;
        bus.delay_us(10u);
    }
    const uint32_t finalStatus = (xferRc == RDNA4DR_OK && bus.refused()) ? RDNA4DR_WRITE_REFUSED : xferRc;
    if (audit) {
        audit->lastScdcStatus = finalStatus;
        audit->lastScdcArb = arbSnap;
        audit->lastScdcSwStatus = swSnap;
    }
    return finalStatus == RDNA4DR_OK;
}

bool hdmi_scdc_write_bytes(void *opaque, uint32_t lineIdx, uint8_t offsetByte, const uint8_t *srcBuf, uint32_t byteLen) {
    return hdmi_i2c_write_slave_bytes(opaque, lineIdx, static_cast<uint8_t>(RDNA4DR_SCDC_ADDR_W >> 1), offsetByte, srcBuf, byteLen);
}

bool hdmi_frl_phy_op(void *opaque, uint32_t action, uint8_t rateCode, uint8_t ffeLevel,
                     const uint8_t laneLtp[4]) {
    const auto *audit = static_cast<const HdmiAuditTag *>(opaque);
    if (!audit || !dcn_hw_ready() || audit->link >= 4u || audit->hpd >= 4u) {
        return false;
    }
    ScopedHdmiLeaseRelease releaseOnExit(audit->lease);
    struct dcn41_hdmi_frl_io frlIo {
        opaque, hdmi_read_register, hdmi_write_register, hdmi_spin_us
    };

    if (action == 0u) {
        (void)dcn41_hpo_hdmi_link_disable(&frlIo);
        (void)dcn41_hpo_hdmi_disable_char_clocks(&frlIo, audit->link);
        rdna4dpms::DmubCmd xmitOff {};
        if (!rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                &xmitOff, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                /*action=*/0u, 0u, 0u)) {
            return false;
        }
        return hdmi_send_dmub(opaque, xmitOff.dw);
    }

    if (action == 1u) {
        rdna4dpms::DmubCmd xmitOn {};
        if (!rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                &xmitOn, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                /*action=*/1u, rateCode, ffeLevel) ||
            !hdmi_send_dmub(opaque, xmitOn.dw)) {
            RDNA4LOG("hdmi-frl: PHY%u DMUB xmit enable failed (rate=%u ffe=%u)",
                     audit->link, static_cast<unsigned>(rateCode), static_cast<unsigned>(ffeLevel));
            return false;
        }
        if (ffeLevel > 0u) {
            rdna4dpms::DmubCmd ffeCmd {};
            if (!rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                    &ffeCmd, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                    /*action=*/2u, rateCode, ffeLevel) ||
                !hdmi_send_dmub(opaque, ffeCmd.dw)) {
                RDNA4LOG("hdmi-frl: PHY%u DMUB FFE drive set failed (rate=%u ffe=%u)",
                         audit->link, static_cast<unsigned>(rateCode), static_cast<unsigned>(ffeLevel));
                rdna4dpms::DmubCmd xmitOff {};
                if (rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                        &xmitOff, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                        /*action=*/0u, 0u, 0u)) {
                    (void)hdmi_send_dmub(opaque, xmitOff.dw);
                }
                return false;
            }
        }
        // Mux HDMICHARCLK0 / PHY{phy}SYMCLK to PHYD18CLK ONLY after DMUB enabled the FRL PHY.
        const int clkRc = dcn41_hpo_hdmi_enable_char_clocks(&frlIo, audit->link);
        if (clkRc != DCN41_FRL_OK) {
            RDNA4LOG("hdmi-frl: PHY%u char clock mux failed (rate=%u rc=%d)",
                     audit->link, static_cast<unsigned>(rateCode), clkRc);
            (void)dcn41_hpo_hdmi_disable_char_clocks(&frlIo, audit->link);
            rdna4dpms::DmubCmd xmitOff {};
            if (rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                    &xmitOff, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                    /*action=*/0u, 0u, 0u)) {
                (void)hdmi_send_dmub(opaque, xmitOff.dw);
            }
            return false;
        }
        const int rc = dcn41_hpo_hdmi_link_enable(&frlIo, rateCode, /*training_mode=*/true);
        if (rc != DCN41_FRL_OK) {
            RDNA4LOG("hdmi-frl: PHY%u HPO link enable failed (rate=%u rc=%d)",
                     audit->link, static_cast<unsigned>(rateCode), rc);
            (void)dcn41_hpo_hdmi_link_disable(&frlIo);
            (void)dcn41_hpo_hdmi_disable_char_clocks(&frlIo, audit->link);
            rdna4dpms::DmubCmd xmitOff {};
            if (rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                    &xmitOff, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                    /*action=*/0u, 0u, 0u)) {
                (void)hdmi_send_dmub(opaque, xmitOff.dw);
            }
            return false;
        }
        return true;
    }

    if (action == 2u) {
        return dcn41_hpo_hdmi_link_set_training(&frlIo, rateCode, /*training_enable=*/true, laneLtp) == DCN41_FRL_OK;
    }

    if (action == 3u) {
        return dcn41_hpo_hdmi_link_set_training(&frlIo, rateCode, /*training_enable=*/false, nullptr) == DCN41_FRL_OK;
    }

    if (action == 4u) {
        rdna4dpms::DmubCmd ffeCmd {};
        if (!rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(
                &ffeCmd, static_cast<uint8_t>(audit->link), static_cast<uint8_t>(audit->hpd),
                /*action=*/2u, rateCode, ffeLevel) ||
            !hdmi_send_dmub(opaque, ffeCmd.dw)) {
            RDNA4LOG("hdmi-frl: PHY%u DMUB FFE update failed (rate=%u ffe=%u)",
                     audit->link, static_cast<unsigned>(rateCode), static_cast<unsigned>(ffeLevel));
            return false;
        }
        return true;
    }

    return false;
}

} // namespace

bool hdmiFrlLatchedOn() {
    uint32_t state = __atomic_load_n(&gFrlOptInLatch, __ATOMIC_ACQUIRE);
    if (state == rdna4hdmi::kLatchUnset) {
        uint32_t argVal = 1u;
        const bool hasArg = PE_parse_boot_argn("garnet-hdmi-frl", &argVal, sizeof(argVal));
        uint32_t expected = rdna4hdmi::kLatchUnset;
        __atomic_compare_exchange_n(&gFrlOptInLatch,
                                    &expected,
                                    rdna4hdmi::hdmi_frl_latch_value(hasArg, argVal),
                                    false,
                                    __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&gFrlOptInLatch, __ATOMIC_ACQUIRE);
        if (!rdna4hdmi::hdmi_frl_latch_is_on(state)) {
            RDNA4LOG("hdmi-modeset: garnet-hdmi-frl=0 disabled HDMI 2.1 FRL for this boot");
        }
    }
    return rdna4hdmi::hdmi_frl_latch_is_on(state);
}

bool hdmiY420LatchedOn() {
    uint32_t state = __atomic_load_n(&gHdmiY420Latch, __ATOMIC_ACQUIRE);
    if (state == rdna4hdmi::kLatchUnset) {
        uint32_t argVal = 1u;
        const bool hasArg = PE_parse_boot_argn("garnet-hdmi-y420", &argVal, sizeof(argVal));
        uint32_t expected = rdna4hdmi::kLatchUnset;
        __atomic_compare_exchange_n(&gHdmiY420Latch,
                                    &expected,
                                    rdna4hdmi::hdmi_y420_latch_value(hasArg, argVal),
                                    false,
                                    __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&gHdmiY420Latch, __ATOMIC_ACQUIRE);
        if (!rdna4hdmi::hdmi_y420_latch_is_on(state)) {
            RDNA4LOG("hdmi-modeset: garnet-hdmi-y420=0 disabled HDMI TMDS YCbCr 4:2:0 for this boot");
        }
    }
    return rdna4hdmi::hdmi_y420_latch_is_on(state);
}

bool hdmiAllmEnabled() {
    uint32_t state = __atomic_load_n(&gHdmiAllmLatch, __ATOMIC_ACQUIRE);
    if (state == rdna4hdmi::kLatchUnset) {
        uint32_t argVal = 1u;
        const bool hasArg = PE_parse_boot_argn("garnet-hdmi-allm", &argVal, sizeof(argVal));
        const uint32_t resolved = (!hasArg || argVal != 0u) ? rdna4hdmi::kLatchOn : rdna4hdmi::kLatchOff;
        uint32_t expected = rdna4hdmi::kLatchUnset;
        __atomic_compare_exchange_n(&gHdmiAllmLatch,
                                    &expected,
                                    resolved,
                                    false,
                                    __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&gHdmiAllmLatch, __ATOMIC_ACQUIRE);
        if (state != rdna4hdmi::kLatchOn) {
            RDNA4LOG("hdmi-modeset: garnet-hdmi-allm=0 disabled HDMI 2.1 HF-VSIF ALLM for this boot");
        }
    }
    return state == rdna4hdmi::kLatchOn;
}

bool hdmiFrlPhyReady() {
    return true;
}

uint16_t hdmiDscForcedBppX16() {
    uint32_t state = __atomic_load_n(&gHdmiDscForceLatch, __ATOMIC_ACQUIRE);
    if (state == 0xFFFFFFFFu) {
        uint32_t forceVal = 0u;
        const bool forcePresent = PE_parse_boot_argn("garnet-hdmi-force-dsc", &forceVal, sizeof(forceVal));
        uint32_t bppVal = 0u;
        const bool bppPresent = PE_parse_boot_argn("garnet-hdmi-dsc-bpp", &bppVal, sizeof(bppVal));
        const uint16_t resolved = rdna4hdmi::hdmi_dsc_forced_bpp_override(
            forcePresent, forceVal, bppPresent, bppVal);
        uint32_t expected = 0xFFFFFFFFu;
        __atomic_compare_exchange_n(&gHdmiDscForceLatch,
                                    &expected,
                                    static_cast<uint32_t>(resolved),
                                    false,
                                    __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE);
        state = __atomic_load_n(&gHdmiDscForceLatch, __ATOMIC_ACQUIRE);
        if (state == rdna4hdmifrl::kHdmiDscForceAutoBpp) {
            RDNA4LOG("hdmi-modeset: garnet-hdmi-force-dsc=1 armed (diagnostic DSC 1.2a quality ladder)");
        } else if (state != 0u) {
            RDNA4LOG("hdmi-modeset: garnet-hdmi-dsc-bpp=%u (%u.%02u bpp) armed",
                     state, state / 16u, ((state % 16u) * 100u) / 16u);
        }
    }
    return static_cast<uint16_t>(state & 0xFFFFu);
}

rdna4hdmi::HdmiModePlan planHdmiRuntimeMode(uint32_t dig,
                                            const rdna4edidmodes::DetailedTiming &target,
                                            const rdna4hdmiauto::HdmiSinkCaps &caps,
                                            const rdna4hdmiauto::ScdcProbe &scdc,
                                            uint8_t bpc,
                                            bool hdr10,
                                            uint16_t dscBppX16,
                                            bool allowSdrBpcFallback,
                                            bool allowDualDsc,
                                            uint32_t singlePipeMaxClkKhz) {
    const bool allowFrl = hdmiFrlAllowedFor(dig);
    const bool allowAllm = hdmiAllmEnabled();
    const bool allowY420 = hdmiY420LatchedOn();
    const uint16_t effDscBpp = (dscBppX16 != 0u) ? dscBppX16 : hdmiDscForcedBppX16();
    if (allowSdrBpcFallback) {
        return rdna4hdmi::plan_hdmi_mode_with_sdr_fallback(
            target, caps, scdc, bpc, hdr10, allowFrl, effDscBpp, allowDualDsc,
            singlePipeMaxClkKhz, allowAllm, allowY420);
    }
    return rdna4hdmi::plan_hdmi_mode(
        target, caps, scdc, bpc, hdr10, allowFrl, effDscBpp, allowDualDsc,
        singlePipeMaxClkKhz, allowAllm, allowY420);
}

bool preflightHdmiSwitchClocks(GarnetDriver *drv,
                               uint32_t otg,
                               const rdna4hdmi::HdmiModePlan &plan,
                               const rdna4hdmi::HdmiPriorLink &prior,
                               bool coldStart) {
    if (!drv || plan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
        return false;
    }
    if (bind(drv) != 0u) {
        return false;
    }
    uint32_t maxDispKhz = 0u;
    uint32_t maxDppKhz = 0u;
    rdna4dal::ClockSnapshot clkSnap {};
    bool haveSnap = dcn_dal_clock_snapshot(&clkSnap);
    if (!haveSnap) {
        haveSnap = dcn_dal_refresh_clock_snapshot(drv, &clkSnap);
    }
    if (haveSnap) {
        if (clkSnap.dispclk.count > 0u && clkSnap.dispclk.count <= rdna4dal::kDpmMaxLevels) {
            maxDispKhz = clkSnap.dispclk.kHz[clkSnap.dispclk.count - 1u];
        }
        if (clkSnap.dppclk.count > 0u && clkSnap.dppclk.count <= rdna4dal::kDpmMaxLevels) {
            maxDppKhz = clkSnap.dppclk.kHz[clkSnap.dppclk.count - 1u];
        }
    }
    uint32_t needDispKhz = 0u;
    uint32_t needDppKhz = 0u;
    rdna4hdmi::hdmi_switch_clock_floors_khz(plan, prior, coldStart, &needDispKhz, &needDppKhz);
    HdmiAuditTag audit { "hdmi-preflight", drv, nullptr, maxDispKhz, maxDppKhz, otg };
    return hdmi_raise_clocks(&audit, needDispKhz, needDppKhz);
}

rdna4hdmi::HdmiSwitchResult switchHdmiRefreshRate(GarnetDriver *drv,
                                                  const rdna4hdmi::HdmiRoute &route,
                                                  const rdna4edidmodes::DetailedTiming &target,
                                                  const rdna4hdmi::HdmiModePlan &plan,
                                                  const rdna4hdmi::HdmiPriorLink &prior,
                                                  const rdna4hdmi::AviInfoParams &avi,
                                                  const rdna4modeset::HdrMeta *hdrMeta,
                                                  bool coldStart) {
    rdna4hdmi::HdmiSwitchResult out {};
    if (!drv || plan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
        out.status = rdna4hdmi::HdmiSwitchStatus::InvalidArgs;
        return out;
    }
    if (plan.transport == rdna4hdmi::HdmiTransport::HdmiFrl &&
        !hdmiFrlAllowedFor(route.dig)) {
        RDNA4LOG("hdmi-modeset: refusing HDMI 2.1 FRL on OTG%u DIG%u (optIn=%u phyReady=%u; otherwise in use by another display)",
                 route.otg, route.dig, hdmiFrlLatchedOn() ? 1u : 0u, hdmiFrlPhyReady() ? 1u : 0u);
        out.status = rdna4hdmi::HdmiSwitchStatus::FrlTrainFailed;
        return out;
    }
    if (bind(drv) != 0u) {
        out.status = rdna4hdmi::HdmiSwitchStatus::SnapshotFailed;
        return out;
    }

    uint32_t maxDispKhz = 0u;
    uint32_t maxDppKhz = 0u;
    rdna4dal::ClockSnapshot clkSnap {};
    bool haveSnap = dcn_dal_clock_snapshot(&clkSnap);
    if (!haveSnap) {
        haveSnap = dcn_dal_refresh_clock_snapshot(drv, &clkSnap);
    }
    uint32_t pllReq = haveSnap ? clkSnap.references.pllRequest : 0u;
    uint32_t dpRefDfs = haveSnap ? clkSnap.references.dpRefDfs : 0u;
    if (haveSnap) {
        if (clkSnap.dispclk.count > 0u && clkSnap.dispclk.count <= rdna4dal::kDpmMaxLevels) {
            maxDispKhz = clkSnap.dispclk.kHz[clkSnap.dispclk.count - 1u];
        }
        if (clkSnap.dppclk.count > 0u && clkSnap.dppclk.count <= rdna4dal::kDpmMaxLevels) {
            maxDppKhz = clkSnap.dppclk.kHz[clkSnap.dppclk.count - 1u];
        }
    }
    auto *dev = drv->deviceContext();
    if ((pllReq == 0u || pllReq == 0xFFFFFFFFu || dpRefDfs == 0u || dpRefDfs == 0xFFFFFFFFu) &&
        dev && dev->rmmio) {
        pllReq = amdgpu::RREG32(*dev, rdna4dal::kRegPllReq);
        dpRefDfs = amdgpu::RREG32(*dev, rdna4dal::kRegDpRefDfs);
    }
    const uint32_t dtoMod = (route.otg < DCN41_NUM_PIPES)
                                ? readSeg(1u, rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u)
                                : 0u;
    const uint32_t resolvedDpRefClkHz =
        rdna4hdmiauto::resolve_dpref_clk_hz(pllReq, dpRefDfs, dtoMod);

    if (!dev) {
        out.status = rdna4hdmi::HdmiSwitchStatus::SnapshotFailed;
        return out;
    }
    amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
    amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
    ScopedHdmiDdcModesetGuard ddcModesetGuard(route.ddcLine);
    HdmiLeaseHolder lease;
    HdmiAuditTag audit {
        coldStart ? "sec-hdmi" : "hdmi-modeset",
        drv,
        &lease,
        maxDispKhz,
        maxDppKhz,
        route.otg,
        route.link,
        route.hpd,
    };
    rdna4hdmi::HdmiHw ops {};
    ops.cookie = &audit;
    ops.rdSeg = hdmi_read_register;
    ops.wrSeg = hdmi_write_register;
    ops.nowUs = hdmi_clock_us;
    ops.delayUs = hdmi_spin_us;
    ops.dmubSubmit = hdmi_send_dmub;
    ops.scdcRead = hdmi_scdc_read_bytes;
    ops.scdcWrite = hdmi_scdc_write_bytes;
    ops.scdcLastErr = hdmi_scdc_last_err;
    ops.raiseClocks = hdmi_raise_clocks;
    ops.frlPhyOp = hdmi_frl_phy_op;
    ops.dpRefClkHz = resolvedDpRefClkHz;

    out = rdna4hdmi::switch_hdmi_mode(ops, route, target, plan, prior, avi, hdrMeta, true, coldStart, plan.geom);
    lease.release();
    if (out.fault.lost) {
        RDNA4LOG("hdmi-modeset: OTG%u DIG%u unreadable seg%u+%#x", route.otg, route.dig,
                 out.fault.segment, out.fault.offset);
    }
    const char *linkKind = (plan.transport == rdna4hdmi::HdmiTransport::HdmiFrl)
                               ? rdna4hdmi::frl_rate_name(plan.frlRate)
                               : ((plan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
                                      ? "TMDS-Y420"
                                      : "TMDS");
    const uint32_t dscBppWhole = plan.useDsc ? (plan.dscBppX16 / 16u) : 0u;
    const uint32_t dscBppFrac  = plan.useDsc ? (((plan.dscBppX16 % 16u) * 100u) / 16u) : 0u;
    RDNA4LOG("hdmi-modeset: OTG%u DIG%u %ux%u@%ukHz %ubpc %s dsc=%u(%ux@%u.%02ubpp,dual=%u) cvtem=%u/%u allm=%u cold=%u detached=%u resized=%u odm=%u status=%u substage=%s frlTrain=%u crb=%u diag=%#x rolledBack=%u measured=%umHz",
             route.otg, route.dig, target.width, target.height, plan.pixelClockKhz, plan.bpc,
             linkKind, out.dscConfigured ? 1u : 0u,
             static_cast<unsigned>(plan.useDsc ? plan.dscSlicesH : 0u), dscBppWhole, dscBppFrac,
             plan.dscDualEngine ? 1u : 0u, out.cvtemUploaded ? 1u : 0u, out.cvtemNewCleared ? 1u : 0u,
             out.hfVsifUploaded ? 1u : 0u,
             coldStart ? 1u : 0u, plan.detachedPlane ? 1u : 0u, out.resized ? 1u : 0u,
             out.odmCombined ? 1u : 0u, static_cast<uint32_t>(out.status),
             rdna4hdmi::hdmi_fail_substage_name(out.failSubstage), static_cast<uint32_t>(out.frlTrainStatus),
             static_cast<uint32_t>(out.crbStatus),
             out.diagReg, out.rolledBack ? 1u : 0u, out.measuredMilliHz);
    if (out.status == rdna4hdmi::HdmiSwitchStatus::RateMismatch) {
        RDNA4LOG("hdmi-rate-diag: OTG%u f0=%u f1=%u dtUs=%u otgCtrl=%#010x otgClk=%#010x dtoDiv=%#010x refClk=%uHz",
                 route.otg, out.rateDiagF0, out.rateDiagF1, out.rateDiagDtUs,
                 out.rateDiagOtgCtrl, out.rateDiagOtgClk, out.rateDiagDtoDiv, resolvedDpRefClkHz);
    }
    if (plan.transport == rdna4hdmi::HdmiTransport::HdmiFrl &&
        out.status != rdna4hdmi::HdmiSwitchStatus::Ok) {
        const auto &d = out.frlDiag;
        RDNA4LOG("hdmi-frl-diag: OTG%u DDC%u stage=%s off=%#04x i2c=%u(%s) arb=%#010x sw=%#010x st0=%#04x upd0=%#04x ln=[%x,%x,%x,%x] iters=%u drops=%u",
                 route.otg, route.ddcLine, rdna4hdmi::frl_train_stage_name(d.stage),
                 static_cast<unsigned>(d.scdcOff), d.i2cStatus, rdna4dr_status_name(d.i2cStatus),
                 d.arb, d.swStatus, static_cast<unsigned>(d.st0), static_cast<unsigned>(d.upd0),
                 static_cast<unsigned>(d.laneReq[0]), static_cast<unsigned>(d.laneReq[1]),
                 static_cast<unsigned>(d.laneReq[2]), static_cast<unsigned>(d.laneReq[3]),
                 d.iterations, d.rateDrops);
    }
    return out;
}

uint32_t readSeg(uint32_t segIdx, uint32_t dwordOff) {
    return hdmi_read_register(nullptr, segIdx, dwordOff);
}

bool writeSegAllowlisted(uint32_t segIdx, uint32_t dwordOff, uint32_t value, const char *auditTag) {
    HdmiAuditTag audit { auditTag ? auditTag : "primaryfb" };
    return hdmi_write_register(&audit, segIdx, dwordOff, value);
}

bool writeAzaliaSeg2(uint32_t seg2Off, uint32_t value) {
    if (!dcn_hw_ready() || seg2Off < 0x0386u) {
        return false;
    }
    const uint32_t offsetInBlock = seg2Off - 0x0386u;
    if ((offsetInBlock / 6u) >= 6u || (offsetInBlock % 6u) >= 2u) {
        return false;
    }
    if (!dcn_display_txn_ok("azalia endpoint write")) {
        return false;
    }
    const uint32_t absDword = dcn41_abs(&gDcn.d, seg2Off, 2u);
    if (absDword == DCN41_BAD_OFFSET) {
        return false;
    }
    amdgpu::WREG32(*gDcn.dev, absDword, value);
    return true;
}

bool dmubSubmitRaw(GarnetDriver *drv, const uint32_t cmdWords[16]) {
    static volatile uint32_t gSubmitLockFlag = 0u;
    if (!cmdWords) {
        return false;
    }
    if (drv && !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(drv) != 0u) {
        return false;
    }
    if (dcn_dal_dmub_active()) {
        struct dcn41_dmub_cmd pkt {};
        pkt.header = cmdWords[0];
        memcpy(pkt.payload, &cmdWords[1], 60u);
        return dcn_dal_dmub_submit_batch(&pkt, 1u, 200000u) == DCN41_OK;
    }
    if (dcn_dal_dmub_faulted()) {
        return false;
    }

    if (gLr.state != RDNA4LR_READY || !dcn_hw_ready()) {
        return false;
    }
    if (__atomic_exchange_n(&gSubmitLockFlag, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return false;
    }

    bool completed = false;
    struct dcn41_dmub_state probeState {};
    const bool probed = (dcn41_dmub_probe(&gLr.d, &probeState) == DCN41_OK);
    if (probed && probeState.enabled && !probeState.soft_reset &&
        probeState.inbox1_size >= 64u && (probeState.inbox1_size % 64u) == 0u &&
        probeState.ring_addr >= probeState.fb_base_mc) {
        const uint64_t ringVramBase = probeState.ring_addr - probeState.fb_base_mc;
        const uint32_t curWptr = probeState.inbox1_wptr % probeState.inbox1_size;
        const uint32_t nextWptr = (curWptr + 64u) % probeState.inbox1_size;
        const uint64_t slotVramOff = ringVramBase + static_cast<uint64_t>(curWptr);
        const bool inVram = (gDcn.dev->vramSizeBytes >= 64ULL) &&
                            (slotVramOff <= gDcn.dev->vramSizeBytes - 64ULL);

        if (inVram && rdna4_vram_write_mm(slotVramOff, cmdWords, 16u)) {
            const uint32_t wptrAbs = dcn41_abs(&gDcn.d, RDNA4DM_REG_INBOX1_WPTR, RDNA4DM_REG_BASE_IDX);
            const uint32_t rptrAbs = dcn41_abs_rd(&gLr.d, RDNA4DM_REG_INBOX1_RPTR, RDNA4DM_REG_BASE_IDX);
            if (wptrAbs != DCN41_BAD_OFFSET && rptrAbs != DCN41_BAD_OFFSET &&
                dcn_display_txn_ok("dmub raw submit") &&
                dcn41_allow_write(&gDcn.allow, wptrAbs, nextWptr, "dmubraw")) {
                amdgpu::WREG32(*gDcn.dev, wptrAbs, nextWptr);
                for (uint32_t iter = 0u; iter < 2000u; ++iter) {
                    const uint32_t readPtr = dcn_rreg(&gDcn, rptrAbs);
                    if (readPtr == UINT32_MAX) break;
                    if (readPtr == nextWptr) {
                        completed = true;
                        break;
                    }
                    dcn_udelay(nullptr, 100u);
                }
            }
        }
    }

    __atomic_store_n(&gSubmitLockFlag, 0u, __ATOMIC_RELEASE);
    return completed;
}

bool ddcEdidReadBlocks(GarnetDriver *drv, uint32_t lineIdx, uint8_t *edidBuf,
                       size_t maxBlocks, size_t *outLen, bool *outSegNack) {
    if (outLen) *outLen = 0u;
    if (outSegNack) *outSegNack = false;
    if (!drv || !edidBuf || maxBlocks == 0u || !rdna4dr_eddc_line_ok(lineIdx)) {
        return false;
    }
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(drv) != 0u) {
        return false;
    }
    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
    if (!txn.ok) {
        return false;
    }
    return dcn_ddc_edid_read_blocks(lineIdx, edidBuf, maxBlocks, outLen, outSegNack) == RDNA4DR_OK;
}

bool ddcEdidRead(GarnetDriver *drv, uint32_t lineIdx, uint8_t edidBuf[256]) {
    if (!drv || !edidBuf || !rdna4dr_ddc_line_ok(lineIdx)) {
        return false;
    }
    size_t got = 0u;
    return ddcEdidReadBlocks(drv, lineIdx, edidBuf, GARNET_DISP_EDID_BLOCKS, &got, nullptr) &&
           got >= RDNA4DR_EDID_BLOCK;
}

bool scdcProbeLine(GarnetDriver *drv, uint32_t lineIdx, uint8_t *sinkVerOut) {
    if (!drv || !sinkVerOut || !rdna4dr_eddc_line_ok(lineIdx)) {
        return false;
    }
    *sinkVerOut = 0u;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(drv) != 0u) {
        return false;
    }
    // Enforce strict gDcnI2cLock -> display-lease order: pass a local HdmiLeaseHolder
    // so hdmi_scdc_read_bytes acquires ScopedI2cBusLock before taking kLeaseLocalDisplay.
    HdmiLeaseHolder lease;
    HdmiAuditTag audit { "hdmi-scdc-probe", drv, &lease };
    return hdmi_scdc_read_bytes(&audit, lineIdx, 0x01u, sinkVerOut, 1u);
}

bool probeDpDualModeLine(GarnetDriver *drv, uint32_t lineIdx, bool isDpFallback,
                         rdna4dppp::DpDualModeCaps *out) {
    if (!out) return false;
    *out = rdna4dppp::DpDualModeCaps {};
    if (!drv || !rdna4dr_eddc_line_ok(lineIdx)) {
        if (isDpFallback) {
            *out = rdna4dppp::make_legacy_type1_fallback();
            return true;
        }
        return false;
    }
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(drv) != 0u) {
        if (isDpFallback) {
            *out = rdna4dppp::make_legacy_type1_fallback();
            return true;
        }
        return false;
    }
    HdmiLeaseHolder lease;
    HdmiAuditTag audit { "dp-dual-mode", drv, &lease };
    rdna4dppp::DualModeIo io {};
    io.cookie = &audit;
    io.readFromZero = [](void *cookie, uint32_t ddcLine, uint8_t *dst, uint32_t len) -> bool {
        return hdmi_i2c_read_slave_bytes(cookie, ddcLine, rdna4dppp::kI2cSlaveAddr7, 0x00u, dst, len);
    };
    io.writeReg = [](void *cookie, uint32_t ddcLine, uint8_t regOff, uint8_t val) -> bool {
        return hdmi_i2c_write_slave_bytes(cookie, ddcLine, rdna4dppp::kI2cSlaveAddr7, regOff, &val, 1u);
    };
    *out = rdna4dppp::probe_dp_dual_mode(io, lineIdx, isDpFallback);
    if (out->passiveDpPlus) {
        RDNA4LOG("dp++: DDC%u type=%s maxTmds=%ukHz ack=%u sig=%u id=%#04x reg1d=%#04x oen=%u->%u dvi=%u",
                 lineIdx, rdna4dppp::dual_mode_type_name(out->type), out->maxTmdsClockKhz,
                 out->i2cAcked ? 1u : 0u, out->signatureMatched ? 1u : 0u,
                 static_cast<unsigned>(out->rawAdapterId), static_cast<unsigned>(out->rawMaxTmdsReg),
                 out->tmdsOenWasDisabled ? 0u : 1u, out->tmdsOenEnabled ? 1u : 0u,
                 out->forceDvi ? 1u : 0u);
    }
    return out->passiveDpPlus;
}

void clearHdmiSinkFrlForShutdown(GarnetDriver *drv, uint32_t ddcLine) {
    if (!drv) return;
    HdmiLeaseHolder lease;
    HdmiAuditTag audit { "hdmi-s5-sink", drv, &lease };
    rdna4hdmi::HdmiHw ops {};
    ops.cookie    = &audit;
    ops.scdcWrite = hdmi_scdc_write_bytes;
    rdna4hdmi::clear_sink_frl_config(ops, ddcLine);
    lease.release();
}

bool quiesceHdmiFrlForShutdown(GarnetDriver *drv,
                               const rdna4hdmi::HdmiRoute &route,
                               bool odmCombined,
                               uint32_t partnerPipe) {
    if (!drv || route.otg >= DCN41_NUM_PIPES || route.link >= 4u) return false;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(drv) != 0u) {
        return false;
    }
    HdmiLeaseHolder lease;
    HdmiAuditTag audit {
        "hdmi-s5-frl",
        drv,
        &lease,
        0u,
        0u,
        route.otg,
        route.link,
        route.hpd,
    };
    rdna4hdmi::HdmiHw ops {};
    ops.cookie     = &audit;
    ops.rdSeg      = hdmi_read_register;
    ops.wrSeg      = hdmi_write_register;
    ops.nowUs      = hdmi_clock_us;
    ops.delayUs    = hdmi_spin_us;
    ops.dmubSubmit = hdmi_send_dmub;
    ops.scdcRead   = hdmi_scdc_read_bytes;
    ops.scdcWrite  = hdmi_scdc_write_bytes;
    ops.frlPhyOp   = hdmi_frl_phy_op;
    const bool ok = rdna4hdmi::quiesce_hdmi_frl_for_shutdown(ops, route, odmCombined, partnerPipe);
    lease.release();
    return ok;
}

} // namespace rdna4dcn
