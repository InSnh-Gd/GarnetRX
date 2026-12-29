// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_gamma_test.cpp: Host ASan+UBSan verification suite for DCN 4.1
// hardware gamma (MPCC_OGAM) and post-CSC (CM_POST_CSC) engine.

#include "../src/dcn/dcn41_gamma_hw.hpp"
#include "../src/dcn/dcn41_gamma_pure.h"

extern "C" {
#include "../../dcn41/dcn41_allow.h"
#include "../../dcn41/dcn41_allow_ranges.h"
}

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

int gChecks = 0;
int gFailures = 0;

void check(bool cond, const char *msg, int line) {
    gChecks++;
    if (!cond) {
        gFailures++;
        std::fprintf(stderr, "FAIL [line %d]: %s\n", line, msg);
    }
}

#define EXPECT(cond, msg) check((cond), (msg), __LINE__)

struct WriteRecord {
    uint32_t segIdx;
    uint32_t regOff;
    uint32_t absAddr;
    uint32_t val;
};

struct MockDcnHw {
    struct dcn41_allow_state allow {};
    std::unordered_map<uint32_t, uint32_t> regs;
    std::vector<WriteRecord> writes;
    uint32_t allowRefusals { 0u };
    uint32_t readCount { 0u };
    bool failWrites { false };

    // Captured LUT SRAM per pipe, bank (0=A, 1=B), channel (0=R, 1=G, 2=B), index (0..511)
    uint32_t lutRam[4][2][3][512] {};
    bool lutWritten[4][2][3][512] {};
    uint32_t lutIndex[4] {};
    uint32_t lutCtrl[4] {};
    uint32_t memPwrReadsAfterWrite[4] {};
    bool memPwrWritten[4] {};

    MockDcnHw() {
        dcn41_allow_init(&allow, dcn41_allow_expected_segs, DCN41_ALLOW_BAR5_DWORDS);
    }

    static uint32_t segBase(uint32_t segIdx) {
        return (segIdx < 5u) ? dcn41_allow_expected_segs[segIdx] : 0u;
    }

    void resetHardwareRegs() {
        regs.clear();
        std::memset(lutRam, 0, sizeof(lutRam));
        std::memset(lutWritten, 0, sizeof(lutWritten));
        std::memset(lutIndex, 0, sizeof(lutIndex));
        std::memset(lutCtrl, 0, sizeof(lutCtrl));
        std::memset(memPwrReadsAfterWrite, 0, sizeof(memPwrReadsAfterWrite));
        std::memset(memPwrWritten, 0, sizeof(memPwrWritten));
    }

    void clearWriteLog() {
        writes.clear();
        readCount = 0u;
    }

    // Simulate hardware VUpdate latching pending MPCC_OGAM_MODE/SELECT and CM_POST_CSC_MODE
    // into *_CURRENT status bits.
    void latchVUpdate() {
        for (uint32_t pipe = 0u; pipe < DCN41_GAMMA_MAX_PIPES; ++pipe) {
            const uint32_t ogamAbs =
                segBase(DCN41_GAMMA_SEG3_IDX) + dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_CONTROL);
            auto it = regs.find(ogamAbs);
            if (it != regs.end()) {
                const uint32_t v = it->second;
                const uint32_t mode = (v & DCN41_MPCC_OGAM_MODE_MASK) >> DCN41_MPCC_OGAM_MODE_SHIFT;
                const uint32_t sel = (v & DCN41_MPCC_OGAM_SELECT_MASK) >> DCN41_MPCC_OGAM_SELECT_SHIFT;
                const uint32_t updated =
                    (v & ~(DCN41_MPCC_OGAM_MODE_CURRENT_MASK | DCN41_MPCC_OGAM_SELECT_CURRENT_MASK)) |
                    (mode << DCN41_MPCC_OGAM_MODE_CURRENT_SHIFT) |
                    (sel << DCN41_MPCC_OGAM_SELECT_CURRENT_SHIFT);
                it->second = updated;
            }

            const uint32_t cscAbs =
                segBase(DCN41_GAMMA_SEG2_IDX) + dcn41_cm_post_csc_off(pipe, DCN41_CM_POST_CSC_REL_CONTROL);
            auto cit = regs.find(cscAbs);
            if (cit != regs.end()) {
                const uint32_t v = cit->second;
                const uint32_t mode = (v & DCN41_CM_POST_CSC_MODE_MASK) >> DCN41_CM_POST_CSC_MODE_SHIFT;
                const uint32_t updated =
                    (v & ~DCN41_CM_POST_CSC_MODE_CURRENT_MASK) |
                    (mode << DCN41_CM_POST_CSC_MODE_CURRENT_SHIFT);
                cit->second = updated;
            }
        }
    }

    static uint32_t cbRead32(void *ctx, uint32_t segIdx, uint32_t regOff) {
        auto *self = static_cast<MockDcnHw *>(ctx);
        ++self->readCount;
        const uint32_t absAddr = segBase(segIdx) + regOff;
        if (segIdx == DCN41_GAMMA_SEG3_IDX) {
            for (uint32_t pipe = 0u; pipe < DCN41_GAMMA_MAX_PIPES; ++pipe) {
                if (regOff == dcn41_mpcc_mem_pwr_ctrl_off(pipe) && self->memPwrWritten[pipe]) {
                    self->memPwrReadsAfterWrite[pipe]++;
                }
            }
        }
        auto it = self->regs.find(absAddr);
        return (it != self->regs.end()) ? it->second : 0u;
    }

    static bool cbWrite32(void *ctx, uint32_t segIdx, uint32_t regOff, uint32_t val) {
        auto *self = static_cast<MockDcnHw *>(ctx);
        if (self->failWrites) {
            return false;
        }
        const uint32_t absAddr = segBase(segIdx) + regOff;
        if (!dcn41_allow_write(&self->allow, absAddr, val, "gamma-test")) {
            self->allowRefusals++;
            return false;
        }
        self->regs[absAddr] = val;
        self->writes.push_back({ segIdx, regOff, absAddr, val });

        if (segIdx == DCN41_GAMMA_SEG3_IDX) {
            for (uint32_t pipe = 0u; pipe < DCN41_GAMMA_MAX_PIPES; ++pipe) {
                if (regOff == dcn41_mpcc_mem_pwr_ctrl_off(pipe)) {
                    self->memPwrWritten[pipe] = true;
                    self->memPwrReadsAfterWrite[pipe] = 0u;
                }
                const uint32_t idxOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_LUT_INDEX);
                const uint32_t dataOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_LUT_DATA);
                const uint32_t ctrlOff = dcn41_mpcc_ogam_off(pipe, DCN41_MPCC_OGAM_REL_LUT_CONTROL);
                if (regOff == idxOff) {
                    self->lutIndex[pipe] = val & DCN41_MPCC_OGAM_LUT_INDEX_MASK;
                } else if (regOff == ctrlOff) {
                    self->lutCtrl[pipe] = val;
                } else if (regOff == dataOff) {
                    const uint32_t bank = (self->lutCtrl[pipe] >> DCN41_MPCC_OGAM_LUT_HOST_SEL_SHIFT) & 1u;
                    const uint32_t mask = self->lutCtrl[pipe] & DCN41_MPCC_OGAM_LUT_WRITE_MASK_ALL;
                    const uint32_t idx = self->lutIndex[pipe];
                    if (idx < 512u) {
                        if (mask & DCN41_MPCC_OGAM_LUT_WRITE_MASK_R) {
                            self->lutRam[pipe][bank][0][idx] = val;
                            self->lutWritten[pipe][bank][0][idx] = true;
                        }
                        if (mask & DCN41_MPCC_OGAM_LUT_WRITE_MASK_G) {
                            self->lutRam[pipe][bank][1][idx] = val;
                            self->lutWritten[pipe][bank][1][idx] = true;
                        }
                        if (mask & DCN41_MPCC_OGAM_LUT_WRITE_MASK_B) {
                            self->lutRam[pipe][bank][2][idx] = val;
                            self->lutWritten[pipe][bank][2][idx] = true;
                        }
                    }
                    self->lutIndex[pipe] = (idx + 1u) & DCN41_MPCC_OGAM_LUT_INDEX_MASK;
                }
            }
        }
        return true;
    }

    garnet::dcn::GammaMmioOps ops() {
        return { &cbRead32, &cbWrite32, this };
    }
};

void assertAllActiveRegionKnotsWritten(const MockDcnHw &hw, uint32_t pipe, uint8_t bank) {
    uint32_t maxKnot = 0u;
    uint32_t totalSegs = 0u;
    for (uint32_t r = 0u; r < DCN41_GAMMA_ACTIVE_REGIONS; ++r) {
        const uint32_t pair = r / 2u;
        const uint32_t regOff =
            dcn41_mpcc_ogam_bank_off(pipe, bank, DCN41_MPCC_OGAM_BANK_REGION_0_1 + pair);
        const uint32_t absAddr = MockDcnHw::segBase(DCN41_GAMMA_SEG3_IDX) + regOff;
        auto it = hw.regs.find(absAddr);
        EXPECT(it != hw.regs.end(), "active REGION register was written");
        if (it == hw.regs.end()) return;
        const uint32_t v = it->second;
        const uint32_t off = ((r & 1u) == 0u) ? ((v >> DCN41_MPCC_OGAM_REG_EVEN_OFF_SHIFT) & 0x1ffu)
                                              : ((v >> DCN41_MPCC_OGAM_REG_ODD_OFF_SHIFT) & 0x1ffu);
        const uint32_t log2Seg = ((r & 1u) == 0u) ? ((v >> DCN41_MPCC_OGAM_REG_EVEN_SEG_SHIFT) & 0x7u)
                                                  : ((v >> DCN41_MPCC_OGAM_REG_ODD_SEG_SHIFT) & 0x7u);
        const uint32_t segs = 1u << log2Seg;
        totalSegs += segs;
        for (uint32_t k = off; k <= off + segs; ++k) {
            EXPECT(k < DCN41_GAMMA_PWL_ENTRIES, "region knot index strictly < 256 (never reads LUT[256])");
            if (k < DCN41_GAMMA_PWL_ENTRIES) {
                EXPECT(hw.lutWritten[pipe][bank][0][k] &&
                       hw.lutWritten[pipe][bank][1][k] &&
                       hw.lutWritten[pipe][bank][2][k],
                       "every knot referenced by active region is written for R/G/B");
                if (k > maxKnot) maxKnot = k;
            }
        }
    }
    EXPECT(totalSegs == 255u, "8 active exponential regions span 255 segments ([1/256, 1.0])");
    EXPECT(maxKnot == 255u, "highest referenced knot is exact LUT[255]");
    EXPECT(!hw.lutWritten[pipe][bank][0][256], "LUT[256] is never accessed or overwritten");
}

