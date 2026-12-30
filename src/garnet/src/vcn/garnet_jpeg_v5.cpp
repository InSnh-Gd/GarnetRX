#include "garnet_jpeg_v5.h"

#include <string.h>

namespace amdgpu::jpeg5 {

bool JpegRingPackets::append2(uint32_t w0, uint32_t w1) {
    if (!buffer_ || used_ + 2 > capacity_) return false;
    buffer_[used_++] = w0;
    buffer_[used_++] = w1;
    return true;
}

bool JpegRingPackets::regWrite(uint32_t reg, uint32_t value) {
    if (reg > GARNET_JPEG5_PKTJ_REG_MASK) return false;
    return append2(GARNET_JPEG5_PKTJ_ENCODE(reg, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0), value);
}

bool JpegRingPackets::regWait(uint32_t reg, uint32_t mask) {
    if (reg > GARNET_JPEG5_PKTJ_REG_MASK) return false;
    return append2(GARNET_JPEG5_PKTJ_ENCODE(reg, GARNET_JPEG5_PKTJ_COND3, GARNET_JPEG5_PKTJ_TYPE3), mask);
}

bool JpegRingPackets::packet(uint32_t reg, uint32_t cond, uint32_t type, uint32_t value) {
    if (reg > GARNET_JPEG5_PKTJ_REG_MASK) return false;
    return append2(GARNET_JPEG5_PKTJ_ENCODE(reg, cond, type), value);
}

bool JpegRingPackets::nop() {
    return packet(0u, 0u, GARNET_JPEG5_PKTJ_TYPE6, 0u);
}

bool JpegRingPackets::mmhubAwake(bool on) {
    const size_t saved = used_;
    if (regWrite(GARNET_JPEG5_PKT_EXTERNAL_REG, GARNET_JPEG5_MMHUB_DEEPSLEEP_IB) &&
        regWrite(GARNET_JPEG5_PKT_EXTERNAL_REG_WRITE,
                 GARNET_JPEG5_MMHUB_DEEPSLEEP_JPEG | (on ? 0x80000000u : 0u))) {
        return true;
    }
    used_ = saved;
    return false;
}

bool JpegRingPackets::indirectBuffer(uint32_t dataVmid, uint64_t ibMc, uint32_t ibDwords, uint64_t ringMc) {
    if (dataVmid > 15u || ibMc == 0ull || (ibMc & 255ull) != 0ull || ringMc == 0ull ||
        ibDwords == 0u || ibDwords > GARNET_JPEG5_MAX_IB_DWORDS ||
        (ibDwords & (GARNET_JPEG5_IB_ALIGN_DWORDS - 1u)) != 0u) {
        return false;
    }
    const size_t saved = used_;
    // The IB is a kernel copy at VMID 0; only bitstream and output go through the client's VMID.
    if (regWrite(GARNET_JPEG5_PKT_LMI_JRBC_IB_VMID, 0u) &&
        regWrite(GARNET_JPEG5_PKT_LMI_JPEG_VMID, dataVmid | (dataVmid << 4) | (dataVmid << 8)) &&
        regWrite(GARNET_JPEG5_PKT_LMI_IB_BAR_LO, static_cast<uint32_t>(ibMc)) &&
        regWrite(GARNET_JPEG5_PKT_LMI_IB_BAR_HI, static_cast<uint32_t>(ibMc >> 32)) &&
        regWrite(GARNET_JPEG5_PKT_JRBC_IB_SIZE, ibDwords) &&
        regWrite(GARNET_JPEG5_PKT_LMI_RB_MEM_RD_BAR_LO, static_cast<uint32_t>(ringMc)) &&
        regWrite(GARNET_JPEG5_PKT_LMI_RB_MEM_RD_BAR_HI, static_cast<uint32_t>(ringMc >> 32)) &&
        packet(0u, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE2, 0u) &&
        regWrite(GARNET_JPEG5_PKT_JRBC_RB_COND_RD_TIMER, 0x01400200u) &&
        regWrite(GARNET_JPEG5_PKT_JRBC_RB_REF_DATA, 2u) &&
        regWait(GARNET_JPEG5_PKT_JRBC_STATUS, 2u)) {
        return true;
    }
    used_ = saved;
    return false;
}

bool JpegRingPackets::fence(uint64_t fenceMc, uint32_t seq) {
    if (fenceMc == 0 || (fenceMc & 3ull) != 0) return false;
    const size_t saved = used_;
    if (regWrite(GARNET_JPEG5_PKT_GPCOM_DATA0, seq) &&
        regWrite(GARNET_JPEG5_PKT_GPCOM_DATA1, seq) &&
        regWrite(GARNET_JPEG5_PKT_LMI_RB_MEM_WR_BAR_LO, static_cast<uint32_t>(fenceMc)) &&
        regWrite(GARNET_JPEG5_PKT_LMI_RB_MEM_WR_BAR_HI, static_cast<uint32_t>(fenceMc >> 32)) &&
        regWrite(GARNET_JPEG5_PKT_GPCOM_CMD, 8u) &&
        packet(GARNET_JPEG5_PKT_GPCOM_CMD, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE4, 0u) &&
        nop() && nop() &&
        packet(0u, 0u, GARNET_JPEG5_PKTJ_TYPE7, 0u)) { // trap: IH source 153
        return true;
    }
    used_ = saved;
    return false;
}

bool JpegRingPackets::padTo(size_t targetDwords) {
    if (!buffer_ || targetDwords > capacity_ || used_ > targetDwords) return false;
    while (used_ < targetDwords) {
        if (!nop()) return false;
    }
    return true;
}

bool validate_jpeg5_ib(const uint32_t *words, size_t count,
                       const amdgpu::vcn5::IbMappings &mappings,
                       JpegIbSummary *summaryOut) {
    if (!words || (count & 1u) != 0 || count < GARNET_JPEG5_MIN_IB_DWORDS || count > GARNET_JPEG5_MAX_IB_DWORDS) {
        return false;
    }
    if (!mappings.read || !mappings.write) return false;

    uint32_t resetStep = 0; // 0:init -> 1:assert -> 2:waitAssert -> 3:deassert -> 4:waitDeassert
    uint32_t lastRefData = 0;
    bool hasRefData = false;
    bool hasCondTimer = false;

    bool hasRdLo = false, hasRdHi = false, hasRbBase = false, hasRbSize = false, hasRbWptr = false;
    uint32_t rdLo = 0, rdHi = 0, rbWptr = 0;

    bool hasWrLo = false, hasWrHi = false, hasPitch = false, hasUvPitch = false;
    bool hasAddrMode = false, hasYTiling = false, hasUvTiling = false;
    bool hasLumaBase = false, hasChromaBase = false, hasChromaVBase = false;
    bool hasRoiStart = false, hasRoiStride = false, hasFcSps = false;
    uint32_t wrLo = 0, wrHi = 0;
    uint32_t pitchReg = 0, uvPitchReg = 0;
    uint32_t addrMode = 0, yTiling = 0, uvTiling = 0;
    uint32_t lumaBase = 0, chromaBase = 0, chromaVBase = 0;
    uint32_t roiStart = 0, roiStride = 0, fcSps = 0;

    bool hasTierCntl = false, hasOutbufRptr = false, hasOutbufCntl = false, hasIntEn = false;
    bool fcRegsSeen = false;
    bool started = false, waitedRbRptr = false, waitedOutbuf = false, waitedFcInt = false, stopped = false;
    uint32_t startCntl = 0;

    for (size_t i = 0; i < count; i += 2) {
        const uint32_t hdr = words[i];
        const uint32_t val = words[i + 1];

        if ((hdr & GARNET_JPEG5_PKTJ_RES_MASK) != 0u) return false;
        const uint32_t reg = hdr & GARNET_JPEG5_PKTJ_REG_MASK;
        const uint32_t cond = (hdr >> GARNET_JPEG5_PKTJ_COND_SHIFT) & GARNET_JPEG5_PKTJ_COND_MASK;
        const uint32_t type = (hdr >> GARNET_JPEG5_PKTJ_TYPE_SHIFT) & GARNET_JPEG5_PKTJ_TYPE_MASK;

        if (stopped) return false; // No trailing register traffic after engine stop.

        if (type == GARNET_JPEG5_PKTJ_TYPE0 && cond == GARNET_JPEG5_PKTJ_COND0) {
            if (!garnet_jpeg5_reg_write_allowed(reg)) return false;

            switch (reg) {
            case GARNET_JPEG5_MM_DEC_SOFT_RST_1:
                if (started) return false;
                if (resetStep == 0 && val == 1u) resetStep = 1;
                else if (resetStep == 2 && val == 0u) resetStep = 3;
                else return false;
                break;
            case GARNET_JPEG5_MM_JRBC_COND_RD_TIMER:
                if (val == 0u) return false;
                hasCondTimer = true;
                break;
            case GARNET_JPEG5_MM_JRBC_REF_DATA:
                lastRefData = val;
                hasRefData = true;
                break;
            case GARNET_JPEG5_MM_LMI_RD_BAR_HI_1:
                if (resetStep != 4 || started) return false;
                rdHi = val;
                hasRdHi = true;
                break;
            case GARNET_JPEG5_MM_LMI_RD_BAR_LO_1:
                if (resetStep != 4 || started) return false;
                rdLo = val;
                hasRdLo = true;
                break;
            case GARNET_JPEG5_MM_RB_BASE:
                if (resetStep != 4 || started || val != 0u) return false;
                hasRbBase = true;
                break;
            case GARNET_JPEG5_MM_RB_SIZE:
                if (resetStep != 4 || started || val != 0xFFFFFFF0u) return false;
                hasRbSize = true;
                break;
            case GARNET_JPEG5_MM_RB_WPTR:
                if (resetStep != 4 || started || val == 0u) return false;
                rbWptr = val;
                hasRbWptr = true;
                break;
            case GARNET_JPEG5_MM_PITCH_1:
                if (resetStep != 4 || started || val == 0u) return false;
                pitchReg = val;
                hasPitch = true;
                break;
            case GARNET_JPEG5_MM_UV_PITCH_1:
                if (resetStep != 4 || started) return false;
                uvPitchReg = val;
                hasUvPitch = true;
                break;
            case GARNET_JPEG5_MM_DEC_ADDR_MODE_1:
                if (resetStep != 4 || started || (val != 0x0u && val != 0x5u)) return false;
                addrMode = val;
                hasAddrMode = true;
                break;
            case GARNET_JPEG5_MM_DEC_Y_TILING_1:
                if (resetStep != 4 || started || val > 4u) return false;
                yTiling = val;
                hasYTiling = true;
                break;
            case GARNET_JPEG5_MM_DEC_UV_TILING_1:
                if (resetStep != 4 || started || val > 4u) return false;
                uvTiling = val;
                hasUvTiling = true;
                break;
            case GARNET_JPEG5_MM_LMI_WR_BAR_HI_1:
                if (resetStep != 4 || started) return false;
                wrHi = val;
                hasWrHi = true;
                break;
            case GARNET_JPEG5_MM_LMI_WR_BAR_LO_1:
                if (resetStep != 4 || started) return false;
                wrLo = val;
                hasWrLo = true;
                break;
            case GARNET_JPEG5_MM_LUMA_BASE0_0:
                if (resetStep != 4 || started) return false;
                lumaBase = val;
                hasLumaBase = true;
                break;
            case GARNET_JPEG5_MM_CHROMA_BASE0_0:
                if (resetStep != 4 || started) return false;
                chromaBase = val;
                hasChromaBase = true;
                break;
            case GARNET_JPEG5_MM_CHROMAV_BASE0_0:
                if (resetStep != 4 || started) return false;
                chromaVBase = val;
                hasChromaVBase = true;
                break;
            case GARNET_JPEG5_MM_ROI_CROP_START:
                if (resetStep != 4 || started) return false;
                roiStart = val;
                hasRoiStart = true;
                break;
            case GARNET_JPEG5_MM_ROI_CROP_STRIDE:
                if (resetStep != 4 || started) return false;
                roiStride = val;
                hasRoiStride = true;
                break;
            case GARNET_JPEG5_MM_FC_SPS_INFO:
                if (resetStep != 4 || started) return false;
                fcSps = val;
                hasFcSps = true;
                break;
            case GARNET_JPEG5_MM_FC_TIMEOUT_CNT:
            case GARNET_JPEG5_MM_FC_R_COEF:
            case GARNET_JPEG5_MM_FC_G_COEF:
            case GARNET_JPEG5_MM_FC_B_COEF:
            case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL0:
            case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL1:
            case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL2:
            case GARNET_JPEG5_MM_FC_VUP_COEF_CNTL3:
            case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL0:
            case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL1:
            case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL2:
            case GARNET_JPEG5_MM_FC_HUP_COEF_CNTL3:
                if (resetStep != 4 || started) return false;
                fcRegsSeen = true;
                break;
            case GARNET_JPEG5_MM_TIER_CNTL2_1:
                if (resetStep != 4 || started || val != 0u) return false;
                hasTierCntl = true;
                break;
            case GARNET_JPEG5_MM_OUTBUF_RPTR_1:
                if (resetStep != 4 || started || val != 0u) return false;
                hasOutbufRptr = true;
                break;
            case GARNET_JPEG5_MM_OUTBUF_CNTL_1:
                if (resetStep != 4 || started) return false;
                hasOutbufCntl = true;
                break;
            case GARNET_JPEG5_MM_INT_EN:
                if (resetStep != 4 || started) return false;
                hasIntEn = true;
                break;
            case GARNET_JPEG5_MM_CNTL:
                if (!started) {
                    // Start requires all DMA BARs, ring, pitch, tiling, and bases programmed first.
                    if (resetStep != 4 || !hasRdLo || !hasRdHi || !hasRbBase || !hasRbSize || !hasRbWptr ||
                        !hasWrLo || !hasWrHi || !hasPitch || !hasUvPitch || !hasAddrMode || !hasYTiling ||
                        !hasUvTiling || !hasLumaBase || !hasChromaBase || !hasChromaVBase ||
                        !hasRoiStart || !hasRoiStride || !hasFcSps || !hasTierCntl ||
                        !hasOutbufRptr || !hasOutbufCntl || !hasIntEn) {
                        return false;
                    }
                    constexpr uint32_t kAllowedStartBits = 0x6u | (1u << 16) | (1u << 18) | (1u << 24);
                    if ((val & 0x6u) != 0x6u || (val & ~kAllowedStartBits) != 0u) return false;
                    started = true;
                    startCntl = val;
                } else {
                    if (val != 0x4u || !waitedRbRptr || !waitedOutbuf) return false;
                    const bool fcActive = ((startCntl & ((1u << 16) | (1u << 18))) == ((1u << 16) | (1u << 18)));
                    if (fcActive && !waitedFcInt) return false;
                    stopped = true;
                }
                break;
            default:
                return false;
            }
        } else if (type == GARNET_JPEG5_PKTJ_TYPE3 && cond == GARNET_JPEG5_PKTJ_COND3) {
            if (!garnet_jpeg5_reg_wait_allowed(reg) || !hasRefData || !hasCondTimer) return false;
            switch (reg) {
            case GARNET_JPEG5_MM_DEC_SOFT_RST_1:
                if (started || val != (1u << 16)) return false;
                if (resetStep == 1 && lastRefData == (1u << 16)) resetStep = 2;
                else if (resetStep == 3 && lastRefData == 0u) resetStep = 4;
                else return false;
                break;
            case GARNET_JPEG5_MM_RB_RPTR:
                if (!started || waitedRbRptr || val != 0xFFFFFFFFu || lastRefData != rbWptr) return false;
                waitedRbRptr = true;
                break;
            case GARNET_JPEG5_MM_OUTBUF_WPTR_1:
                if (!started || !waitedRbRptr || waitedOutbuf || val != 0x00000001u || lastRefData != 0xFFFFFFFFu) {
                    return false;
                }
                waitedOutbuf = true;
                break;
            case GARNET_JPEG5_MM_INT_STAT: {
                const bool fcActive = ((startCntl & ((1u << 16) | (1u << 18))) == ((1u << 16) | (1u << 18)));
                if (!started || !fcActive || !waitedOutbuf || waitedFcInt ||
                    lastRefData != 0u || val != (startCntl | (0x7u << 16))) {
                    return false;
                }
                waitedFcInt = true;
                break;
            }
            default:
                return false;
            }
        } else {
            return false;
        }
    }

    if (!stopped) return false;

    const bool fcEnabled = ((startCntl & ((1u << 16) | (1u << 18))) == ((1u << 16) | (1u << 18)));
    const bool fcBit16Or18Partial = ((startCntl & ((1u << 16) | (1u << 18))) != 0u) && !fcEnabled;
    if (fcBit16Or18Partial) return false;
    if (fcEnabled && !fcRegsSeen) return false;
    if (fcRegsSeen && !fcEnabled) return false;
    constexpr uint32_t kFcRgb8 = 1u | (1u << 5) | (0xFFu << 8);
    constexpr uint32_t kFcRgba8 = 1u | (1u << 4) | (0xFFu << 8);
    constexpr uint32_t kFcArgb8 = 1u | (1u << 4) | (1u << 5) | (0xFFu << 8);
    if (fcEnabled) {
        if (fcSps != kFcRgb8 && fcSps != kFcRgba8 && fcSps != kFcArgb8) return false;
    } else if (fcSps != kFcRgb8) {
        return false;
    }
    if (yTiling != uvTiling) return false;
    if ((addrMode == 0u && yTiling != 0u) || (addrMode == 0x5u && yTiling == 0u)) return false;

    const bool cropEnabled = (startCntl & (1u << 24)) != 0u;
    if (cropEnabled) {
        const uint32_t cx = roiStart & 0xFFFFu;
        const uint32_t cy = roiStart >> 16;
        const uint32_t cw = roiStride & 0xFFFFu;
        const uint32_t ch = roiStride >> 16;
        if ((cx & 15u) != 0u || (cy & 15u) != 0u || cw == 0u || ch == 0u ||
            (cw & 15u) != 0u || (ch & 15u) != 0u ||
            cx + cw > GARNET_JPEG5_MAX_DIM || cy + ch > GARNET_JPEG5_MAX_DIM) {
            return false;
        }
    } else {
        if (roiStart != 0u || roiStride != ((1u << 16) | 1u)) return false;
    }

    // Validate bitstream read BAR mapping.
    const uint64_t bsVa = (uint64_t{rdHi} << 32) | rdLo;
    const uint64_t bsBytes = uint64_t{rbWptr} << 2;
    if (bsVa == 0ull || (bsVa & 3ull) != 0ull || bsBytes == 0ull || bsBytes > GARNET_JPEG5_MAX_BITSTREAM_BYTES ||
        !mappings.read(mappings.context, bsVa, static_cast<uint32_t>(bsBytes))) {
        return false;
    }

    // Validate output write BAR, pitch bounds, and plane write mappings.
    const uint64_t wrVa = (uint64_t{wrHi} << 32) | wrLo;
    if (wrVa == 0ull || (wrVa & 255ull) != 0ull) return false;

    const uint64_t pitchBytes64 = fcEnabled ? uint64_t{pitchReg} : (uint64_t{pitchReg} << 4);
    const uint64_t uvPitchBytes64 = fcEnabled ? uint64_t{uvPitchReg} : (uint64_t{uvPitchReg} << 4);
    if (pitchBytes64 == 0ull || pitchBytes64 > GARNET_JPEG5_MAX_PITCH || (pitchBytes64 & 255ull) != 0ull) {
        return false;
    }
    if (uvPitchBytes64 > GARNET_JPEG5_MAX_PITCH || (uvPitchBytes64 & 255ull) != 0ull) return false;
    if (fcEnabled && (uvPitchBytes64 != 0ull || chromaBase != 0u || chromaVBase != 0u)) return false;

    // Require at least one MCU row (16 lines) writable per active plane and check offset ordering/overflow.
    const uint32_t minLumaCheck = static_cast<uint32_t>(pitchBytes64 * 16ull);
    if (uint64_t{lumaBase} > GARNET_JPEG5_MAX_OUTPUT_BYTES ||
        wrVa > UINT64_MAX - lumaBase ||
        !mappings.write(mappings.context, wrVa + lumaBase, minLumaCheck)) {
        return false;
    }
    if (uvPitchBytes64 != 0ull) {
        if (chromaBase <= lumaBase || chromaBase > GARNET_JPEG5_MAX_OUTPUT_BYTES) return false;
        const uint32_t minUvCheck = static_cast<uint32_t>(uvPitchBytes64 * 8ull);
        if (wrVa > UINT64_MAX - chromaBase ||
            !mappings.write(mappings.context, wrVa + chromaBase, minUvCheck)) {
            return false;
        }
        if (chromaVBase != 0u) {
            if (chromaVBase <= chromaBase || chromaVBase > GARNET_JPEG5_MAX_OUTPUT_BYTES ||
                wrVa > UINT64_MAX - chromaVBase ||
                !mappings.write(mappings.context, wrVa + chromaVBase, minUvCheck)) {
                return false;
            }
        }
    } else if (chromaBase != 0u || chromaVBase != 0u) {
        return false;
    }

    if (summaryOut) {
        summaryOut->bitstreamVa = bsVa;
        summaryOut->bitstreamBytes = static_cast<uint32_t>(bsBytes);
        summaryOut->outputVa = wrVa;
        summaryOut->lumaOffset = lumaBase;
        summaryOut->chromaOffset = chromaBase;
        summaryOut->chromaVOffset = chromaVBase;
        summaryOut->pitchBytes = static_cast<uint32_t>(pitchBytes64);
        summaryOut->uvPitchBytes = static_cast<uint32_t>(uvPitchBytes64);
        summaryOut->fcEnabled = fcEnabled;
        summaryOut->cropEnabled = cropEnabled;
    }
    return true;
}

size_t stage_jpeg5_ib(const amdgpu::vcn5::IbRange &range,
                      uint32_t *dstWords, size_t capacity,
                      const amdgpu::vcn5::IbMappings &mappings,
                      JpegIbSummary *summaryOut) {
    if (!dstWords || !mappings.readIb || (range.bytes & 7u) != 0u || range.bytes == 0u) return 0;
    const size_t dwords = range.bytes / sizeof(uint32_t);
    if (dwords < GARNET_JPEG5_MIN_IB_DWORDS || dwords > GARNET_JPEG5_MAX_IB_DWORDS || dwords > capacity) {
        return 0;
    }
    if (!mappings.readIb(mappings.context, range.address, range.bytes, dstWords)) {
        memset(dstWords, 0, dwords * sizeof(uint32_t));
        return 0;
    }
    if (!validate_jpeg5_ib(dstWords, dwords, mappings, summaryOut)) {
        memset(dstWords, 0, dwords * sizeof(uint32_t));
        return 0;
    }
    return dwords;
}

size_t pad_jpeg5_ib(uint32_t *words, size_t dwords, size_t capacity) {
    if (!words || dwords == 0u || (dwords & 1u) != 0u) return 0u;
    const size_t padded = (dwords + GARNET_JPEG5_IB_ALIGN_DWORDS - 1u) & ~size_t{GARNET_JPEG5_IB_ALIGN_DWORDS - 1u};
    if (padded > capacity) return 0u;
    JpegRingPackets pad(words + dwords, padded - dwords);
    return pad.padTo(padded - dwords) ? padded : 0u;
}

bool build_jpeg5_ring_submission(uint32_t dataVmid, uint64_t ibMc, uint32_t ibDwords, uint64_t ringMc,
                                 uint64_t fenceMc, uint32_t seq,
                                 uint32_t (&outBlock)[GARNET_JPEG5_SUBMIT_BLOCK_DWORDS]) {
    memset(outBlock, 0, sizeof(outBlock));
    JpegRingPackets pkts(outBlock, GARNET_JPEG5_SUBMIT_BLOCK_DWORDS);
    return pkts.mmhubAwake(true) &&
           pkts.indirectBuffer(dataVmid, ibMc, ibDwords, ringMc) &&
           pkts.fence(fenceMc, seq) &&
           pkts.mmhubAwake(false) &&
           pkts.padTo(GARNET_JPEG5_SUBMIT_BLOCK_DWORDS);
}

bool build_jpeg5_fence_probe(uint64_t fenceMc, uint32_t seq,
                             uint32_t (&outBlock)[GARNET_JPEG5_SUBMIT_BLOCK_DWORDS]) {
    memset(outBlock, 0, sizeof(outBlock));
    JpegRingPackets pkts(outBlock, GARNET_JPEG5_SUBMIT_BLOCK_DWORDS);
    return pkts.fence(fenceMc, seq) && pkts.padTo(GARNET_JPEG5_SUBMIT_BLOCK_DWORDS);
}

} // namespace amdgpu::jpeg5
