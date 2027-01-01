// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// DC_I2C arbitration and transfer flow follows RDNA4FB readEDIDI2C (BSD-3-Clause).

#ifndef GARNET_DCN_DISPREAD_FLOW_H
#define GARNET_DCN_DISPREAD_FLOW_H

#include <stddef.h>
#include <stdint.h>

#include "dcn41_hazard_pure.h"
#include "dispread.h"
#include "edid_modes_pure.h"

namespace rdna4dr {

constexpr uint32_t kSeg2OdmMemPwrCtrl2 = rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2;

constexpr bool is_read_hazard(uint32_t segIdx, uint32_t regOff) {
    return rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, regOff);
}

struct DdcResult {
    uint32_t status = RDNA4DR_BAD_ARG;
    uint32_t arb = 0u;
    uint32_t arbAfter = 0u;
    uint32_t swStatus = 0u;
    uint32_t polls = 0u;
    bool released = false;
    bool granted = false;
    uint8_t data[RDNA4DR_EDID_BLOCK] = {};
};

// Shared DC_I2C sequence for DDC EDID and HDMI SCDC read transactions (17 e.wr2 sites).
template <class E>
inline DdcResult i2c_xfer(E &e, uint32_t lineIdx, const rdna4dr_plan &p, unsigned nread) {
    DdcResult out {};
    const uint32_t setupReg = RDNA4DR_I2C_DDC1_SETUP + lineIdx * 2u;
    const uint32_t speedReg = RDNA4DR_I2C_DDC1_SPEED + lineIdx * 2u;

    // Step 0: fail closed on entry if hardware/DMUB or another software client holds the bus.
    uint32_t arb = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
    out.arb = arb;
    uint32_t entryRc = rdna4dr_arb_entry(arb);
    if (entryRc != 0u) {
        out.status = entryRc;
        out.arbAfter = arb;
        return out;
    }

    // Step 1: bring controller and DIO I2C SRAM out of reset/light-sleep before arbitration.
    e.wr2(RDNA4DR_I2C_CONTROL, 0u);
    const uint32_t sramPwr = e.rd(2u, RDNA4DR_DIO_MEM_PWR_CTRL);
    if (sramPwr != 0xFFFFFFFFu && (sramPwr & 1u) != 0u) {
        e.wr2(RDNA4DR_DIO_MEM_PWR_CTRL, sramPwr & ~1u);
        for (int tries = 0; tries < 10; ++tries) {
            const uint32_t pwrSt = e.rd(2u, RDNA4DR_DIO_MEM_PWR_STATUS);
            if (pwrSt == 0xFFFFFFFFu || (pwrSt & 1u) == 0u) {
                break;
            }
            e.delay_us(1u);
        }
    }
    e.wr2(setupReg, e.rd(2u, setupReg) | RDNA4DR_SETUP_CLK_EN);
    if (e.refused()) {
        out.status = RDNA4DR_WRITE_REFUSED;
        out.arbAfter = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
        return out;
    }

    // Step 2: re-check ownership and request software arbitration.
    arb = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
    out.arb = arb;
    entryRc = rdna4dr_arb_entry(arb);
    if (entryRc != 0u) {
        out.status = entryRc;
        out.arbAfter = arb;
        return out;
    }
    e.wr2(RDNA4DR_I2C_ARBITRATION, arb | RDNA4DR_ARB_SW_USE_REQ);
    arb = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
    out.arb = arb;
    if (!rdna4dr_arb_granted(arb)) {
        e.wr2(RDNA4DR_I2C_ARBITRATION, e.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
        out.status = e.refused() ? RDNA4DR_WRITE_REFUSED : RDNA4DR_NOT_GRANTED;
        out.arbAfter = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
        return out;
    }
    out.granted = true;

    // Step 3: execute programmed I2C transactions; all exits flow through release in step 4.
    uint32_t xferRc = RDNA4DR_OK;
    do {
        const uint32_t ddcSel = lineIdx << RDNA4DR_CTL_DDC_SELECT_SHIFT;
        e.wr2(setupReg, RDNA4DR_SETUP_VALUE);
        e.wr2(RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SW_STATUS_RESET | ddcSel);
        e.wr2(RDNA4DR_I2C_ARBITRATION,
              (e.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_USE_REQ) & ~RDNA4DR_ARB_NO_QUEUED_SW_GO);

        const uint32_t timeBase = e.rd(1u, RDNA4DR_MICROSECOND_TIME_BASE_DIV);
        const uint32_t xtalMhz = timeBase & 0x7Fu;
        if (timeBase != 0xFFFFFFFFu && xtalMhz != 0u) {
            uint32_t refDiv = (timeBase >> 8) & 0x7Fu;
            if (refDiv == 0u) {
                refDiv = 2u;
            }
            const uint32_t prescale = (xtalMhz * 1000u / refDiv) / 100u;
            e.wr2(speedReg, (prescale << 16) | (2u << 8) | 2u);
        }

        for (unsigned idx = 0u; idx < p.ntxn; ++idx) {
            e.wr2(RDNA4DR_I2C_TRANSACTION0 + idx, rdna4dr_txn_reg(&p.t[idx]));
        }
        for (unsigned idx = 0u; idx < p.fifo_len; ++idx) {
            const uint32_t idxFlag = (idx == 0u) ? RDNA4DR_DATA_INDEX_WRITE : 0u;
            e.wr2(RDNA4DR_I2C_DATA, idxFlag | (static_cast<uint32_t>(p.fifo[idx]) << RDNA4DR_DATA_SHIFT));
        }
        if (e.refused()) {
            xferRc = RDNA4DR_WRITE_REFUSED;
            break;
        }

        const uint32_t goBase = ddcSel | (static_cast<uint32_t>(p.ntxn - 1u) << RDNA4DR_CTL_TXN_COUNT_SHIFT);
        e.wr2(RDNA4DR_I2C_CONTROL, goBase);
        e.wr2(RDNA4DR_I2C_CONTROL, goBase | RDNA4DR_CTL_GO);
        if (e.refused()) {
            xferRc = RDNA4DR_WRITE_REFUSED;
            break;
        }

        const uint32_t maxPolls = rdna4dr_poll_bound(&p);
        bool done = false;
        for (uint32_t iter = 0u; iter < maxPolls; ++iter) {
            out.polls += 1u;
            const uint32_t sw = e.rd(2u, RDNA4DR_I2C_SW_STATUS);
            out.swStatus = sw;
            const int verdict = rdna4dr_sw_status_verdict(sw);
            if (verdict >= 0) {
                if (verdict > 0) {
                    xferRc = static_cast<uint32_t>(verdict);
                }
                done = true;
                break;
            }
            e.delay_us(RDNA4DR_DDC_POLL_STEP_US);
        }
        if (!done) {
            xferRc = RDNA4DR_TIMEOUT;
            break;
        }
        if (xferRc != RDNA4DR_OK) {
            break;
        }

        e.wr2(RDNA4DR_I2C_DATA,
              RDNA4DR_DATA_INDEX_WRITE | RDNA4DR_DATA_READ |
              (static_cast<uint32_t>(p.read_index) << RDNA4DR_DATA_INDEX_SHIFT));
        for (unsigned i = 0u; i < nread && i < RDNA4DR_EDID_BLOCK; ++i) {
            out.data[i] = static_cast<uint8_t>((e.rd(2u, RDNA4DR_I2C_DATA) >> RDNA4DR_DATA_SHIFT) & 0xFFu);
        }
        out.arb = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
    } while (false);

    // Step 4: reset engine state and surrender arbitration.
    e.wr2(RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SOFT_RESET | RDNA4DR_CTL_SW_STATUS_RESET);
    e.wr2(setupReg, 0u);
    e.wr2(RDNA4DR_I2C_ARBITRATION, e.rd(2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
    out.released = true;
    out.arbAfter = e.rd(2u, RDNA4DR_I2C_ARBITRATION);
    out.status = (xferRc == RDNA4DR_OK && e.refused()) ? RDNA4DR_WRITE_REFUSED : xferRc;
    return out;
}

template <typename E>
inline DdcResult ddc_read(E &e, uint32_t line, uint32_t block) {
    DdcResult r {};
    rdna4dr_plan p {};
    if (rdna4dr_plan_ddc(line, block, &p) != 0u) return r;
    return i2c_xfer(e, line, p, RDNA4DR_EDID_BLOCK);
}

template <typename E>
inline DdcResult ddc_read_eddc(E &e, uint32_t line, uint32_t block) {
    DdcResult r {};
    rdna4dr_plan p {};
    if (rdna4dr_plan_eddc(line, block, &p) != 0u) return r;
    return i2c_xfer(e, line, p, RDNA4DR_EDID_BLOCK);
}

// Read 1..8 EDID blocks (up to 1024 B) over DC_I2C using VESA E-DDC segment pointer 0x30
// (wire byte 0x60) and CTA-861-H HF-EEODB (ext tag 0x78) override block count.
// Fails closed gracefully to validated preceding blocks (e.g. 256 B) if a sink/cable NACKs
// segment pointer 0x30 or wraps around to Block 0.
template <typename E>
inline uint32_t ddc_read_edid_multiblock(E &e,
                                         uint32_t line,
                                         uint8_t *outBuf,
                                         size_t maxBlocks,
                                         size_t *outLen,
                                         bool *outExtWrapped = nullptr,
                                         bool *outSegNack = nullptr) {
    if (outLen) *outLen = 0u;
    if (outExtWrapped) *outExtWrapped = false;
    if (outSegNack) *outSegNack = false;
    if (!outBuf || maxBlocks == 0u || !rdna4dr_eddc_line_ok(line)) {
        return RDNA4DR_BAD_ARG;
    }
    uint32_t block0Status = RDNA4DR_OK;
    const bool ok = rdna4edidmodes::readEdidMultiBlock(
        outBuf,
        maxBlocks,
        [&](uint32_t blockIdx, uint8_t dst[rdna4edidmodes::BlockSize]) -> rdna4edidmodes::MultiBlockReadStatus {
            const DdcResult res = ddc_read_eddc(e, line, blockIdx);
            if (blockIdx == 0u) block0Status = res.status;
            if (res.status == RDNA4DR_OK) {
                for (size_t i = 0u; i < rdna4edidmodes::BlockSize; ++i) dst[i] = res.data[i];
                return rdna4edidmodes::MultiBlockOk;
            }
            if (res.status == RDNA4DR_NACK) {
                return rdna4edidmodes::MultiBlockNack;
            }
            return rdna4edidmodes::MultiBlockError;
        },
        outLen,
        outExtWrapped,
        outSegNack);
    if (!ok) {
        return (block0Status != RDNA4DR_OK) ? block0Status : RDNA4DR_NO_DATA;
    }
    return RDNA4DR_OK;
}

template <typename E>
inline DdcResult scdc_read(E &e, uint32_t line, uint32_t off, uint32_t len) {
    DdcResult r {};
    rdna4dr_plan p {};
    if (rdna4dr_plan_scdc(line, off, len, &p) != 0u) return r;
    return i2c_xfer(e, line, p, len);
}

template <typename E>
inline DdcResult i2c_reg_read_any_line(E &e, uint32_t line, uint8_t slaveAddr7, uint8_t off, uint32_t len) {
    DdcResult r {};
    rdna4dr_plan p {};
    if (rdna4dr_plan_i2c_reg_read_any_line(line, slaveAddr7, off, len, &p) != 0u) return r;
    return i2c_xfer(e, line, p, len);
}

template <typename E>
inline DdcResult scdc_read_any_line(E &e, uint32_t line, uint32_t off, uint32_t len) {
    DdcResult r {};
    rdna4dr_plan p {};
    if (rdna4dr_plan_scdc_any_line(line, off, len, &p) != 0u) return r;
    return i2c_xfer(e, line, p, len);
}

inline uint32_t ring_page_verdict(uint32_t pageIdx,
                                  bool hasRing,
                                  uint32_t ringSize,
                                  uint32_t writePtr,
                                  uint64_t ringVramOff,
                                  uint64_t bar0Bytes) {
    if (!hasRing) {
        return RDNA4DR_NO_RING;
    }
    uint32_t validRing = 0u;
    const uint32_t cmdCount = rdna4dr_ring_count(ringSize, writePtr, &validRing);
    if (validRing == 0u) {
        return RDNA4DR_NO_RING;
    }
    if (pageIdx < 1u || pageIdx > cmdCount) {
        return RDNA4DR_PAGE_RANGE;
    }
    const uint64_t spanBytes = static_cast<uint64_t>(cmdCount) * RDNA4DR_DMUB_CMD_SIZE;
    if (!rdna4dr_ring_in_bar0(ringVramOff, spanBytes, bar0Bytes)) {
        return RDNA4DR_RING_UNREACHABLE;
    }
    return RDNA4DR_OK;
}

template <class M>
inline void ring_read_cmd(M &reader, uint64_t ringVramOff, uint32_t cmdIdx, uint32_t *hdrOut, uint32_t payloadOut[8]) {
    const uint64_t cmdBase = ringVramOff + static_cast<uint64_t>(cmdIdx) * RDNA4DR_DMUB_CMD_SIZE;
    *hdrOut = reader.rd32(cmdBase);
    for (unsigned word = 0u; word < 8u; ++word) {
        payloadOut[word] = reader.rd32(cmdBase + 4ULL + static_cast<uint64_t>(word) * 4ULL);
    }
}

template <typename E>
inline uint32_t census_page(E &e, uint32_t page, uint64_t *v) {
    for (unsigned slot = 0u; slot < 13u; ++slot) {
        v[slot] = 0ULL;
    }
    if (!rdna4dr_census_arg_ok(page)) {
        v[0] = RDNA4DR_BAD_ARG;
        return RDNA4DR_BAD_ARG;
    }
    uint32_t samples[RDNA4DR_CENSUS_PER_PAGE] = {};
    const uint32_t regCount = rdna4dr_census_in_page(page);
    for (uint32_t idx = 0u; idx < regCount; ++idx) {
        const struct rdna4dr_reg *desc = rdna4dr_census_reg(page, idx);
        samples[idx] = is_read_hazard(desc->base_idx, desc->off) ? 0xFFFFFFFFu : e.rd(desc->base_idx, desc->off);
    }
    v[0] = static_cast<uint64_t>(RDNA4DR_OK) |
           (static_cast<uint64_t>(page) << 8) |
           (static_cast<uint64_t>(regCount) << 16);
    rdna4dr_pack_regs(v, 1u, samples, regCount);
    return RDNA4DR_OK;
}

// ---- region4read
template <typename M>
inline uint32_t region4_read(M &m,
                             uint32_t off_lo,
                             uint32_t off_hi,
                             uint32_t enabled,
                             uint64_t fb_base_mc,
                             uint64_t fb_size,
                             uint32_t off,
                             uint32_t dwords,
                             uint64_t *baseOut,
                             uint32_t *dst) {
    uint64_t base = ~0ULL;
    const uint32_t rc = rdna4dr_region4_base(off_lo, off_hi, enabled, fb_base_mc, fb_size, &base);
    if (baseOut) {
        *baseOut = base;
    }
    if (rc != RDNA4DR_OK) {
        return rc;
    }
    if (!dst || !rdna4dr_r4_range_ok(off, dwords)) {
        return RDNA4DR_BAD_ARG;
    }
    return m.rd(base + off, dst, dwords)
        ? static_cast<uint32_t>(RDNA4DR_OK)
        : static_cast<uint32_t>(RDNA4DR_VRAM_READ_FAILED);
}

} // namespace rdna4dr

#endif // GARNET_DCN_DISPREAD_FLOW_H