void testCustomFloatE6M12AndE6M10() {
    // Exact AMD DCN custom float E6M12 (18-bit, bias 31) vectors
    EXPECT(dcn41_gamma_q24_to_e6m12(0u) == 0x00000u, "E6M12(0.0) == 0x00000");
    EXPECT(dcn41_gamma_q24_to_e6m12(1ull << 16) == 0x17000u, "E6M12(2^-8) == 0x17000");
    EXPECT(dcn41_gamma_q24_to_e6m12(1ull << 23) == 0x1e000u, "E6M12(0.5) == 0x1E000");
    EXPECT(dcn41_gamma_q24_to_e6m12(3ull << 22) == 0x1e800u, "E6M12(0.75) == 0x1E800");
    EXPECT(dcn41_gamma_q24_to_e6m12(1ull << 24) == 0x1f000u, "E6M12(1.0) == 0x1F000");
    EXPECT(dcn41_gamma_q24_to_e6m12(1ull << 25) == 0x20000u, "E6M12(2.0) == 0x20000");
    EXPECT(dcn41_gamma_q24_to_e6m12(1ull << 32) == 0x27000u, "E6M12(256.0) == 0x27000");
    EXPECT(dcn41_gamma_q24_to_e6m12(1ull << 60) == 0x3ffffu, "E6M12(overflow) saturates to 0x3FFFF");

    // u16 normalized helpers
    EXPECT(dcn41_gamma_u16_to_e6m12(0u) == 0x00000u, "u16_to_e6m12(0) == 0x00000");
    EXPECT(dcn41_gamma_u16_to_e6m12(65535u) == 0x1f000u, "u16_to_e6m12(65535) == 0x1F000");

    // Exact AMD DCN custom float E6M10 (16-bit, bias 31) vectors
    EXPECT(dcn41_gamma_q24_to_e6m10(0u) == 0x0000u, "E6M10(0.0) == 0x0000");
    EXPECT(dcn41_gamma_q24_to_e6m10(1ull << 23) == 0x7800u, "E6M10(0.5) == 0x7800");
    EXPECT(dcn41_gamma_q24_to_e6m10(1ull << 24) == 0x7c00u, "E6M10(1.0) == 0x7C00");

    // Verify LUT_CONTROL uses CONFIG_MODE=0 (base-only adjacent-entry mode)
    const uint32_t lutCtlA = dcn41_gamma_make_lut_control(0u, DCN41_MPCC_OGAM_LUT_WRITE_MASK_ALL);
    const uint32_t lutCtlB = dcn41_gamma_make_lut_control(1u, DCN41_MPCC_OGAM_LUT_WRITE_MASK_R);
    EXPECT((lutCtlA & (1u << DCN41_MPCC_OGAM_LUT_CONFIG_MODE_SHIFT)) == 0u, "LUT_CONTROL RAMA CONFIG_MODE == 0");
    EXPECT((lutCtlB & (1u << DCN41_MPCC_OGAM_LUT_CONFIG_MODE_SHIFT)) == 0u, "LUT_CONTROL RAMB CONFIG_MODE == 0");
    EXPECT(lutCtlA == 0x00000007u, "LUT_CONTROL RAMA ALL == 0x07");
    EXPECT(lutCtlB == 0x00000044u, "LUT_CONTROL RAMB R == 0x44");
}

void testRegisterOffsetsAndAllowlist() {
    static const uint32_t kExpectedOgamCtrl[4] = { 0x907eu, 0x90dcu, 0x913au, 0x9198u };
    static const uint32_t kExpectedMemPwr[4]   = { 0x900du, 0x9022u, 0x9037u, 0x904cu };
    static const uint32_t kExpectedCscCtrl[4]  = { 0x4228u, 0x4393u, 0x44feu, 0x4669u };

    struct dcn41_allow_state allow {};
    dcn41_allow_init(&allow, dcn41_allow_expected_segs, DCN41_ALLOW_BAR5_DWORDS);

    for (uint32_t p = 0u; p < DCN41_GAMMA_MAX_PIPES; ++p) {
        const uint32_t ogamAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL);
        const uint32_t pwrAbs  = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_mem_pwr_ctrl_off(p);
        const uint32_t cscAbs  = DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(p, DCN41_CM_POST_CSC_REL_CONTROL);
        EXPECT(ogamAbs == kExpectedOgamCtrl[p], "MPCC_OGAM_CONTROL abs offset matches DCN 4.1.0");
        EXPECT(pwrAbs == kExpectedMemPwr[p], "MPCC_MEM_PWR_CTRL abs offset matches DCN 4.1.0");
        EXPECT(cscAbs == kExpectedCscCtrl[p], "CM_POST_CSC_CONTROL abs offset matches DCN 4.1.0");

        EXPECT(dcn41_allow_write(&allow, pwrAbs, 0u, "off-chk"), "MPCC_MEM_PWR_CTRL allowed");
        for (uint32_t rel = 0u; rel <= 0x49u; ++rel) {
            const uint32_t a = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, rel);
            EXPECT(dcn41_allow_write(&allow, a, 0u, "ogam-span"), "MPCC_OGAM register in allowlist");
        }
        for (uint32_t rel = 0u; rel <= 0x0cu; ++rel) {
            const uint32_t a = DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(p, rel);
            EXPECT(dcn41_allow_write(&allow, a, 0u, "csc-span"), "CM_POST_CSC register in allowlist");
        }
    }
}

void testInvalidArgsFailClosed() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t dummy[16] = {};
    dcn41_clut_entry_t clut[256] = {};
    dcn41_csc_matrix_q16_t mat = {};

    EXPECT(ctl.applyGammaTable(4u, 3u, 16u, 16u, dummy) == DCN41_GAMMA_ERR_BAD_PIPE, "pipe 4 rejected");
    EXPECT(ctl.applyGammaTable(0u, 3u, 16u, 16u, nullptr) == DCN41_GAMMA_ERR_NULL, "NULL data rejected");
    EXPECT(ctl.applyGammaTable(0u, 0u, 16u, 16u, dummy) == DCN41_GAMMA_ERR_BAD_CHANNELS, "0 channels rejected");
    EXPECT(ctl.applyGammaTable(0u, 2u, 16u, 16u, dummy) == DCN41_GAMMA_ERR_BAD_CHANNELS, "2 channels rejected");
    EXPECT(ctl.applyGammaTable(0u, 4u, 16u, 16u, dummy) == DCN41_GAMMA_ERR_BAD_CHANNELS, "4 channels rejected");
    EXPECT(ctl.applyGammaTable(0u, 1u, 1u, 16u, dummy) == DCN41_GAMMA_ERR_BAD_COUNT, "count 1 rejected");
    EXPECT(ctl.applyGammaTable(0u, 1u, 1025u, 16u, dummy) == DCN41_GAMMA_ERR_BAD_COUNT, "count 1025 rejected");
    EXPECT(ctl.applyGammaTable(0u, 1u, 16u, 0u, dummy) == DCN41_GAMMA_ERR_BAD_WIDTH, "width 0 rejected");
    EXPECT(ctl.applyGammaTable(0u, 1u, 16u, 14u, dummy) == DCN41_GAMMA_ERR_BAD_WIDTH, "width 14 rejected");
    EXPECT(ctl.applyGammaTable(0u, 1u, 16u, 32u, dummy) == DCN41_GAMMA_ERR_BAD_WIDTH, "width 32 rejected");

    EXPECT(ctl.applyClut(4u, clut, 256u) == DCN41_GAMMA_ERR_BAD_PIPE, "CLUT pipe 4 rejected");
    EXPECT(ctl.applyClut(0u, nullptr, 256u) == DCN41_GAMMA_ERR_NULL, "CLUT NULL rejected");
    EXPECT(ctl.applyClut(0u, clut, 128u) == DCN41_GAMMA_ERR_BAD_COUNT, "CLUT count 128 rejected");
    EXPECT(ctl.applyClut(0u, clut, 257u) == DCN41_GAMMA_ERR_BAD_COUNT, "CLUT count 257 rejected");

    EXPECT(ctl.applyPostCsc(4u, &mat) == DCN41_GAMMA_ERR_BAD_PIPE, "CSC pipe 4 rejected");
    EXPECT(ctl.applyPostCsc(0u, nullptr) == DCN41_GAMMA_ERR_NULL, "CSC NULL rejected");
    EXPECT(ctl.setHdr10Active(4u, true) == DCN41_GAMMA_ERR_BAD_PIPE, "HDR10 pipe 4 rejected");
    EXPECT(ctl.restorePipeAfterResume(4u) == DCN41_GAMMA_ERR_BAD_PIPE, "S3 restore pipe 4 rejected");

    EXPECT(hw.writes.empty(), "zero MMIO writes on invalid arguments");
}

void testWidthsChannelsAndIdentityBypass() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    // 1) 8-bit 1-channel identity (256 entries) -> BYPASS in 1 MMIO write
    uint8_t id8[256];
    for (uint32_t i = 0u; i < 256u; ++i) id8[i] = static_cast<uint8_t>(i);
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(0u, 1u, 256u, 8u, id8) == DCN41_GAMMA_OK, "8-bit 1ch identity ok");
    EXPECT(hw.writes.size() == 1u && hw.writes[0].val == DCN41_MPCC_OGAM_MODE_BYPASS,
           "identity bypass emits exactly 1 MMIO write with MPCC_OGAM_MODE=BYPASS");

    // 2) 10-bit 3-channel identity (1024 entries) -> BYPASS
    std::vector<uint16_t> id10(3u * 1024u);
    for (uint32_t c = 0u; c < 3u; ++c) {
        for (uint32_t i = 0u; i < 1024u; ++i) {
            id10[c * 1024u + i] = static_cast<uint16_t>(i);
        }
    }
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(1u, 3u, 1024u, 10u, id10.data()) == DCN41_GAMMA_OK, "10-bit 3ch 1024 identity ok");
    EXPECT(hw.writes.size() == 1u && hw.writes[0].val == 0u, "10-bit 1024 identity uses BYPASS");

    // 3) 12-bit 1-channel identity (512 entries) -> BYPASS
    std::vector<uint16_t> id12(512u);
    for (uint32_t i = 0u; i < 512u; ++i) {
        id12[i] = static_cast<uint16_t>((i * 4095u + 255u) / 511u);
    }
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(2u, 1u, 512u, 12u, id12.data()) == DCN41_GAMMA_OK, "12-bit 1ch 512 identity ok");
    EXPECT(hw.writes.size() == 1u && hw.writes[0].val == 0u, "12-bit 512 identity uses BYPASS");

    // 4) 16-bit 3-channel 2-entry linear ramp (min dataCount=2) -> BYPASS
    uint16_t id16_2[6] = { 0u, 65535u, 0u, 65535u, 0u, 65535u };
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(3u, 3u, 2u, 16u, id16_2) == DCN41_GAMMA_OK, "16-bit 3ch 2-entry identity ok");
    EXPECT(hw.writes.size() == 1u && hw.writes[0].val == 0u, "16-bit 2-entry identity uses BYPASS");

    // 5) 16-bit 1-channel half-scale linear ramp -> single-pass 256-knot E6M12 write
    uint16_t dim16[256];
    for (uint32_t i = 0u; i < 256u; ++i) {
        dim16[i] = static_cast<uint16_t>((i * 257u + 1u) / 2u);
    }
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(0u, 1u, 256u, 16u, dim16) == DCN41_GAMMA_OK, "16-bit 1ch curve ok");
    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState ok");
    EXPECT(!st.last_pwl.is_identity && st.last_pwl.channels_identical, "1ch non-identity detected");
    EXPECT(st.last_pwl.start_cntl[0] == DCN41_E6M12_INV_256, "START_CNTL = E6M12(2^-8) with START_SEGMENT=0");
    EXPECT(st.last_pwl.end_cntl2[0] == DCN41_E6M10_ONE, "END_CNTL2 = E6M10(1.0) | (0 << 16)");
    EXPECT(hw.lutRam[0][0][0][255] == DCN41_E6M12_HALF &&
               hw.lutRam[0][0][1][255] == DCN41_E6M12_HALF &&
               hw.lutRam[0][0][2][255] == DCN41_E6M12_HALF,
           "1ch half-scale endpoint encodes to exact E6M12(0.5) = 0x1E000");
    EXPECT(hw.memPwrReadsAfterWrite[0] >= 2u, "2 SRAM wake-up readbacks emitted after MEM_PWR_DIS=1");
    assertAllActiveRegionKnotsWritten(hw, 0u, 0u);
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals");
}

void testNightShiftAndPingPong() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    // Build 1024-entry 16-bit Night Shift warm tint curves
    std::vector<uint16_t> warm1(3u * 1024u);
    std::vector<uint16_t> warm2(3u * 1024u);
    for (uint32_t i = 0u; i < 1024u; ++i) {
        const uint32_t lin = (i * 65535u + 511u) / 1023u;
        warm1[0u * 1024u + i] = static_cast<uint16_t>(lin);
        warm1[1u * 1024u + i] = static_cast<uint16_t>((lin * 85u) / 100u);
        warm1[2u * 1024u + i] = static_cast<uint16_t>((lin * 60u) / 100u);

        warm2[0u * 1024u + i] = static_cast<uint16_t>(lin);
        warm2[1u * 1024u + i] = static_cast<uint16_t>((lin * 78u) / 100u);
        warm2[2u * 1024u + i] = static_cast<uint16_t>((lin * 48u) / 100u);
    }

    const uint32_t expG1 = dcn41_gamma_u16_to_e6m12(static_cast<uint16_t>((65535u * 85u) / 100u));
    const uint32_t expB1 = dcn41_gamma_u16_to_e6m12(static_cast<uint16_t>((65535u * 60u) / 100u));
    const uint32_t expB2 = dcn41_gamma_u16_to_e6m12(static_cast<uint16_t>((65535u * 48u) / 100u));

    // First Night Shift update: hardware starts in bypass -> targets RAM A (bank 0)
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(0u, 3u, 1024u, 16u, warm1.data()) == DCN41_GAMMA_OK, "Night Shift #1 ok");
    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState pipe 0");
    EXPECT(!st.last_pwl.is_identity, "Night Shift is not identity");
    EXPECT(!st.last_pwl.channels_identical, "Night Shift channels differ");
    EXPECT(st.active_ogam_bank == 0u, "First update selects RAM A (0)");
    EXPECT(hw.lutRam[0][0][0][255] == DCN41_E6M12_ONE, "RAM A R[255] = E6M12(1.0) = 0x1F000");
    EXPECT(hw.lutRam[0][0][1][255] == expG1, "RAM A G[255] = E6M12(0.85)");
    EXPECT(hw.lutRam[0][0][2][255] == expB1, "RAM A B[255] = E6M12(0.60)");
    assertAllActiveRegionKnotsWritten(hw, 0u, 0u);
    const uint32_t ctrlAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(0u, DCN41_MPCC_OGAM_REL_CONTROL);
    EXPECT(hw.regs[ctrlAbs] == dcn41_gamma_make_ogam_control(false, 0u), "CONTROL selects RAM A");

    // Latch VUpdate -> hardware reports MODE_CURRENT=2, SELECT_CURRENT=0
    hw.latchVUpdate();

    // Second Night Shift update -> MUST program inactive RAM B (bank 1) without touching RAM A!
    hw.clearWriteLog();
    EXPECT(ctl.applyGammaTable(0u, 3u, 1024u, 16u, warm2.data()) == DCN41_GAMMA_OK, "Night Shift #2 ok");
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState after #2");
    EXPECT(st.active_ogam_bank == 1u, "Second update ping-pongs to RAM B (1)");
    EXPECT(hw.lutRam[0][1][2][255] == expB2, "RAM B B[255] = E6M12(0.48)");
    EXPECT(hw.lutRam[0][0][2][255] == expB1, "Live RAM A untouched during RAM B write");
    assertAllActiveRegionKnotsWritten(hw, 0u, 1u);

    // Latch VUpdate -> hardware reports MODE_CURRENT=2, SELECT_CURRENT=1
    hw.latchVUpdate();

    // Third update -> ping-pongs back to RAM A (bank 0)
    EXPECT(ctl.applyGammaTable(0u, 3u, 1024u, 16u, warm1.data()) == DCN41_GAMMA_OK, "Night Shift #3 ok");
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState after #3");
    EXPECT(st.active_ogam_bank == 0u, "Third update ping-pongs back to RAM A (0)");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals across ping-pong");
}

void testClutAndPostCsc() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    dcn41_clut_entry_t clut[256];
    for (uint32_t i = 0u; i < 256u; ++i) {
        clut[i].index = static_cast<uint16_t>(i);
        clut[i].red   = static_cast<uint16_t>((i * 257u * 90u) / 100u);
        clut[i].green = static_cast<uint16_t>((i * 257u * 95u) / 100u);
        clut[i].blue  = static_cast<uint16_t>(i * 257u);
    }
    const uint32_t expClutR = dcn41_gamma_u16_to_e6m12(static_cast<uint16_t>((65535u * 90u) / 100u));
    EXPECT(ctl.applyClut(1u, clut, 256u) == DCN41_GAMMA_OK, "applyClut pipe 1 ok");
    EXPECT(hw.lutRam[1][0][0][255] == expClutR, "CLUT red endpoint E6M12 encoded");
    EXPECT(hw.lutRam[1][0][2][255] == DCN41_E6M12_ONE, "CLUT blue endpoint = E6M12(1.0) = 0x1F000");
    assertAllActiveRegionKnotsWritten(hw, 1u, 0u);

    // CM_POST_CSC identity -> BYPASS
    dcn41_csc_matrix_q16_t idMat = {};
    idMat.coeff[0] = DCN41_CSC_Q16_ONE;
    idMat.coeff[5] = DCN41_CSC_Q16_ONE;
    idMat.coeff[10] = DCN41_CSC_Q16_ONE;
    hw.clearWriteLog();
    EXPECT(ctl.applyPostCsc(2u, &idMat) == DCN41_GAMMA_OK, "CSC identity ok");
    EXPECT(hw.writes.size() == 1u && hw.writes[0].val == DCN41_CM_POST_CSC_MODE_BYPASS,
           "CSC identity selects BYPASS");

    // CM_POST_CSC warm tint + negative off-diagonal + ping-pong
    dcn41_csc_matrix_q16_t warmMat = {};
    warmMat.coeff[0] = DCN41_CSC_Q16_ONE;            // 1.0 -> 0x2000
    warmMat.coeff[1] = -(DCN41_CSC_Q16_ONE / 2);     // -0.5 -> -4096 = 0xF000
    warmMat.coeff[5] = (DCN41_CSC_Q16_ONE * 3) / 4;  // 0.75 -> 0x1800
    warmMat.coeff[10] = DCN41_CSC_Q16_ONE / 2;       // 0.5 -> 0x1000
    EXPECT(ctl.applyPostCsc(2u, &warmMat) == DCN41_GAMMA_OK, "CSC warm #1 ok");
    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(2u, &st), "getPipeState pipe 2");
    EXPECT(st.active_csc_bank == 0u, "CSC #1 selects RAM A");
    EXPECT(st.last_csc.coeff_s3_13[0] == 0x2000, "S3.13 1.0 == 0x2000");
    EXPECT(st.last_csc.coeff_s3_13[1] == -4096, "S3.13 -0.5 == -4096");
    EXPECT(st.last_csc.coeff_s3_13[5] == 0x1800, "S3.13 0.75 == 0x1800");
    EXPECT(st.last_csc.coeff_s3_13[10] == 0x1000, "S3.13 0.5 == 0x1000");
    EXPECT(!st.last_csc.clamped, "in-range CSC not clamped");

    hw.latchVUpdate();
    warmMat.coeff[10] = DCN41_CSC_Q16_ONE / 4;
    EXPECT(ctl.applyPostCsc(2u, &warmMat) == DCN41_GAMMA_OK, "CSC warm #2 ok");
    EXPECT(ctl.getPipeState(2u, &st), "getPipeState pipe 2 after #2");
    EXPECT(st.active_csc_bank == 1u, "CSC #2 ping-pongs to RAM B");

    // Overflow & clamping safety under UBSan (INT32_MAX / INT32_MIN)
    dcn41_csc_matrix_q16_t extremeMat = {};
    extremeMat.coeff[0] = INT32_MAX;
    extremeMat.coeff[1] = INT32_MIN;
    extremeMat.coeff[5] = DCN41_CSC_Q16_ONE * 10;
    extremeMat.coeff[10] = -DCN41_CSC_Q16_ONE * 10;
    dcn41_csc_encoded_t enc {};
    EXPECT(dcn41_csc_encode_s3_13(&extremeMat, &enc) == DCN41_GAMMA_OK, "extreme CSC encodes without UB");
    EXPECT(enc.clamped, "extreme CSC marks clamped=true");
    EXPECT(enc.coeff_s3_13[0] == 32767 && enc.coeff_s3_13[5] == 32767, "positive overflow clamps to +32767");
    EXPECT(enc.coeff_s3_13[1] == -32768 && enc.coeff_s3_13[10] == -32768, "negative overflow clamps to -32768");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals for CLUT+CSC");
}

void testHdr10GuardAndS3Restore() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warm[3u * 256u];
    for (uint32_t i = 0u; i < 256u; ++i) {
        warm[0u * 256u + i] = static_cast<uint16_t>(i * 257u);
        warm[1u * 256u + i] = static_cast<uint16_t>((i * 257u * 80u) / 100u);
        warm[2u * 256u + i] = static_cast<uint16_t>((i * 257u * 55u) / 100u);
    }
    const uint32_t expB55 = dcn41_gamma_u16_to_e6m12(static_cast<uint16_t>((65535u * 55u) / 100u));
    const uint32_t expB40 = dcn41_gamma_u16_to_e6m12(static_cast<uint16_t>((65535u * 40u) / 100u));

    dcn41_csc_matrix_q16_t mat = {};
    mat.coeff[0] = DCN41_CSC_Q16_ONE;
    mat.coeff[5] = (DCN41_CSC_Q16_ONE * 9) / 10;
    mat.coeff[10] = (DCN41_CSC_Q16_ONE * 8) / 10;

    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK, "initial SDR LUT ok");
    EXPECT(ctl.applyPostCsc(0u, &mat) == DCN41_GAMMA_OK, "initial SDR CSC ok");
    hw.latchVUpdate();

    // Activate HDR10 PQ lock guard -> hardware forced to BYPASS, subsequent SDR writes refused!
    EXPECT(ctl.setHdr10Active(0u, true) == DCN41_GAMMA_OK, "entering HDR10 ok");
    const uint32_t ogamCtrlAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(0u, DCN41_MPCC_OGAM_REL_CONTROL);
    const uint32_t cscCtrlAbs  = DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(0u, DCN41_CM_POST_CSC_REL_CONTROL);
    EXPECT(hw.regs[ogamCtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS, "HDR10 forces OGAM bypass");
    EXPECT(hw.regs[cscCtrlAbs] == DCN41_CM_POST_CSC_MODE_BYPASS, "HDR10 forces CSC bypass");

    hw.clearWriteLog();
    dcn41_clut_entry_t clut[256] = {};
    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, warm) == DCN41_GAMMA_ERR_HDR10_LOCKED,
           "HDR10 refuses setGammaTable");
    EXPECT(ctl.applyClut(0u, clut, 256u) == DCN41_GAMMA_ERR_HDR10_LOCKED,
           "HDR10 refuses setCLUT");
    EXPECT(ctl.applyPostCsc(0u, &mat) == DCN41_GAMMA_ERR_HDR10_LOCKED,
           "HDR10 refuses post-CSC");
    EXPECT(hw.writes.empty(), "zero MMIO writes while HDR10 locked");

    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState under HDR10");
    EXPECT(st.hdr10_active && st.hdr10_refusals == 3u, "3 HDR10 refusals counted");

    // S3 suspend & resume while HDR10 is active -> stays BYPASS!
    ctl.quiesceForS3(0u);
    hw.resetHardwareRegs();
    EXPECT(ctl.restorePipeAfterResume(0u) == DCN41_GAMMA_OK, "S3 resume under HDR10 ok");
    EXPECT(hw.regs[ogamCtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS, "S3 resume keeps HDR10 OGAM bypass");

    // Leave HDR10 -> preserved SDR Night Shift LUT & CSC cleanly restored!
    EXPECT(ctl.setHdr10Active(0u, false) == DCN41_GAMMA_OK, "exiting HDR10 restores SDR");
    EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "SDR OGAM re-enabled after leaving HDR10");
    EXPECT(hw.lutRam[0][0][2][255] == expB55, "preserved Night Shift LUT restored");
    EXPECT((hw.regs[cscCtrlAbs] & DCN41_CM_POST_CSC_MODE_MASK) != DCN41_CM_POST_CSC_MODE_BYPASS,
           "SDR CSC re-enabled after leaving HDR10");

    // S3 suspend in SDR: quiesce blocks MMIO, snapshots update, resume replays onto blank HW!
    ctl.quiesceAllForS3();
    hw.clearWriteLog();
    for (uint32_t i = 0u; i < 256u; ++i) {
        warm[2u * 256u + i] = static_cast<uint16_t>((i * 257u * 40u) / 100u);
    }
    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, warm) == DCN41_GAMMA_ERR_QUIESCED,
           "quiesced S3 returns QUIESCED while snapshotting");
    EXPECT(hw.writes.empty(), "zero MMIO writes while quiesced for S3");

    hw.resetHardwareRegs();
    EXPECT(ctl.restorePipeAfterResume(0u) == DCN41_GAMMA_OK, "S3 resume replays SDR snapshot");
    EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "S3 resume re-enables MPCC_OGAM");
    EXPECT(hw.lutRam[0][0][2][255] == expB40, "S3 resume restores latest snapshotted LUT");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals across HDR10+S3");
}

void testMultiPipeIsolationAndEdgeCases() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    // Subtle 1% blue reduction must NOT bypass as identity.
    uint16_t subtle[3u * 256u];
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>(i * 257u);
        subtle[0u * 256u + i] = v;
        subtle[1u * 256u + i] = v;
        subtle[2u * 256u + i] = static_cast<uint16_t>((v * 99u) / 100u);
    }
    EXPECT(ctl.applyGammaTable(1u, 3u, 256u, 16u, subtle) == DCN41_GAMMA_OK, "subtle 1% tint ok");
    dcn41_gamma_pipe_state_t st1 {};
    EXPECT(ctl.getPipeState(1u, &st1) && !st1.last_pwl.is_identity, "subtle 1% tint not bypassed");

    // Pipe 0 HDR10 lock does NOT affect Pipe 2 SDR updates.
    EXPECT(ctl.setHdr10Active(0u, true) == DCN41_GAMMA_OK, "lock pipe 0 HDR10");
    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, subtle) == DCN41_GAMMA_ERR_HDR10_LOCKED, "pipe 0 locked");
    EXPECT(ctl.applyGammaTable(2u, 3u, 256u, 16u, subtle) == DCN41_GAMMA_OK, "pipe 2 remains independent");

    // Steep step curve (257 entries -> x=1/256 hits index 1 exactly):
    // start_slope = (1.0 - 0.0) * 256 = E6M12(256.0) = 0x27000
    uint16_t steep[257];
    steep[0] = 0u;
    for (uint32_t i = 1u; i < 257u; ++i) steep[i] = 65535u;
    dcn41_gamma_pwl_t pwl {};
    EXPECT(dcn41_gamma_encode_table(1u, 257u, 16u, steep, &pwl) == DCN41_GAMMA_OK, "steep curve encodes");
    EXPECT(pwl.start_slope[0] == 0x27000u, "steep step slope encodes to E6M12(256.0) == 0x27000");

    // Hardware write failure propagates cleanly.
    hw.failWrites = true;
    EXPECT(ctl.applyGammaTable(3u, 3u, 256u, 16u, subtle) == DCN41_GAMMA_ERR_HW_WRITE_FAILED,
           "HW write failure propagates cleanly");
    hw.failWrites = false;
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals in edge cases");
}

void testGammaCapabilityContract() {
    EXPECT(DCN41_GAMMA_IOFB_HEADER_BYTES == 0u, "IOFramebuffer gamma table has no legacy header");
    EXPECT(DCN41_GAMMA_IOFB_ENTRY_COUNT == DCN41_GAMMA_PWL_ENTRIES,
           "published gamma entry count matches hardware PWL knots");
    EXPECT(DCN41_GAMMA_IOFB_WIDTH_BITS == 16u, "published gamma samples are raw 16-bit");
    EXPECT(DCN41_GAMMA_IOFB_PIXEL_FLAG == 0x00040000u,
           "published IOPixelInformation flag matches kFramebufferSupportsGammaCorrection");
    EXPECT(DCN41_GAMMA_IOFB_ENTRY_COUNT >= DCN41_GAMMA_LUT_MIN_INPUT &&
               DCN41_GAMMA_IOFB_ENTRY_COUNT <= DCN41_GAMMA_LUT_MAX_INPUT,
           "published gamma entry count is accepted by the encoder");

    uint16_t table[3u * DCN41_GAMMA_IOFB_ENTRY_COUNT];
    for (uint32_t c = 0u; c < 3u; ++c) {
        for (uint32_t i = 0u; i < DCN41_GAMMA_IOFB_ENTRY_COUNT; ++i) {
            table[c * DCN41_GAMMA_IOFB_ENTRY_COUNT + i] =
                static_cast<uint16_t>((i * 65535u) / (DCN41_GAMMA_IOFB_ENTRY_COUNT - 1u));
        }
    }
    EXPECT(dcn41_gamma_validate_table(3u, DCN41_GAMMA_IOFB_ENTRY_COUNT,
                                      DCN41_GAMMA_IOFB_WIDTH_BITS, table) == DCN41_GAMMA_OK,
           "published IOFB gamma width/count are accepted by setGammaTable");

    dcn41_clut_entry_t clut[DCN41_GAMMA_IOFB_ENTRY_COUNT] = {};
    EXPECT(DCN41_GAMMA_IOFB_ENTRY_COUNT == DCN41_GAMMA_CLUT_ENTRIES,
           "published count also matches setCLUTWithEntries");
    EXPECT(dcn41_gamma_validate_clut(clut, DCN41_GAMMA_IOFB_ENTRY_COUNT) == DCN41_GAMMA_OK,
           "published count validates as a full CLUT");

    uint16_t black[3u * DCN41_GAMMA_IOFB_ENTRY_COUNT] = {};
    dcn41_gamma_pwl_t blackPwl {};
    EXPECT(dcn41_gamma_encode_table(3u, DCN41_GAMMA_IOFB_ENTRY_COUNT,
                                    DCN41_GAMMA_IOFB_WIDTH_BITS, black, &blackPwl) == DCN41_GAMMA_OK,
           "all-zero fade table encodes");
    EXPECT(dcn41_gamma_pwl_is_black(&blackPwl), "all-zero fade table detected as black");

    uint8_t black8[256] = {};
    dcn41_gamma_pwl_t black8Pwl {};
    EXPECT(dcn41_gamma_encode_table(1u, 256u, 8u, black8, &black8Pwl) == DCN41_GAMMA_OK,
           "8-bit all-zero table encodes");
    EXPECT(dcn41_gamma_pwl_is_black(&black8Pwl), "1-channel 8-bit fade table detected as black");

    std::vector<uint16_t> black10(3u * 1024u, 0u);
    dcn41_gamma_pwl_t black10Pwl {};
    EXPECT(dcn41_gamma_encode_table(3u, 1024u, 10u, black10.data(), &black10Pwl) == DCN41_GAMMA_OK,
           "10-bit all-zero table encodes");
    EXPECT(dcn41_gamma_pwl_is_black(&black10Pwl), "3-channel 10-bit fade table detected as black");
    black10[2u * 1024u + 1023u] = 1u;
    EXPECT(dcn41_gamma_encode_table(3u, 1024u, 10u, black10.data(), &black10Pwl) == DCN41_GAMMA_OK,
           "near-black table encodes");
    EXPECT(!dcn41_gamma_pwl_is_black(&black10Pwl),
           "a single non-zero output sample is not treated as a fade");

    dcn41_gamma_pwl_t identityPwl {};
    EXPECT(dcn41_gamma_encode_table(3u, DCN41_GAMMA_IOFB_ENTRY_COUNT,
                                    DCN41_GAMMA_IOFB_WIDTH_BITS, table, &identityPwl) == DCN41_GAMMA_OK,
           "identity table encodes");
    EXPECT(!dcn41_gamma_pwl_is_black(&identityPwl), "identity table is not black");

    dcn41_csc_encoded_t blackCsc {};
    EXPECT(dcn41_csc_is_black(&blackCsc), "all-zero post-CSC matrix detected as black");
    blackCsc.coeff_s3_13[10] = DCN41_CSC_S3_13_ONE;
    EXPECT(!dcn41_csc_is_black(&blackCsc), "non-zero post-CSC matrix is not black");
}

void testBlackFadeNeverRestored() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warm[3u * 256u];
    uint16_t black[3u * 256u] = {};
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>(i * 257u);
        warm[0u * 256u + i] = v;
        warm[1u * 256u + i] = static_cast<uint16_t>((v * 80u) / 100u);
        warm[2u * 256u + i] = static_cast<uint16_t>((v * 55u) / 100u);
    }

    const uint32_t ogamCtrlAbs = DCN41_GAMMA_SEG3_BASE +
                                 dcn41_mpcc_ogam_off(0u, DCN41_MPCC_OGAM_REL_CONTROL);
    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK,
           "non-black SDR gamma installed");
    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, black) == DCN41_GAMMA_OK,
           "fade-to-black table is still honored while connected");

    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState after fade to black");
    EXPECT(st.ogam_black && st.black_fades == 1u, "all-zero fade tracked as black");
    EXPECT(st.ogam_valid && !st.last_pwl.is_identity,
           "fade does not overwrite the last non-black SDR snapshot");
    EXPECT(st.last_pwl.end_cntl1[0] == dcn41_gamma_u16_to_e6m12(65535u),
           "retained SDR snapshot still ends at white");

    ctl.quiesceForS3(0u);
    hw.resetHardwareRegs();
    hw.clearWriteLog();
    EXPECT(ctl.restorePipeAfterResume(0u) == DCN41_GAMMA_OK,
           "S3/DPMS resume succeeds without replaying black");
    EXPECT(ctl.getPipeState(0u, &st), "getPipeState after resume");
    EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "resume restores the retained non-black SDR LUT");
    EXPECT(hw.lutRam[0][0][0][255] != 0u && hw.lutRam[0][0][2][255] != 0u,
           "resume programs non-zero RGB endpoints, never the all-zero fade");
    EXPECT(!st.ogam_black && st.s3_restores == 1u,
           "resume clears the fade state and counts the restore");

    // The CLUT path must apply the same rule: an all-zero CLUT is a fade, not a
    // replacement for the retained SDR snapshot.
    dcn41_clut_entry_t blackClut[256] = {};
    EXPECT(ctl.applyClut(0u, blackClut, 256u) == DCN41_GAMMA_OK,
           "all-zero CLUT fade still reaches hardware");
    EXPECT(ctl.getPipeState(0u, &st) && st.ogam_black && st.ogam_valid,
           "all-zero CLUT is tracked without invalidating the SDR snapshot");
    hw.resetHardwareRegs();
    EXPECT(ctl.resetForHpdReconnect(0u) == DCN41_GAMMA_OK,
           "reconnect after an all-zero CLUT succeeds");
    EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "reconnect after an all-zero CLUT restores the non-black LUT");
    EXPECT(hw.lutRam[0][0][0][255] != 0u && hw.lutRam[0][0][2][255] != 0u,
           "CLUT fade recovery never programs an all-zero endpoint");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals in black-fade recovery");
}

void testHpdReconnectResetsGamma() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warm[3u * 256u];
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>(i * 257u);
        warm[0u * 256u + i] = v;
        warm[1u * 256u + i] = static_cast<uint16_t>((v * 85u) / 100u);
        warm[2u * 256u + i] = static_cast<uint16_t>((v * 60u) / 100u);
    }

    dcn41_csc_matrix_q16_t mat = {};
    mat.coeff[0] = DCN41_CSC_Q16_ONE;
    mat.coeff[5] = (DCN41_CSC_Q16_ONE * 9) / 10;
    mat.coeff[10] = (DCN41_CSC_Q16_ONE * 8) / 10;

    EXPECT(ctl.applyGammaTable(1u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK,
           "pre-disconnect SDR gamma installed");
    EXPECT(ctl.applyPostCsc(1u, &mat) == DCN41_GAMMA_OK,
           "pre-disconnect SDR CSC installed");
    uint16_t black[3u * 256u] = {};
    EXPECT(ctl.applyGammaTable(1u, 3u, 256u, 16u, black) == DCN41_GAMMA_OK,
           "pre-disconnect fade-to-black applied");

    const uint32_t ogamCtrlAbs = DCN41_GAMMA_SEG3_BASE +
                                 dcn41_mpcc_ogam_off(1u, DCN41_MPCC_OGAM_REL_CONTROL);
    const uint32_t cscCtrlAbs = DCN41_GAMMA_SEG2_BASE +
                                dcn41_cm_post_csc_off(1u, DCN41_CM_POST_CSC_REL_CONTROL);

    hw.clearWriteLog();
    EXPECT(ctl.resetForHpdReconnect(1u) == DCN41_GAMMA_OK, "HPD reconnect reset succeeds");
    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(1u, &st), "getPipeState after HPD reset");
    EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "HPD reconnect restores the last non-black SDR LUT");
    EXPECT(hw.lutRam[1][0][0][255] != 0u && hw.lutRam[1][0][2][255] != 0u,
           "HPD reconnect never leaves the all-zero fade latched");
    EXPECT((hw.regs[cscCtrlAbs] & DCN41_CM_POST_CSC_MODE_MASK) != DCN41_CM_POST_CSC_MODE_BYPASS,
           "HPD reconnect restores the last valid SDR CSC");
    EXPECT(st.ogam_valid && st.csc_valid && !st.ogam_black,
           "HPD reconnect keeps valid snapshots and clears the fade state");
    EXPECT(st.hpd_resets == 1u, "HPD reset counted");

    hw.resetHardwareRegs();
    hw.clearWriteLog();
    EXPECT(ctl.restorePipeAfterResume(1u) == DCN41_GAMMA_OK,
           "post-reconnect resume keeps the valid SDR state");
    EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "post-reconnect resume re-applies the non-black LUT");
    EXPECT(hw.lutRam[1][0][2][255] != 0u,
           "post-reconnect resume never writes an all-zero LUT");

    // HPD while HDR10 is active must keep the PQ lock and still force BYPASS.
    EXPECT(ctl.applyGammaTable(2u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK,
           "HDR pipe SDR snapshot installed");
    EXPECT(ctl.setHdr10Active(2u, true) == DCN41_GAMMA_OK, "HDR10 active before reconnect");
    EXPECT(ctl.resetForHpdReconnect(2u) == DCN41_GAMMA_OK, "HPD reset while HDR10 active");
    EXPECT(ctl.getPipeState(2u, &st) && st.hdr10_active && st.hpd_resets == 1u,
           "HPD reset preserves HDR10 lock");
    const uint32_t ogam2CtrlAbs = DCN41_GAMMA_SEG3_BASE +
                                  dcn41_mpcc_ogam_off(2u, DCN41_MPCC_OGAM_REL_CONTROL);
    EXPECT(hw.regs[ogam2CtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS,
           "HDR10 reconnect leaves OGAM bypassed");
    EXPECT(ctl.applyGammaTable(2u, 3u, 256u, 16u, warm) == DCN41_GAMMA_ERR_HDR10_LOCKED,
           "HDR10 reconnect still refuses SDR gamma writes");

    // Exiting HDR10 restores the retained non-black SDR snapshot.
    hw.clearWriteLog();
    EXPECT(ctl.setHdr10Active(2u, false) == DCN41_GAMMA_OK, "leave HDR10 after reconnect");
    EXPECT((hw.regs[ogam2CtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "post-reconnect HDR exit restores the non-black SDR LUT");

    // With no non-black snapshot at all, reconnect must fall back to BYPASS.
    uint16_t blackOnly[3u * 256u] = {};
    EXPECT(ctl.applyGammaTable(3u, 3u, 256u, 16u, blackOnly) == DCN41_GAMMA_OK,
           "black-only pipe starts with a fade");
    hw.resetHardwareRegs();
    hw.clearWriteLog();
    EXPECT(ctl.resetForHpdReconnect(3u) == DCN41_GAMMA_OK,
           "black-only HPD reset succeeds");
    const uint32_t ogam3CtrlAbs = DCN41_GAMMA_SEG3_BASE +
                                  dcn41_mpcc_ogam_off(3u, DCN41_MPCC_OGAM_REL_CONTROL);
    EXPECT(hw.regs[ogam3CtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS,
           "black-only HPD reset leaves MPCC_OGAM in BYPASS");
    EXPECT(!hw.lutWritten[3][0][0][0] && !hw.lutWritten[3][1][2][255],
           "black-only HPD reset performs zero LUT SRAM writes");
    EXPECT(ctl.getPipeState(3u, &st) && !st.ogam_valid && !st.ogam_black,
           "black-only HPD reset keeps no restorable black snapshot");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals across HPD reset");
}

void testHdrExitNeverRestoresBlack() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t black[3u * 256u] = {};
    EXPECT(ctl.applyGammaTable(3u, 3u, 256u, 16u, black) == DCN41_GAMMA_OK,
           "black SDR snapshot installed before HDR");
    EXPECT(ctl.setHdr10Active(3u, true) == DCN41_GAMMA_OK, "enter HDR10 over black snapshot");

    const uint32_t ogamCtrlAbs = DCN41_GAMMA_SEG3_BASE +
                                 dcn41_mpcc_ogam_off(3u, DCN41_MPCC_OGAM_REL_CONTROL);
    hw.clearWriteLog();
    EXPECT(ctl.setHdr10Active(3u, false) == DCN41_GAMMA_OK, "leave HDR10 after black fade");
    EXPECT(hw.regs[ogamCtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS,
           "HDR exit never replays an all-zero fade LUT");
    bool wroteLut = false;
    for (const WriteRecord &w : hw.writes) {
        if (w.segIdx == DCN41_GAMMA_SEG3_IDX &&
            (w.regOff == dcn41_mpcc_ogam_off(3u, DCN41_MPCC_OGAM_REL_LUT_DATA) ||
             w.regOff == dcn41_mpcc_ogam_off(3u, DCN41_MPCC_OGAM_REL_LUT_INDEX) ||
             w.regOff == dcn41_mpcc_ogam_off(3u, DCN41_MPCC_OGAM_REL_LUT_CONTROL))) {
            wroteLut = true;
        }
    }
    EXPECT(!wroteLut, "HDR exit after black performs zero LUT SRAM writes");

    dcn41_gamma_pipe_state_t st {};
    EXPECT(ctl.getPipeState(3u, &st) && st.black_fades == 1u && !st.ogam_black,
           "HDR exit clears the fade while the black-only snapshot stays invalid");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals on HDR black exit");
}

void testHdr10Fp16GamutAndPqOetf() {
    // 1. Pure-integer HDR gamut matrices (Display-P3 -> BT.2020, BT.709 -> BT.2020, identity)
    dcn41_csc_encoded_t p3 {};
    dcn41_csc_encoded_t srgb {};
    dcn41_csc_encoded_t ident {};
    dcn41_csc_build_hdr_gamut(DCN41_HDR_GAMUT_P3_TO_BT2020, &p3);
    dcn41_csc_build_hdr_gamut(DCN41_HDR_GAMUT_BT709_TO_BT2020, &srgb);
    dcn41_csc_build_hdr_gamut(DCN41_HDR_GAMUT_IDENTITY_BT2020, &ident);
    EXPECT(!p3.is_identity && !srgb.is_identity && ident.is_identity,
           "HDR gamut matrix identity classification matches mode");
    for (uint32_t row = 0u; row < 3u; ++row) {
        const int32_t sumP3 = static_cast<int32_t>(p3.coeff_s3_13[row * 4u + 0u]) +
                              static_cast<int32_t>(p3.coeff_s3_13[row * 4u + 1u]) +
                              static_cast<int32_t>(p3.coeff_s3_13[row * 4u + 2u]);
        const int32_t sum709 = static_cast<int32_t>(srgb.coeff_s3_13[row * 4u + 0u]) +
                               static_cast<int32_t>(srgb.coeff_s3_13[row * 4u + 1u]) +
                               static_cast<int32_t>(srgb.coeff_s3_13[row * 4u + 2u]);
        EXPECT(sumP3 == DCN41_CSC_S3_13_ONE && sum709 == DCN41_CSC_S3_13_ONE,
               "Display-P3 and BT.709 -> BT.2020 matrix rows sum to exact 1.0 (8192) preserving D65 white");
    }

    // 2. Pure-integer 225-knot 24-stop log2 ST.2084 PQ OETF PWL verification
    dcn41_gamma_pwl_t pq {};
    EXPECT(dcn41_gamma_build_pq_oetf_pwl(&pq) == DCN41_GAMMA_OK,
           "dcn41_gamma_build_pq_oetf_pwl builds cleanly");
    EXPECT(!pq.is_identity && pq.channels_identical &&
               pq.src_count == DCN41_GAMMA_PQ_KNOT_COUNT && pq.src_count == 225u &&
               DCN41_GAMMA_PQ_ACTIVE_REGIONS == 24u,
           "PQ OETF PWL uses 24 log2 regions and 225 knots across identical R/G/B channels");
    EXPECT(pq.start_cntl[0] == DCN41_E6M12_EXP_M24 &&
               pq.start_slope[0] == DCN41_PQ_START_SLOPE_E6M12 &&
               pq.end_cntl1[0] == DCN41_E6M12_ONE && pq.end_cntl2[0] == DCN41_E6M10_ONE,
           "PQ OETF PWL anchors [2^-24..2^0] with exact start slope and 1.0 endpoint");
    bool monotonic = true;
    for (uint32_t k = 1u; k < DCN41_GAMMA_PQ_KNOT_COUNT; ++k) {
        if (pq.lut_data[0][k] < pq.lut_data[0][k - 1u]) {
            monotonic = false;
            break;
        }
    }
    EXPECT(monotonic && pq.lut_data[0][0] > 0u && pq.lut_data[0][224] == DCN41_E6M12_ONE,
           "PQ OETF 225 knots are strictly monotonic from >0 at 2^-24 to exact 1.0 at 2^0");

    // 3. Hardware controller: 2:1 ODM dual-pipe HDR10 FP16 enable, ping-pong, 'l10r' PQ bypass,
    //    S3 resume + HPD reconnect replay, and clean SDR restoration.
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warm[3u * 256u];
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>(i * 257u);
        warm[0u * 256u + i] = v;
        warm[1u * 256u + i] = static_cast<uint16_t>((v * 85u) / 100u);
        warm[2u * 256u + i] = static_cast<uint16_t>((v * 60u) / 100u);
    }
    EXPECT(ctl.applyGammaTable(0u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK &&
               ctl.applyGammaTable(1u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK,
           "install SDR Night Shift LUT on ODM pipes 0 and 1");
    hw.latchVUpdate();

    EXPECT(ctl.setHdr10Active(0u, true) == DCN41_GAMMA_OK &&
               ctl.setHdr10Active(1u, true) == DCN41_GAMMA_OK,
           "enter HDR10 on ODM pipes 0 and 1");
    const uint32_t pipes[2] = { 0u, 1u };
    EXPECT(ctl.setHdr10Fp16Mode(pipes, 2u, true, DCN41_HDR_GAMUT_P3_TO_BT2020) == DCN41_GAMMA_OK,
           "enable HDR10 FP16 PQ OETF + Display-P3->BT.2020 CSC + 203-nit HDR_MULT across 2:1 ODM pipes");

    for (uint32_t p = 0u; p < 2u; ++p) {
        const uint32_t ogamCtrlAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL);
        const uint32_t cscCtrlAbs  = DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(p, DCN41_CM_POST_CSC_REL_CONTROL);
        const uint32_t hdrMultAbs  = DCN41_GAMMA_SEG2_BASE + dcn41_cm_hdr_mult_off(p);
        EXPECT((hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
               "HDR10 FP16 enables MPCC_OGAM RAM mode on each ODM partner pipe");
        EXPECT((hw.regs[cscCtrlAbs] & DCN41_CM_POST_CSC_MODE_MASK) != DCN41_CM_POST_CSC_MODE_BYPASS,
               "HDR10 FP16 enables CM_POST_CSC gamut matrix on each ODM partner pipe");
        EXPECT(hw.regs[hdrMultAbs] == DCN41_CM_HDR_MULT_203NITS,
               "HDR10 FP16 programs CM_HDR_MULT_COEF = 203/10000 (0x194ca)");
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && st.hdr10_active && st.hdr10_fp16_active &&
                   st.hdr10_gamut == DCN41_HDR_GAMUT_P3_TO_BT2020,
               "pipe state tracks hdr10_fp16_active and gamut");
    }

    // Ping-pong gamut change under VUpdate flips to inactive bank without clobbering active bank.
    hw.latchVUpdate();
    EXPECT(ctl.setHdr10Fp16Mode(pipes, 2u, true, DCN41_HDR_GAMUT_BT709_TO_BT2020) == DCN41_GAMMA_OK,
           "switching HDR10 FP16 gamut to BT.709->BT.2020 succeeds");
    dcn41_gamma_pipe_state_t st0 {};
    EXPECT(ctl.getPipeState(0u, &st0) && st0.active_ogam_bank == 1u && st0.active_csc_bank == 1u,
           "second HDR10 FP16 update ping-pongs both OGAM and CSC to RAM B");

    // S3 suspend & resume replays HDR10 FP16 PQ + CSC + HDR_MULT onto reset hardware.
    ctl.quiesceForS3(0u);
    ctl.quiesceForS3(1u);
    hw.resetHardwareRegs();
    EXPECT(ctl.restorePipeAfterResume(0u) == DCN41_GAMMA_OK &&
               ctl.restorePipeAfterResume(1u) == DCN41_GAMMA_OK,
           "S3 resume replays HDR10 FP16 PQ OETF + CSC + HDR_MULT");
    EXPECT(hw.regs[DCN41_GAMMA_SEG2_BASE + dcn41_cm_hdr_mult_off(0u)] == DCN41_CM_HDR_MULT_203NITS &&
               (hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(0u, DCN41_MPCC_OGAM_REL_CONTROL)] &
                DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "S3 resume restores CM_HDR_MULT_203NITS and MPCC_OGAM PQ RAM");

    // HPD reconnect while HDR10 FP16 is active also replays HDR10 FP16 state.
    hw.resetHardwareRegs();
    EXPECT(ctl.resetForHpdReconnect(0u) == DCN41_GAMMA_OK, "HPD reconnect under HDR10 FP16 succeeds");
    EXPECT(hw.regs[DCN41_GAMMA_SEG2_BASE + dcn41_cm_hdr_mult_off(0u)] == DCN41_CM_HDR_MULT_203NITS &&
               (hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(0u, DCN41_MPCC_OGAM_REL_CONTROL)] &
                DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "HPD reconnect restores HDR10 FP16 PQ + HDR_MULT");

    // Switching from linear FP16 ('RGhA') to wire-format PQ ('l10r') disables FP16 pipeline -> bypass + 1.0 mult.
    EXPECT(ctl.setHdr10Fp16Mode(pipes, 2u, false, DCN41_HDR_GAMUT_P3_TO_BT2020) == DCN41_GAMMA_OK,
           "disabling HDR10 FP16 returns HDR10 pipe to PQ pass-through bypass");
    for (uint32_t p = 0u; p < 2u; ++p) {
        EXPECT(hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL)] ==
                   DCN41_MPCC_OGAM_MODE_BYPASS &&
               hw.regs[DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(p, DCN41_CM_POST_CSC_REL_CONTROL)] ==
                   DCN41_CM_POST_CSC_MODE_BYPASS &&
               hw.regs[DCN41_GAMMA_SEG2_BASE + dcn41_cm_hdr_mult_off(p)] == DCN41_CM_HDR_MULT_ONE,
               "disabling HDR10 FP16 restores OGAM bypass, CSC bypass, and CM_HDR_MULT = 1.0");
    }

    // Re-enable FP16 then leave HDR10 directly -> SDR Night Shift LUT + CM_HDR_MULT_ONE restored cleanly.
    EXPECT(ctl.setHdr10Fp16Mode(pipes, 2u, true, DCN41_HDR_GAMUT_P3_TO_BT2020) == DCN41_GAMMA_OK,
           "re-enable HDR10 FP16 before SDR exit");
    EXPECT(ctl.setHdr10Active(0u, false) == DCN41_GAMMA_OK &&
               ctl.setHdr10Active(1u, false) == DCN41_GAMMA_OK,
           "leaving HDR10 directly from FP16 mode restores SDR cleanly");
    for (uint32_t p = 0u; p < 2u; ++p) {
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && !st.hdr10_active && !st.hdr10_fp16_active &&
                   hw.regs[DCN41_GAMMA_SEG2_BASE + dcn41_cm_hdr_mult_off(p)] == DCN41_CM_HDR_MULT_ONE &&
                   (hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL)] &
                    DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
               "exiting HDR10 clears hdr10_fp16_active, restores CM_HDR_MULT=1.0 and SDR Night Shift LUT");
    }
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals across HDR10 FP16 PQ/CSC/HDR_MULT");
}

void testOdmPartnerPipeMirroringAndRelease() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warm[3u * 256u];
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>((i * 65535u) / 255u);
        warm[0u * 256u + i] = v;
        warm[1u * 256u + i] = static_cast<uint16_t>((static_cast<uint32_t>(v) * 90u) / 100u);
        warm[2u * 256u + i] = static_cast<uint16_t>((static_cast<uint32_t>(v) * 75u) / 100u);
    }

    const uint32_t odmPipes[2] = { 2u, 3u };
    // 1. SDR gamma table programmed on lead pipe 2 before entering 2:1 ODM.
    EXPECT(ctl.applyGammaTable(2u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK,
           "lead pipe 2 SDR LUT succeeds");
    // 2. Entering 2:1 ODM HDR10 mirrors BYPASS + HDR10 lock to BOTH PIPE2 and PIPE3.
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, true) == DCN41_GAMMA_OK,
           "2:1 ODM HDR10 mirrors bypass + lock to PIPE2 and PIPE3");
    for (uint32_t p : odmPipes) {
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && st.hdr10_active &&
                   hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL)] ==
                       DCN41_MPCC_OGAM_MODE_BYPASS,
               "both PIPE2 and PIPE3 are in HDR10 BYPASS");
    }

    // 3. Re-calling setHdr10ActiveForPipes(..., true) when hardware OGAM was dirtied re-enforces BYPASS.
    hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(2u, DCN41_MPCC_OGAM_REL_CONTROL)] = 0x00000102u;
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, true) == DCN41_GAMMA_OK &&
               hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(2u, DCN41_MPCC_OGAM_REL_CONTROL)] ==
                   DCN41_MPCC_OGAM_MODE_BYPASS,
           "idempotent HDR10 re-enforcement clears stale MPCC2_OGAM back to BYPASS");

    // 4. Leaving HDR10 in 2:1 ODM mirrors lead pipe 2's SDR LUT onto partner pipe 3 as well.
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, false) == DCN41_GAMMA_OK,
           "exiting HDR10 in 2:1 ODM mirrors SDR LUT to partner PIPE3");
    for (uint32_t p : odmPipes) {
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && !st.hdr10_active && st.ogam_valid &&
                   (hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL)] &
                    DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
               "both PIPE2 and PIPE3 restore SDR LUT RAM mode symmetrically");
    }

    // 5. applyGammaTableForPipes and applyClutForPipes mirror updates to BOTH PIPE2 and PIPE3.
    dcn41_clut_entry_t clut[DCN41_GAMMA_CLUT_ENTRIES] {};
    for (uint32_t i = 0u; i < DCN41_GAMMA_CLUT_ENTRIES; ++i) {
        const uint16_t v = static_cast<uint16_t>((i * 65535u) / 255u);
        clut[i] = { static_cast<uint16_t>(i), v, static_cast<uint16_t>(v * 4u / 5u), v };
    }
    EXPECT(ctl.applyGammaTableForPipes(odmPipes, 2u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK &&
               ctl.applyClutForPipes(odmPipes, 2u, clut, DCN41_GAMMA_CLUT_ENTRIES) == DCN41_GAMMA_OK,
           "applyGammaTableForPipes and applyClutForPipes program PIPE2 and PIPE3 symmetrically");

    // 6. Leaving 2:1 ODM releases partner PIPE3 back to clean BYPASS with zero stale HDR10/LUT state.
    EXPECT(ctl.releaseOdmPartner(3u) == DCN41_GAMMA_OK, "releaseOdmPartner(3) succeeds");
    {
        dcn41_gamma_pipe_state_t st2 {}, st3 {};
        EXPECT(ctl.getPipeState(2u, &st2) && st2.ogam_valid &&
                   ctl.getPipeState(3u, &st3) && !st3.hdr10_active && !st3.ogam_valid &&
                   hw.regs[DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(3u, DCN41_MPCC_OGAM_REL_CONTROL)] ==
                       DCN41_MPCC_OGAM_MODE_BYPASS,
               "releaseOdmPartner(3) clears PIPE3 state to BYPASS while preserving PIPE2");
    }
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals across 2:1 ODM gamma mirroring");
}

void testDeferredSdrStagingAndCmCoefFormatReset() {
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warmA[3u * 256u];
    uint16_t warmB[3u * 256u];
    uint16_t black[3u * 256u] = {};
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>(i * 257u);
        warmA[0u * 256u + i] = v;
        warmA[1u * 256u + i] = static_cast<uint16_t>((v * 90u) / 100u);
        warmA[2u * 256u + i] = static_cast<uint16_t>((v * 80u) / 100u);
        warmB[0u * 256u + i] = v;
        warmB[1u * 256u + i] = static_cast<uint16_t>((v * 70u) / 100u);
        warmB[2u * 256u + i] = static_cast<uint16_t>((v * 50u) / 100u);
    }
    const uint32_t expBlueB = dcn41_gamma_u16_to_e6m12(warmB[2u * 256u + 255u]);

    // 1. Stage deferred SDR gamma during HDR10 on 2:1 ODM pipes {2, 3}: zero MMIO reads/writes,
    //    replayed symmetrically when leaving HDR10.
    const uint32_t odmPipes[2] = { 2u, 3u };
    EXPECT(ctl.applyGammaTableForPipes(odmPipes, 2u, 3u, 256u, 16u, warmA) == DCN41_GAMMA_OK,
           "install initial SDR warmA on pipes 2 and 3");
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, true) == DCN41_GAMMA_OK,
           "enter HDR10 on pipes 2 and 3");
    hw.clearWriteLog();
    EXPECT(ctl.stageDeferredSdrGammaForPipes(odmPipes, 2u, 3u, 256u, 16u, warmB) == DCN41_GAMMA_OK,
           "stageDeferredSdrGammaForPipes succeeds during HDR10");
    EXPECT(hw.writes.empty() && hw.readCount == 0u,
           "stageDeferredSdrGammaForPipes performs zero MMIO reads or writes");

    // Black fade staged during HDR10 counts fade without overwriting retained warmB snapshot.
    EXPECT(ctl.stageDeferredSdrGammaForPipes(odmPipes, 2u, 3u, 256u, 16u, black) == DCN41_GAMMA_OK,
           "black fade table accepted by stageDeferredSdrGammaForPipes");
    EXPECT(hw.writes.empty() && hw.readCount == 0u,
           "black fade staging performs zero MMIO reads or writes");
    for (uint32_t p : odmPipes) {
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && st.ogam_valid && st.ogam_black && st.black_fades == 1u &&
                   st.last_pwl.lut_data[2][255] == expBlueB,
               "black fade staging preserves warmB last_pwl on both ODM pipes");
    }

    hw.clearWriteLog();
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, false) == DCN41_GAMMA_OK,
           "exit HDR10 replays staged warmB LUT");
    for (uint32_t p : odmPipes) {
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && !st.hdr10_active && !st.ogam_black,
               "HDR10 exit clears hdr10_active and fade state");
        EXPECT(hw.lutRam[p][st.active_ogam_bank][2][255] == expBlueB,
               "HDR10 exit programs newly staged warmB endpoint rather than stale pre-HDR10 warmA");
    }

    // 2. stageDeferredSdrClutForPipes during non-HDR defer (WSAA / quiesced), then restorePipeAfterResume.
    dcn41_clut_entry_t clut[DCN41_GAMMA_CLUT_ENTRIES] {};
    for (uint32_t i = 0u; i < DCN41_GAMMA_CLUT_ENTRIES; ++i) {
        const uint16_t v = static_cast<uint16_t>((i * 65535u) / 255u);
        clut[i] = { static_cast<uint16_t>(i), v, static_cast<uint16_t>((v * 65u) / 100u),
                    static_cast<uint16_t>((v * 35u) / 100u) };
    }
    const uint32_t expClutB = dcn41_gamma_u16_to_e6m12(clut[255].blue);
    const uint32_t pipe0[1] = { 0u };
    ctl.quiesceForS3(0u);
    hw.clearWriteLog();
    EXPECT(ctl.stageDeferredSdrClutForPipes(pipe0, 1u, clut, DCN41_GAMMA_CLUT_ENTRIES) == DCN41_GAMMA_OK,
           "stageDeferredSdrClutForPipes succeeds while quiesced");
    EXPECT(hw.writes.empty() && hw.readCount == 0u,
           "stageDeferredSdrClutForPipes performs zero MMIO reads or writes");
    hw.resetHardwareRegs();
    EXPECT(ctl.restorePipeAfterResume(0u) == DCN41_GAMMA_OK,
           "restorePipeAfterResume replays staged deferred CLUT");
    {
        dcn41_gamma_pipe_state_t st0 {};
        EXPECT(ctl.getPipeState(0u, &st0) && st0.ogam_valid &&
                   hw.lutRam[0][st0.active_ogam_bank][2][255] == expClutB,
               "restorePipeAfterResume programs exact staged deferred CLUT endpoint");
    }

    // 3. Invalid arguments fail closed with zero MMIO and zero state mutation.
    hw.clearWriteLog();
    const uint32_t badPipe[1] = { DCN41_GAMMA_MAX_PIPES };
    EXPECT(ctl.stageDeferredSdrGammaForPipes(nullptr, 1u, 3u, 256u, 16u, warmA) == DCN41_GAMMA_ERR_BAD_PIPE,
           "stageDeferredSdrGammaForPipes rejects null pipes");
    EXPECT(ctl.stageDeferredSdrGammaForPipes(pipe0, 1u, 3u, 256u, 16u, nullptr) == DCN41_GAMMA_ERR_NULL,
           "stageDeferredSdrGammaForPipes rejects null data");
    EXPECT(ctl.stageDeferredSdrGammaForPipes(pipe0, 0u, 3u, 256u, 16u, warmA) == DCN41_GAMMA_ERR_BAD_PIPE,
           "stageDeferredSdrGammaForPipes rejects pipeCount == 0");
    EXPECT(ctl.stageDeferredSdrGammaForPipes(pipe0, DCN41_GAMMA_MAX_PIPES + 1u, 3u, 256u, 16u, warmA) ==
               DCN41_GAMMA_ERR_BAD_PIPE,
           "stageDeferredSdrGammaForPipes rejects pipeCount > MAX_PIPES");
    EXPECT(ctl.stageDeferredSdrGammaForPipes(badPipe, 1u, 3u, 256u, 16u, warmA) == DCN41_GAMMA_ERR_BAD_PIPE,
           "stageDeferredSdrGammaForPipes rejects out-of-range pipe");
    EXPECT(ctl.stageDeferredSdrGammaForPipes(pipe0, 1u, 2u, 256u, 16u, warmA) == DCN41_GAMMA_ERR_BAD_CHANNELS,
           "stageDeferredSdrGammaForPipes rejects invalid channel count");
    EXPECT(ctl.stageDeferredSdrClutForPipes(nullptr, 1u, clut, DCN41_GAMMA_CLUT_ENTRIES) == DCN41_GAMMA_ERR_BAD_PIPE,
           "stageDeferredSdrClutForPipes rejects null pipes");
    EXPECT(ctl.stageDeferredSdrClutForPipes(pipe0, 1u, nullptr, DCN41_GAMMA_CLUT_ENTRIES) == DCN41_GAMMA_ERR_NULL,
           "stageDeferredSdrClutForPipes rejects null entries");
    EXPECT(ctl.stageDeferredSdrClutForPipes(pipe0, 0u, clut, DCN41_GAMMA_CLUT_ENTRIES) == DCN41_GAMMA_ERR_BAD_PIPE,
           "stageDeferredSdrClutForPipes rejects pipeCount == 0");
    EXPECT(ctl.stageDeferredSdrClutForPipes(pipe0, 1u, clut, 0u) == DCN41_GAMMA_ERR_BAD_COUNT,
           "stageDeferredSdrClutForPipes rejects invalid CLUT count");
    EXPECT(hw.writes.empty() && hw.readCount == 0u, "invalid deferred staging performs zero MMIO");

    // 4. CM_COEF_FORMAT reset (seg2 + 0x0dc6 + p*0x16b) before enabling non-identity CM_POST_CSC
    //    and before clearing CM_BYPASS in setHdr10Fp16Mode (programHdrMultLocked).
    const uint32_t coefFmtAbs1 = DCN41_GAMMA_SEG2_BASE + (0x0dc6u + 1u * DCN41_CM_POST_CSC_STRIDE);
    const uint32_t cscCtrlAbs1 = DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(1u, DCN41_CM_POST_CSC_REL_CONTROL);
    const uint32_t cmCtlAbs1   = DCN41_GAMMA_SEG2_BASE + dcn41_cm_control_off(1u);
    hw.regs[coefFmtAbs1] = 0x10u; // dirty non-zero CM_COEF_FORMAT
    hw.clearWriteLog();
    dcn41_csc_matrix_q16_t mat {};
    mat.coeff[0] = DCN41_CSC_Q16_ONE;
    mat.coeff[5] = (DCN41_CSC_Q16_ONE * 9) / 10;
    mat.coeff[10] = (DCN41_CSC_Q16_ONE * 8) / 10;
    EXPECT(ctl.applyPostCsc(1u, &mat) == DCN41_GAMMA_OK, "non-identity applyPostCsc succeeds");
    int idxCoef = -1, idxCscCtl = -1;
    for (size_t i = 0u; i < hw.writes.size(); ++i) {
        if (hw.writes[i].absAddr == coefFmtAbs1) idxCoef = static_cast<int>(i);
        if (hw.writes[i].absAddr == cscCtrlAbs1) idxCscCtl = static_cast<int>(i);
    }
    EXPECT(hw.regs[coefFmtAbs1] == 0u && idxCoef >= 0 && idxCscCtl > idxCoef,
           "non-identity applyPostCsc clears CM_COEF_FORMAT=0 strictly before enabling CM_POST_CSC");

    // setHdr10Fp16Mode with CM_BYPASS=1 also clears CM_COEF_FORMAT=0 strictly before clearing CM_BYPASS.
    const uint32_t pipe1[1] = { 1u };
    EXPECT(ctl.setHdr10Active(1u, true) == DCN41_GAMMA_OK, "lock pipe 1 HDR10");
    hw.regs[cmCtlAbs1] = DCN41_CM_CONTROL_BYPASS_BIT;
    hw.regs[coefFmtAbs1] = 0x10u;
    hw.clearWriteLog();
    EXPECT(ctl.setHdr10Fp16Mode(pipe1, 1u, true, DCN41_HDR_GAMUT_IDENTITY_BT2020) == DCN41_GAMMA_OK,
           "HDR10 FP16 identity gamut clears CM_BYPASS via programHdrMultLocked");
    int idxMultCoef = -1, idxCmCtl = -1;
    for (size_t i = 0u; i < hw.writes.size(); ++i) {
        if (hw.writes[i].absAddr == coefFmtAbs1) idxMultCoef = static_cast<int>(i);
        if (hw.writes[i].absAddr == cmCtlAbs1) idxCmCtl = static_cast<int>(i);
    }
    EXPECT(hw.regs[coefFmtAbs1] == 0u && (hw.regs[cmCtlAbs1] & DCN41_CM_CONTROL_BYPASS_BIT) == 0u &&
               idxMultCoef >= 0 && idxCmCtl > idxMultCoef,
           "programHdrMultLocked clears CM_COEF_FORMAT=0 strictly before clearing CM_BYPASS");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals in deferred staging and CM_COEF_FORMAT test");
}

void testHdr10RefWhitePqScaleAndSoftShoulder() {
    auto pqToNits = [](double pq) -> double {
        if (pq <= 0.0) return 0.0;
        if (pq >= 1.0) return 10000.0;
        constexpr double m1 = 2610.0 / 16384.0;
        constexpr double m2 = 2523.0 / 32.0;
        constexpr double c1 = 3424.0 / 4096.0;
        constexpr double c2 = 2413.0 / 128.0;
        constexpr double c3 = 2392.0 / 128.0;
        const double p = std::pow(pq, 1.0 / m2);
        const double num = (p > c1) ? (p - c1) : 0.0;
        const double den = c2 - c3 * p;
        return 10000.0 * std::pow(num / den, 1.0 / m1);
    };
    auto nitsToPq = [](double nits) -> double {
        if (nits <= 0.0) return 0.0;
        if (nits >= 10000.0) return 1.0;
        constexpr double m1 = 2610.0 / 16384.0;
        constexpr double m2 = 2523.0 / 32.0;
        constexpr double c1 = 3424.0 / 4096.0;
        constexpr double c2 = 2413.0 / 128.0;
        constexpr double c3 = 2392.0 / 128.0;
        const double y = std::pow(nits / 10000.0, m1);
        return std::pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
    };
    auto decodeE6m12 = [](uint32_t code) -> double {
        const uint32_t exp = (code >> 12) & 0x3Fu;
        const uint32_t mant = code & 0xFFFu;
        if (exp == 0u && mant == 0u) return 0.0;
        return std::ldexp(1.0 + static_cast<double>(mant) / 4096.0, static_cast<int>(exp) - 31);
    };
    auto evalPwl = [&](const dcn41_gamma_pwl_t &pwl, double pqIn) -> double {
        if (pwl.is_identity) return pqIn;
        if (pqIn <= 0.0) return decodeE6m12(pwl.start_base[0]);
        if (pqIn >= 1.0) return decodeE6m12(pwl.lut_data[0][255]);
        // DCN41 uniform PWL maps [0, 1/256] via start_base -> lut_data[0],
        // and lut_data[k] represents x = (k + 1) / 256 for k = 0..255.
        const double pos = pqIn * 256.0;
        if (pos < 1.0) {
            const double y0 = decodeE6m12(pwl.start_base[0]);
            const double y1 = decodeE6m12(pwl.lut_data[0][0]);
            return y0 + (y1 - y0) * pos;
        }
        const uint32_t k = static_cast<uint32_t>(pos) - 1u;
        if (k >= 255u) return decodeE6m12(pwl.lut_data[0][255]);
        const double frac = pos - static_cast<double>(k + 1u);
        const double y0 = decodeE6m12(pwl.lut_data[0][k]);
        const double y1 = decodeE6m12(pwl.lut_data[0][k + 1u]);
        return y0 + (y1 - y0) * frac;
    };

    // 1. Default 203 nits (and 0) MUST build exact identity bypass PWL and bit-exact CM_HDR_MULT_203NITS.
    dcn41_gamma_pwl_t pwl203 {};
    EXPECT(dcn41_gamma_build_hdr_pq_scale_pwl(203u, 1000u, &pwl203) == DCN41_GAMMA_OK &&
               pwl203.is_identity,
           "203-nit HDR PQ scale builds exact identity BYPASS PWL");
    EXPECT(dcn41_gamma_build_hdr_pq_scale_pwl(0u, 1000u, &pwl203) == DCN41_GAMMA_OK &&
               pwl203.is_identity,
           "0-nit (default) HDR PQ scale builds exact identity BYPASS PWL");
    EXPECT(dcn41_cm_hdr_mult_for_nits(203u) == DCN41_CM_HDR_MULT_203NITS &&
               dcn41_cm_hdr_mult_for_nits(0u) == DCN41_CM_HDR_MULT_203NITS &&
               dcn41_cm_hdr_mult_for_nits(350u) > DCN41_CM_HDR_MULT_203NITS &&
               dcn41_cm_hdr_mult_for_nits(80u) < DCN41_CM_HDR_MULT_203NITS,
           "dcn41_cm_hdr_mult_for_nits is bit-exact at 203 nits and monotonic across 80..1000");

    // 2. Boost (350 nits, peak=1000 nits): exact 0->0, 203->350, monotonic, smooth shoulder to peak, identity above peak.
    dcn41_gamma_pwl_t pwl350 {};
    EXPECT(dcn41_gamma_build_hdr_pq_scale_pwl(350u, 1000u, &pwl350) == DCN41_GAMMA_OK &&
               !pwl350.is_identity && pwl350.channels_identical,
           "350-nit HDR PQ scale builds non-identity identical-channel PWL");
    EXPECT(pwl350.start_base[0] == 0u && pwl350.lut_data[0][255] == DCN41_E6M12_ONE,
           "350-nit HDR PQ scale pins exact 0.0 black (start_base) and 1.0 (10000 nits) top");
    bool mono350 = true;
    for (uint32_t i = 1u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
        if (pwl350.lut_data[0][i] < pwl350.lut_data[0][i - 1u]) { mono350 = false; break; }
    }
    const double outAt203 = pqToNits(evalPwl(pwl350, nitsToPq(203.0)));
    const double outAt100 = pqToNits(evalPwl(pwl350, nitsToPq(100.0)));
    const double outAt500 = pqToNits(evalPwl(pwl350, nitsToPq(500.0)));
    const double outAt1000 = pqToNits(evalPwl(pwl350, nitsToPq(1000.0)));
    const double outAt4000 = pqToNits(evalPwl(pwl350, nitsToPq(4000.0)));
    EXPECT(mono350 &&
               std::fabs(outAt203 - 350.0) < 3.0 &&
               std::fabs(outAt100 - (100.0 * 350.0 / 203.0)) < 3.0 &&
               outAt500 > 500.0 && outAt500 < 980.0 &&
               std::fabs(outAt1000 - 1000.0) < 12.0 &&
               std::fabs(outAt4000 - 4000.0) < 40.0,
           "350-nit soft-shoulder PWL scales 0..203 linearly, rolls highlights smoothly to 1000 nits, and keeps >peak identity");

    // 3. Dimming (100 nits): monotonic, 0->0, 203->~100 nits.
    dcn41_gamma_pwl_t pwl100 {};
    EXPECT(dcn41_gamma_build_hdr_pq_scale_pwl(100u, 1000u, &pwl100) == DCN41_GAMMA_OK &&
               !pwl100.is_identity && pwl100.start_base[0] == 0u,
           "100-nit dimming HDR PQ scale builds cleanly");
    bool mono100 = true;
    for (uint32_t i = 1u; i < DCN41_GAMMA_PWL_ENTRIES; ++i) {
        if (pwl100.lut_data[0][i] < pwl100.lut_data[0][i - 1u]) { mono100 = false; break; }
    }
    const double dimAt203 = pqToNits(evalPwl(pwl100, nitsToPq(203.0)));
    EXPECT(mono100 && std::fabs(dimAt203 - 100.0) < 2.0,
           "100-nit dimming PWL is monotonic and lands 203-nit SDR white at ~100 nits");

    // 4. DisplayGammaController integration: 2:1 ODM pipes, live update, 203 BYPASS, S3/HPD preserve, SDR restore.
    MockDcnHw hw;
    garnet::dcn::DisplayGammaController ctl;
    ctl.setMmioOps(hw.ops());

    uint16_t warm[3u * 256u];
    for (uint32_t i = 0u; i < 256u; ++i) {
        const uint16_t v = static_cast<uint16_t>(i * 257u);
        warm[0u * 256u + i] = v;
        warm[1u * 256u + i] = static_cast<uint16_t>((v * 80u) / 100u);
        warm[2u * 256u + i] = static_cast<uint16_t>((v * 65u) / 100u);
    }
    const uint32_t odmPipes[2] = { 0u, 1u };
    EXPECT(ctl.applyGammaTableForPipes(odmPipes, 2u, 3u, 256u, 16u, warm) == DCN41_GAMMA_OK,
           "install SDR warm LUT on ODM pipes 0 and 1");
    hw.latchVUpdate();

    // Setting HDR refWhite while in SDR must NOT touch HW or disturb SDR gamma.
    hw.clearWriteLog();
    EXPECT(ctl.setHdr10RefWhiteForPipes(odmPipes, 2u, 350u, 1000u) == DCN41_GAMMA_OK,
           "stage 350-nit HDR refWhite while in SDR");
    EXPECT(hw.writes.empty(), "staging HDR refWhite in SDR performs zero HW writes");

    // Entering HDR10 activates 350-nit PQ scale LUT on BOTH ODM pipes with CM_POST_CSC BYPASS.
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, true) == DCN41_GAMMA_OK,
           "enter HDR10 across ODM pipes with 350-nit refWhite");
    for (uint32_t p = 0u; p < 2u; ++p) {
        const uint32_t ogamCtrlAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(p, DCN41_MPCC_OGAM_REL_CONTROL);
        const uint32_t cscCtrlAbs = DCN41_GAMMA_SEG2_BASE + dcn41_cm_post_csc_off(p, DCN41_CM_POST_CSC_REL_CONTROL);
        dcn41_gamma_pipe_state_t st {};
        EXPECT(ctl.getPipeState(p, &st) && st.hdr10_active && st.hdr10_pq_scale_active &&
                   st.hdr10_ref_white_nits == 350u && st.hdr10_peak_nits == 1000u &&
                   (hw.regs[ogamCtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM &&
                   hw.regs[cscCtrlAbs] == DCN41_CM_POST_CSC_MODE_BYPASS,
               "HDR10 enter programs 350-nit PQ scale RAM + CSC BYPASS symmetrically on both ODM pipes");
    }

    // Live update to 450 nits ping-pongs inactive RAM bank; reset to 203 flips cleanly to BYPASS.
    hw.latchVUpdate();
    EXPECT(ctl.setHdr10RefWhiteForPipes(odmPipes, 2u, 450u, 1000u) == DCN41_GAMMA_OK,
           "live HDR refWhite update 350 -> 450 succeeds");
    dcn41_gamma_pipe_state_t stLive {};
    EXPECT(ctl.getPipeState(0u, &stLive) && stLive.hdr10_pq_scale_active && stLive.hdr10_ref_white_nits == 450u,
           "live HDR refWhite update tracks 450 nits");

    // S3 quiesce & resume preserves 450-nit PQ scale LUT.
    ctl.quiesceAllForS3();
    hw.resetHardwareRegs();
    EXPECT(ctl.syncTransitionForPipes(odmPipes, 2u, /*reconnect=*/false) == DCN41_GAMMA_OK,
           "S3 resume restores 450-nit HDR PQ scale LUT across ODM pipes");
    const uint32_t ogam0CtrlAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(0u, DCN41_MPCC_OGAM_REL_CONTROL);
    const uint32_t ogam1CtrlAbs = DCN41_GAMMA_SEG3_BASE + dcn41_mpcc_ogam_off(1u, DCN41_MPCC_OGAM_REL_CONTROL);
    EXPECT((hw.regs[ogam0CtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM &&
               (hw.regs[ogam1CtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "S3 resume re-enables PQ scale RAM on both ODM pipes");

    // HPD reconnect preserves 450-nit PQ scale LUT.
    hw.resetHardwareRegs();
    EXPECT(ctl.syncTransitionForPipes(odmPipes, 2u, /*reconnect=*/true) == DCN41_GAMMA_OK,
           "HPD reconnect preserves 450-nit HDR PQ scale LUT");
    EXPECT((hw.regs[ogam0CtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "HPD reconnect restores PQ scale RAM");

    // Resetting live refWhite back to 203 nits restores exact MPCC_OGAM BYPASS.
    EXPECT(ctl.setHdr10RefWhiteForPipes(odmPipes, 2u, 203u, 1000u) == DCN41_GAMMA_OK,
           "live reset to 203 nits succeeds");
    EXPECT(ctl.getPipeState(0u, &stLive) && !stLive.hdr10_pq_scale_active &&
               hw.regs[ogam0CtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS &&
               hw.regs[ogam1CtrlAbs] == DCN41_MPCC_OGAM_MODE_BYPASS,
           "203 nits restores exact MPCC_OGAM BYPASS on both ODM pipes");

    // Exiting HDR10 restores saved SDR Night Shift LUT.
    EXPECT(ctl.setHdr10ActiveForPipes(odmPipes, 2u, false) == DCN41_GAMMA_OK,
           "exit HDR10 restores SDR LUT");
    EXPECT((hw.regs[ogam0CtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM &&
               (hw.regs[ogam1CtrlAbs] & DCN41_MPCC_OGAM_MODE_MASK) == DCN41_MPCC_OGAM_MODE_RAM,
           "HDR10 exit restores SDR Night Shift LUT on both ODM pipes");
    EXPECT(hw.allowRefusals == 0u, "zero allowlist refusals in HDR refWhite PQ scale tests");
}

}  // namespace

int main() {
    testCustomFloatE6M12AndE6M10();
    testRegisterOffsetsAndAllowlist();
    testInvalidArgsFailClosed();
    testWidthsChannelsAndIdentityBypass();
    testNightShiftAndPingPong();
    testClutAndPostCsc();
    testHdr10GuardAndS3Restore();
    testMultiPipeIsolationAndEdgeCases();
    testGammaCapabilityContract();
    testBlackFadeNeverRestored();
    testHpdReconnectResetsGamma();
    testHdrExitNeverRestoresBlack();
    testHdr10Fp16GamutAndPqOetf();
    testOdmPartnerPipeMirroringAndRelease();
    testDeferredSdrStagingAndCmCoefFormatReset();
    testHdr10RefWhitePqScaleAndSoftShoulder();

    if (gFailures != 0) {
        std::fprintf(stderr, "dcn41_gamma_test: FAILED (%d/%d checks failed)\n", gFailures, gChecks);
        return 1;
    }
    std::printf("dcn41_gamma_test: PASS (%d/%d checks passed)\n", gChecks, gChecks);
    return 0;
}
