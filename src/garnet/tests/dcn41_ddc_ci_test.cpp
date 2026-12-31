// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_ddc_ci_test.cpp: Host tests for VESA DDC/CI 1.1 + MCCS 2.2a framing,
// VCP 0x10/0x12/0x62/0x8D(+0x62 fallback), fail-closed capability gating,
// HDR10 PQ lock guard, coalescing async writes, NAK circuit breaker,
// Dekker quiesce barrier, boot-arg policy, and DCN 4.1 DC_I2C / DP_AUX transport.

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "dcn/dcn41_ddc_ci_pure.h"
extern "C" {
#include "dcn41_allow.h"
#include "dcn41_allow_ranges.h"
}

namespace {

using namespace rdna4ddc;

static uint32_t gChecks = 0u;
#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    return 1; \
} ++gChecks; } while (0)

void build_vcp_reply_bytes(uint8_t vcp, uint8_t resultCode, uint8_t vcpType,
                           uint16_t maxVal, uint16_t curVal, uint8_t out[kGetVcpReplyLen]) {
    out[0] = kDdcAddrWrite8;
    out[1] = 0x88u;
    out[2] = kCmdVcpReply;
    out[3] = resultCode;
    out[4] = vcp;
    out[5] = vcpType;
    out[6] = static_cast<uint8_t>((maxVal >> 8) & 0xFFu);
    out[7] = static_cast<uint8_t>(maxVal & 0xFFu);
    out[8] = static_cast<uint8_t>((curVal >> 8) & 0xFFu);
    out[9] = static_cast<uint8_t>(curVal & 0xFFu);
    out[10] = xor_checksum(kHostReplySeed, out, 10u);
}

int test_packets_and_checksums() {
    // 7-bit normalization handles both 0x6E (AppleMCCSControl) and 0x6F (ddcctl).
    CHECK(normalize_i2c_addr7(0x6Eu) == kDdcAddr7);
    CHECK(normalize_i2c_addr7(0x6Fu) == kDdcAddr7);
    CHECK(i2c_write_addr8(kDdcAddr7) == 0x6Eu);
    CHECK(i2c_read_addr8(kDdcAddr7) == 0x6Fu);

    // Get VCP 0x10 (Brightness): [0x51, 0x82, 0x01, 0x10, chk]
    // chk = 0x6E ^ 0x51 ^ 0x82 ^ 0x01 ^ 0x10 = 0xAC
    uint8_t getTx[kGetVcpTxLen] {};
    encode_get_vcp(kVcpBrightness, getTx);
    CHECK(getTx[0] == 0x51u && getTx[1] == 0x82u && getTx[2] == 0x01u && getTx[3] == 0x10u);
    CHECK(getTx[4] == static_cast<uint8_t>(0x6Eu ^ 0x51u ^ 0x82u ^ 0x01u ^ 0x10u));

    // Set VCP 0x10 = 75 (0x004B): [0x51, 0x84, 0x03, 0x10, 0x00, 0x4B, chk]
    uint8_t setTx[kSetVcpTxLen] {};
    encode_set_vcp(kVcpBrightness, 75u, setTx);
    CHECK(setTx[0] == 0x51u && setTx[1] == 0x84u && setTx[2] == 0x03u && setTx[3] == 0x10u);
    CHECK(setTx[4] == 0x00u && setTx[5] == 0x4Bu);
    CHECK(setTx[6] == xor_checksum(0x6Eu, setTx, 6u));

    // External Set VCP snoop parses valid write and rejects corrupted checksum.
    uint8_t snoopVcp = 0u;
    uint16_t snoopVal = 0u;
    CHECK(decode_set_vcp_snoop(setTx, sizeof(setTx), &snoopVcp, &snoopVal));
    CHECK(snoopVcp == kVcpBrightness && snoopVal == 75u);
    uint8_t command = 0u;
    CHECK(decode_ddc_ci_command(setTx, sizeof(setTx), &command) && command == kCmdSetVcp);
    setTx[6] ^= 0x01u;
    CHECK(!decode_set_vcp_snoop(setTx, sizeof(setTx), &snoopVcp, &snoopVal));

    // Save Current Settings (0x0C) and Capabilities Request (0xF3).
    uint8_t saveTx[kSaveTxLen] {};
    encode_save_settings(saveTx);
    CHECK(saveTx[0] == 0x51u && saveTx[1] == 0x81u && saveTx[2] == 0x0Cu);
    CHECK(saveTx[3] == xor_checksum(0x6Eu, saveTx, 3u));
    CHECK(decode_ddc_ci_command(saveTx, sizeof(saveTx), &command) &&
          command == kCmdSaveSettings);

    uint8_t capsTx[kCapsReqTxLen] {};
    encode_caps_req(0x0020u, capsTx);
    CHECK(capsTx[0] == 0x51u && capsTx[1] == 0x83u && capsTx[2] == 0xF3u);
    CHECK(capsTx[3] == 0x00u && capsTx[4] == 0x20u);
    CHECK(capsTx[5] == xor_checksum(0x6Eu, capsTx, 5u));

    // Decode valid VCP replies across Brightness (0x10), Contrast (0x12), Volume (0x62), Mute (0x8D).
    const uint8_t vcps[4] = { kVcpBrightness, kVcpContrast, kVcpSpeakerVolume, kVcpAudioMute };
    const uint16_t maxes[4] = { 100u, 255u, 1000u, 2u };
    const uint16_t curs[4] = { 64u, 128u, 420u, kAudioMuteOff };
    for (int i = 0; i < 4; ++i) {
        uint8_t rx[kGetVcpReplyLen] {};
        build_vcp_reply_bytes(vcps[i], 0x00u, 0x00u, maxes[i], curs[i], rx);
        uint32_t totalLen = 0u;
        CHECK(ddc_reply_total_len(rx[0], rx[1], &totalLen) && totalLen == kGetVcpReplyLen);
        VcpReply r {};
        CHECK(decode_vcp_reply(rx, sizeof(rx), vcps[i], &r));
        CHECK(vcp_reply_sane(r));
        CHECK(r.vcp == vcps[i] && r.maxValue == maxes[i] && r.curValue == curs[i]);
    }

    // Reject bad checksum, mismatched VCP, truncated buffer, unsupported result code, max==0, cur>max.
    uint8_t badRx[kGetVcpReplyLen] {};
    VcpReply r {};
    build_vcp_reply_bytes(kVcpBrightness, 0x00u, 0x00u, 100u, 50u, badRx);
    badRx[10] ^= 0x80u;
    CHECK(!decode_vcp_reply(badRx, sizeof(badRx), kVcpBrightness, &r));

    build_vcp_reply_bytes(kVcpContrast, 0x00u, 0x00u, 100u, 50u, badRx);
    CHECK(!decode_vcp_reply(badRx, sizeof(badRx), kVcpBrightness, &r));
    CHECK(!decode_vcp_reply(badRx, kGetVcpReplyLen - 1u, kVcpContrast, &r));

    build_vcp_reply_bytes(kVcpBrightness, 0x01u, 0x00u, 100u, 50u, badRx);
    CHECK(!decode_vcp_reply(badRx, sizeof(badRx), kVcpBrightness, &r));
    CHECK(r.resultCode == 0x01u && !vcp_reply_sane(r));

    build_vcp_reply_bytes(kVcpBrightness, 0x00u, 0x00u, 0u, 0u, badRx);
    CHECK(decode_vcp_reply(badRx, sizeof(badRx), kVcpBrightness, &r));
    CHECK(!vcp_reply_sane(r));

    build_vcp_reply_bytes(kVcpBrightness, 0x00u, 0x00u, 100u, 101u, badRx);
    CHECK(decode_vcp_reply(badRx, sizeof(badRx), kVcpBrightness, &r));
    CHECK(!vcp_reply_sane(r));

    // Capabilities reply chunk decoding (normal + terminal empty chunk).
    const char *frag = "(vcp(10 12 62))";
    const uint32_t fragLen = static_cast<uint32_t>(std::strlen(frag));
    uint8_t capBuf[64] {};
    capBuf[0] = kDdcAddrWrite8;
    capBuf[1] = static_cast<uint8_t>(0x80u | (3u + fragLen));
    capBuf[2] = kCmdCapsReply;
    capBuf[3] = 0x00u;
    capBuf[4] = 0x00u;
    std::memcpy(capBuf + 5u, frag, fragLen);
    capBuf[5u + fragLen] = xor_checksum(kHostReplySeed, capBuf, 5u + fragLen);
    const uint8_t *outData = nullptr;
    uint32_t outLen = 0u;
    CHECK(decode_caps_reply(capBuf, 6u + fragLen, 0u, &outData, &outLen));
    CHECK(outLen == fragLen && std::memcmp(outData, frag, fragLen) == 0);
    CHECK(!decode_caps_reply(capBuf, 6u + fragLen, 1u, &outData, &outLen));

    return 0;
}

int test_capability_gating_mute_fallback_and_hdr10() {
    // Non-DDC monitor / TV / KVM: invalid probes expose ZERO parameters (fail closed).
    DisplayDdcState nonDdc {};
    VcpReply bad {};
    CHECK(!nonDdc.apply_continuous_probe(kParamBrightness, bad, 1000u));
    CHECK(!nonDdc.apply_continuous_probe(kParamContrast, bad, 1000u));
    CHECK(!nonDdc.apply_continuous_probe(kParamSpeakerVolume, bad, 1000u));
    CHECK(!nonDdc.apply_mute_probe(bad, 1000u));
    CHECK(!nonDdc.has_any_verified_param());
    CHECK(!nonDdc.request_set_param(kParamBrightness, 50u, 1100u));
    CHECK(!nonDdc.request_set_param(kParamAudioMute, kAudioMuteOn, 1100u));

    // Monitor with VCP 0x10 + 0x62 verified, but VCP 0x8D unsupported -> mute falls back to 0x62 = 0.
    DisplayDdcState st {};
    VcpReply rBr { true, 0u, kVcpBrightness, 0u, 100u, 70u };
    VcpReply rVol { true, 0u, kVcpSpeakerVolume, 0u, 100u, 65u };
    VcpReply rMuteUnsupported { false, 1u, kVcpAudioMute, 0u, 0u, 0u };
    CHECK(st.apply_continuous_probe(kParamBrightness, rBr, 1000u));
    CHECK(st.apply_continuous_probe(kParamSpeakerVolume, rVol, 1000u));
    CHECK(st.apply_mute_probe(rMuteUnsupported, 1000u));
    CHECK(!st.muteViaVcp8D && st.muteFallbackToVol62);
    CHECK(st.ch[kParamAudioMute].supported && st.ch[kParamAudioMute].cachedValue == kAudioMuteOff);
    CHECK(!st.ch[kParamContrast].supported);  // Never fake unprobed contrast.

    // Mute -> translates to VCP 0x62 = 0 while saving 65.
    uint16_t clamped = 0u;
    CHECK(st.request_set_param(kParamAudioMute, kAudioMuteOn, 1050u, &clamped));
    CHECK(clamped == kAudioMuteOn && st.muted && st.savedVolumeBeforeMute == 65u);
    PendingWrite pw {};
    CHECK(st.pop_next_pending_write(1050u, &pw));
    CHECK(pw.param == kParamAudioMute && pw.vcp == kVcpSpeakerVolume && pw.wireValue == 0u);
    st.complete_write(pw, XferStatus::kOk, 1060u);
    CHECK(st.ch[kParamSpeakerVolume].cachedValue == 0u);

    // Unmute -> translates to VCP 0x62 = 65 (restored volume!).
    CHECK(st.request_set_param(kParamAudioMute, kAudioMuteOff, 1100u, &clamped));
    CHECK(clamped == kAudioMuteOff && !st.muted);
    CHECK(st.pop_next_pending_write(1100u, &pw));
    CHECK(pw.param == kParamAudioMute && pw.vcp == kVcpSpeakerVolume && pw.wireValue == 65u);
    st.complete_write(pw, XferStatus::kOk, 1110u);
    CHECK(st.ch[kParamSpeakerVolume].cachedValue == 65u);

    // Native VCP 0x8D monitor emits VCP 0x8D directly.
    DisplayDdcState nativeMute {};
    VcpReply rMuteOk { true, 0u, kVcpAudioMute, 0u, 2u, kAudioMuteOff };
    CHECK(nativeMute.apply_mute_probe(rMuteOk, 1000u));
    CHECK(nativeMute.muteViaVcp8D && !nativeMute.muteFallbackToVol62);
    CHECK(nativeMute.request_set_param(kParamAudioMute, kAudioMuteOn, 1020u));
    CHECK(nativeMute.pop_next_pending_write(1020u, &pw));
    CHECK(pw.vcp == kVcpAudioMute && pw.wireValue == kAudioMuteOn);

    // HDR10 PQ lock guard: VCP 0x10 NAK during HDR10 locks HDR brightness without tripping global breaker.
    st.set_hdr10_active(true);
    CHECK(st.request_set_param(kParamBrightness, 80u, 2000u));
    CHECK(st.pop_next_pending_write(2000u, &pw));
    CHECK(pw.isHdrBrightness);
    st.complete_write(pw, XferStatus::kNack, 2020u);
    CHECK(st.hdrBrightnessLocked);
    CHECK(!st.breaker.tripped && st.breaker.consecutiveFailures == 0u);
    CHECK(!st.request_set_param(kParamBrightness, 40u, 2050u));       // Locked in HDR10
    CHECK(st.request_set_param(kParamSpeakerVolume, 55u, 2050u));    // Volume still works!
    st.set_hdr10_active(false);
    CHECK(!st.hdrBrightnessLocked);
    CHECK(st.request_set_param(kParamBrightness, 40u, 2100u));       // Unlocked on SDR return

    return 0;
}

int test_coalescing_throttle_and_breaker() {
    DisplayDdcState st {};
    VcpReply rBr { true, 0u, kVcpBrightness, 0u, 100u, 50u };
    CHECK(st.apply_continuous_probe(kParamBrightness, rBr, 1000u));

    // 0 Hz idle polling / >= 2s read cache throttle.
    CHECK(!st.should_refresh_read_cache(kParamBrightness, 1500u));
    CHECK(!st.should_refresh_read_cache(kParamBrightness, 2999u));
    CHECK(st.should_refresh_read_cache(kParamBrightness, 3000u));

    // Coalescing latest-value-wins: 10 -> 25 -> 40 -> 92 -> 150 (clamped to 100) collapses into 1 write.
    uint16_t clamped = 0u;
    CHECK(st.request_set_param(kParamBrightness, 10u, 1010u));
    CHECK(st.request_set_param(kParamBrightness, 25u, 1020u));
    CHECK(st.request_set_param(kParamBrightness, 40u, 1030u));
    CHECK(st.request_set_param(kParamBrightness, 150u, 1040u, &clamped));
    CHECK(clamped == 100u);

    PendingWrite pw {};
    CHECK(st.pop_next_pending_write(1045u, &pw));
    CHECK(pw.vcp == kVcpBrightness && pw.wireValue == 100u);
    // Update arriving while write is in flight sets pendingDirty again.
    CHECK(st.request_set_param(kParamBrightness, 60u, 1055u));
    CHECK(st.request_set_param(kParamBrightness, 72u, 1060u));
    st.complete_write(pw, XferStatus::kOk, 1070u);
    CHECK(st.pop_next_pending_write(1070u, &pw));
    CHECK(pw.wireValue == 72u);
    st.complete_write(pw, XferStatus::kOk, 1080u);
    CHECK(!st.pop_next_pending_write(1080u, &pw));

    // EEPROM VCP 0x0C save debounce (>= 2s idle).
    CHECK(st.request_commit(2000u));
    CHECK(!st.should_send_save_now(3999u));
    CHECK(st.should_send_save_now(4000u));
    st.mark_save_sent(4000u);
    CHECK(!st.should_send_save_now(4500u));

    // External userspace snoop keeps cached slider synchronized.
    ParamId updated = kParamCount;
    CHECK(st.apply_external_set_vcp(kVcpBrightness, 33u, 5000u, &updated));
    CHECK(updated == kParamBrightness && st.ch[kParamBrightness].cachedValue == 33u);
    CHECK(!st.apply_external_set_vcp(kVcpBrightness, 33u, 5010u, &updated));

    DdcCiPacing pacing {};
    CHECK(pacing.wait_ms(1000u) == 0u);
    pacing.after_set_vcp(1000u);
    CHECK(pacing.wait_ms(1049u) == 1u);
    CHECK(pacing.wait_ms(1050u) == 0u);
    pacing.after_save(2000u);
    CHECK(pacing.wait_ms(2199u) == 1u);
    CHECK(pacing.wait_ms(2200u) == 0u);

    // 3-failure NAK circuit breaker with exponential backoff: 5s -> 30s -> 120s.
    CHECK(st.breaker.allows_io(10000u));
    st.breaker.record_failure(10000u);
    CHECK(!st.breaker.tripped && st.breaker.allows_io(10000u));
    st.breaker.record_failure(10100u);
    CHECK(!st.breaker.tripped && st.breaker.allows_io(10100u));
    st.breaker.record_failure(10200u);
    CHECK(st.breaker.tripped);
    CHECK(!st.breaker.allows_io(15199u));
    CHECK(st.breaker.allows_io(15200u));  // +5s

    st.breaker.record_failure(15200u);
    CHECK(!st.breaker.allows_io(45199u));
    CHECK(st.breaker.allows_io(45200u));  // +30s

    st.breaker.record_failure(45200u);
    CHECK(!st.breaker.allows_io(165199u));
    CHECK(st.breaker.allows_io(165200u)); // +120s

    // HPD reconnect / S3 wake immediately clears breaker.
    st.on_hpd_reconnect_or_wake();
    CHECK(!st.breaker.tripped && st.breaker.allows_io(45300u));

    return 0;
}

// ---- Mock DCN 4.1 DC_I2C Controller (enforces dcn41_allow_write + 40ms lock-release invariant) --

struct FakeDcI2c {
    dcn41_allow_state allow {};
    bool lockHeld = false;
    bool hwArbOwned = false;
    uint32_t lockAcquires = 0u;
    uint32_t lockReleases = 0u;
    uint32_t sleepCalls = 0u;
    uint32_t lastSleepMs = 0u;
    bool sleptWithLockHeld = false;
    bool sleptWithHwArbOwned = false;
    uint32_t allowRefusals = 0u;
    uint32_t regWriteCount = 0u;

    uint32_t ctl = 0u;
    uint32_t arb = 0u;
    uint32_t swStatus = 0u;
    uint32_t txn[4] {};
    uint8_t fifo[256] {};
    uint32_t fifoIdx = 0u;
    uint32_t lastTxnCount = 0u;
    uint8_t lastWriteBytes[132] {};
    uint32_t lastWriteLen = 0u;
    uint8_t replyPayload[132] {};
    uint32_t replyPayloadLen = 0u;
    bool forceNack = false;

    void init() {
        const uint32_t segs[5] = {
            dcn41_allow_expected_segs[0], dcn41_allow_expected_segs[1],
            dcn41_allow_expected_segs[2], dcn41_allow_expected_segs[3],
            dcn41_allow_expected_segs[4]
        };
        assert(dcn41_allow_init(&allow, segs, DCN41_ALLOW_BAR5_DWORDS) == 0);
    }

    static void cb_lock(void *c) {
        auto *f = static_cast<FakeDcI2c *>(c);
        assert(!f->lockHeld);
        f->lockHeld = true;
        ++f->lockAcquires;
    }

    static void cb_unlock(void *c) {
        auto *f = static_cast<FakeDcI2c *>(c);
        assert(f->lockHeld);
        f->lockHeld = false;
        ++f->lockReleases;
    }

    static uint32_t cb_rd(void *c, uint32_t baseIdx, uint32_t off) {
        auto *f = static_cast<FakeDcI2c *>(c);
        if (baseIdx == 1u && off == RDNA4DR_MICROSECOND_TIME_BASE_DIV) {
            return (2u << 8) | 100u;  // 100 MHz ref, div 2
        }
        if (baseIdx != 2u) return 0xFFFFFFFFu;
        if (off == RDNA4DR_I2C_ARBITRATION) return f->arb;
        if (off == RDNA4DR_I2C_SW_STATUS) return f->swStatus;
        if (off == RDNA4DR_DIO_MEM_PWR_CTRL || off == RDNA4DR_DIO_MEM_PWR_STATUS) return 0u;
        if (off == RDNA4DR_I2C_DATA) {
            const uint8_t b = (f->fifoIdx < 256u) ? f->fifo[f->fifoIdx++] : 0xFFu;
            return static_cast<uint32_t>(b) << RDNA4DR_DATA_SHIFT;
        }
        return 0u;
    }

    static bool cb_wr2(void *c, uint32_t off, uint32_t val) {
        auto *f = static_cast<FakeDcI2c *>(c);
        const uint32_t absAddr = dcn41_allow_expected_segs[2] + off;
        if (!dcn41_allow_write(&f->allow, absAddr, val, "test-ddc-i2c")) {
            ++f->allowRefusals;
            return false;
        }
        ++f->regWriteCount;

        if (off == RDNA4DR_I2C_ARBITRATION) {
            if (val & RDNA4DR_ARB_SW_DONE_USING) {
                f->hwArbOwned = false;
                f->arb = 0u;
            } else if (val & RDNA4DR_ARB_SW_USE_REQ) {
                f->hwArbOwned = true;
                f->arb = (1u << RDNA4DR_ARB_RW_STATUS_SHIFT) | RDNA4DR_ARB_SW_USE_REQ;
            }
            return true;
        }
        if (off >= RDNA4DR_I2C_TRANSACTION0 && off < RDNA4DR_I2C_TRANSACTION0 + 4u) {
            f->txn[off - RDNA4DR_I2C_TRANSACTION0] = val;
            return true;
        }
        if (off == RDNA4DR_I2C_DATA) {
            if (val & RDNA4DR_DATA_INDEX_WRITE) {
                f->fifoIdx = (val >> RDNA4DR_DATA_INDEX_SHIFT) & 0xFFu;
            }
            if (!(val & RDNA4DR_DATA_READ)) {
                if (f->fifoIdx < 256u) {
                    f->fifo[f->fifoIdx++] = static_cast<uint8_t>((val >> RDNA4DR_DATA_SHIFT) & 0xFFu);
                }
            }
            return true;
        }
        if (off == RDNA4DR_I2C_CONTROL) {
            f->ctl = val;
            if (val & RDNA4DR_CTL_GO) {
                f->lastTxnCount = ((val >> RDNA4DR_CTL_TXN_COUNT_SHIFT) & 3u) + 1u;
                if (f->forceNack) {
                    f->swStatus = RDNA4DR_ST_NACK;
                } else {
                    f->swStatus = RDNA4DR_ST_DONE;
                    // Capture first write txn bytes and inject mock reply after pushed FIFO bytes.
                    uint32_t readStart = f->fifoIdx;
                    if (!(f->txn[0] & RDNA4DR_TXN_READ)) {
                        const uint32_t wcnt = (f->txn[0] >> RDNA4DR_TXN_COUNT_SHIFT) & 0xFFu;
                        f->lastWriteLen = (1u + wcnt <= sizeof(f->lastWriteBytes)) ? (1u + wcnt) : 0u;
                        for (uint32_t i = 0u; i < f->lastWriteLen; ++i) {
                            f->lastWriteBytes[i] = f->fifo[i];
                        }
                    }
                    for (uint32_t t = 0u; t < f->lastTxnCount; ++t) {
                        if (f->txn[t] & RDNA4DR_TXN_READ) {
                            const uint32_t rcnt = (f->txn[t] >> RDNA4DR_TXN_COUNT_SHIFT) & 0xFFu;
                            for (uint32_t i = 0u; i < rcnt && readStart + i < 256u; ++i) {
                                f->fifo[readStart + i] = (i < f->replyPayloadLen) ? f->replyPayload[i] : 0x6Eu;
                            }
                        }
                    }
                }
            }
            return true;
        }
        return true;
    }

    static uint64_t cb_now_us(void *) { return 0u; }
    static void cb_delay_us(void *, uint32_t) {}
    static void cb_sleep_ms(void *c, uint32_t ms) {
        auto *f = static_cast<FakeDcI2c *>(c);
        ++f->sleepCalls;
        f->lastSleepMs = ms;
        if (f->lockHeld) f->sleptWithLockHeld = true;
        if (f->hwArbOwned) f->sleptWithHwArbOwned = true;
    }
};

int test_dc_i2c_transport_and_lock_release() {
    FakeDcI2c fake {};
    fake.init();

    DcI2cHw hw {};
    hw.cookie = &fake;
    hw.lock = &FakeDcI2c::cb_lock;
    hw.unlock = &FakeDcI2c::cb_unlock;
    hw.rd = &FakeDcI2c::cb_rd;
    hw.wr2 = &FakeDcI2c::cb_wr2;
    hw.nowUs = &FakeDcI2c::cb_now_us;
    hw.delayUs = &FakeDcI2c::cb_delay_us;
    hw.sleepMs = &FakeDcI2c::cb_sleep_ms;

    // Test across all 4 DDC lines 0..3 with 0x6E replyAddress normalization + 40 ms delay.
    uint8_t tx[kGetVcpTxLen] {};
    encode_get_vcp(kVcpBrightness, tx);
    build_vcp_reply_bytes(kVcpBrightness, 0x00u, 0x00u, 100u, 85u, fake.replyPayload);
    fake.replyPayloadLen = kGetVcpReplyLen;

    for (uint32_t line = 0u; line < kMaxDdcLines; ++line) {
        uint8_t rx[64] {};
        TransportReq req {};
        req.sendType = kTxnSimple;
        req.replyType = kTxnDdcCiReply;
        req.sendAddress = 0x6Eu;
        req.replyAddress = (line & 1u) ? 0x6Fu : 0x6Eu;  // Both 0x6E and 0x6F conventions
        req.minReplyDelayMs = kGetVcpDelayMs;
        req.sendBuf = tx;
        req.sendBytes = sizeof(tx);
        req.replyBuf = rx;
        req.replyBytes = sizeof(rx);

        const TransportResult res = dc_i2c_execute(hw, line, req);
        CHECK(res.status == XferStatus::kOk);
        CHECK(res.sendBytesDone == kGetVcpTxLen);
        CHECK(res.replyBytesDone == kGetVcpReplyLen);  // Embedded length parsed cleanly!
        CHECK(fake.lastWriteLen == 1u + kGetVcpTxLen && fake.lastWriteBytes[0] == 0x6Eu);
        VcpReply parsed {};
        CHECK(decode_vcp_reply(rx, res.replyBytesDone, kVcpBrightness, &parsed));
        CHECK(parsed.maxValue == 100u && parsed.curValue == 85u);
    }

    // Critical 40 ms lock-release invariant: BOTH gDcnI2cLock and HW arb released during sleep!
    CHECK(fake.sleepCalls == kMaxDdcLines && fake.lastSleepMs == kGetVcpDelayMs);
    CHECK(!fake.sleptWithLockHeld);
    CHECK(!fake.sleptWithHwArbOwned);
    CHECK(!fake.lockHeld && !fake.hwArbOwned);
    CHECK(fake.lockAcquires == fake.lockReleases && fake.lockAcquires == 2u * kMaxDdcLines);
    CHECK(fake.allowRefusals == 0u && fake.regWriteCount > 0u);

    // 128-byte EDID read (0x50) via combined repeated-START transaction.
    for (uint32_t i = 0u; i < 128u; ++i) fake.replyPayload[i] = static_cast<uint8_t>(i ^ 0xA5u);
    fake.replyPayloadLen = 128u;
    uint8_t edidOff = 0u;
    uint8_t edidRx[128] {};
    TransportReq edidReq {};
    edidReq.sendType = kTxnCombined;
    edidReq.replyType = kTxnCombined;
    edidReq.sendAddress = 0xA0u;
    edidReq.replyAddress = 0xA1u;
    edidReq.sendBuf = &edidOff;
    edidReq.sendBytes = 1u;
    edidReq.replyBuf = edidRx;
    edidReq.replyBytes = 128u;
    const TransportResult edidRes = dc_i2c_execute(hw, 1u, edidReq);
    CHECK(edidRes.status == XferStatus::kOk && edidRes.replyBytesDone == 128u);
    CHECK(edidRx[0] == 0xA5u && edidRx[127] == static_cast<uint8_t>(127u ^ 0xA5u));
    CHECK(fake.lastTxnCount == 2u && fake.allowRefusals == 0u);

    // Native DPCD rejected on HDMI DC_I2C.
    TransportReq badNative {};
    badNative.replyType = kTxnDpNative;
    badNative.replyBuf = edidRx;
    badNative.replyBytes = 4u;
    CHECK(dc_i2c_execute(hw, 0u, badNative).status == XferStatus::kUnsupported);

    return 0;
}

// ---- Mock DCN 4.1 DP_AUX0..3 Controller (tests chunking, defer sleep, preemption, allowlist) ---

struct FakeDpAux {
    dcn41_allow_state allow {};
    uint32_t inst = 0u;
    uint32_t hpd = 0u;
    bool lockHeld = false;
    bool hwArbOwned = false;
    bool sleptWithLockHeld = false;
    bool sleptWithHwArbOwned = false;
    uint64_t nowUsVal = 1000ULL;
    uint32_t sleepCalls = 0u;
    uint32_t delayUsCalls = 0u;
    uint32_t deferSleepCount = 0u;
    uint32_t allowRefusals = 0u;
    bool preempted = false;
    uint32_t preemptAfterDefers = 0u;
    uint32_t injectDefersRemaining = 0u;
    bool forcePartialWrite = false;

    uint32_t arb = 0u;
    uint32_t swCntl = 0u;
    uint32_t swStat = 0u;
    uint8_t txFifo[32] {};
    uint32_t txIdx = 0u;
    uint8_t rxFifo[32] {};
    uint32_t rxIdx = 0u;
    uint32_t rxLen = 0u;

    std::vector<uint8_t> actionsSeen;
    std::vector<uint8_t> i2cWritten;
    std::vector<uint8_t> i2cReplyStream;
    size_t i2cReplyPos = 0u;

    void init(uint32_t auxIdx, uint32_t hpdIdx) {
        inst = auxIdx;
        hpd = hpdIdx;
        const uint32_t segs[5] = {
            dcn41_allow_expected_segs[0], dcn41_allow_expected_segs[1],
            dcn41_allow_expected_segs[2], dcn41_allow_expected_segs[3],
            dcn41_allow_expected_segs[4]
        };
        assert(dcn41_allow_init(&allow, segs, DCN41_ALLOW_BAR5_DWORDS) == 0);
    }

    static void cb_lock(void *c) {
        auto *f = static_cast<FakeDpAux *>(c);
        assert(!f->lockHeld);
        f->lockHeld = true;
    }

    static void cb_unlock(void *c) {
        auto *f = static_cast<FakeDpAux *>(c);
        assert(f->lockHeld);
        f->lockHeld = false;
    }

    static uint32_t cb_rd_seg2(void *c, uint32_t off) {
        auto *f = static_cast<FakeDpAux *>(c);
        if (off == detail::hpd_reg_off(f->hpd)) return 0x12u;  // Connected + sensed
        const uint32_t base = detail::aux_reg_off(f->inst, 0u);
        if (off == base + kAuxRegArbControl) return f->arb;
        if (off == base + kAuxRegSwControl) return f->swCntl;
        if (off == base + kAuxRegSwStatus) return f->swStat;
        if (off == base + kAuxRegSwData) {
            if (f->rxIdx == 0u) {
                const uint8_t replyHdr = (f->rxLen > 0u) ? f->rxFifo[f->rxIdx++] : 0x10u;
                return static_cast<uint32_t>(replyHdr) << 8;
            }
            const uint8_t b = (f->rxIdx < f->rxLen) ? f->rxFifo[f->rxIdx++] : 0u;
            return static_cast<uint32_t>(b) << 8;
        }
        return 0u;
    }

    static bool cb_wr_seg2(void *c, uint32_t off, uint32_t val) {
        auto *f = static_cast<FakeDpAux *>(c);
        const uint32_t absAddr = dcn41_allow_expected_segs[2] + off;
        if (!dcn41_allow_write(&f->allow, absAddr, val, "test-ddc-aux")) {
            ++f->allowRefusals;
            return false;
        }
        const uint32_t base = detail::aux_reg_off(f->inst, 0u);
        if (off == base + kAuxRegArbControl) {
            if (val & 0x20000u) {
                f->hwArbOwned = false;
                f->arb = 0u;
            } else if (val & 0x10000u) {
                f->hwArbOwned = true;
                f->arb = (1u << 2) | 0x10000u;
            }
            return true;
        }
        if (off == base + kAuxRegIntAck) {
            f->swStat = 0u;
            return true;
        }
        if (off == base + kAuxRegSwData) {
            if (val == 0x80000001u) {
                f->rxIdx = 0u;
                return true;
            }
            if (val & 0x80000000u) f->txIdx = 0u;
            if (f->txIdx < sizeof(f->txFifo)) {
                f->txFifo[f->txIdx++] = static_cast<uint8_t>((val >> 8) & 0xFFu);
            }
            return true;
        }
        if (off == base + kAuxRegSwControl) {
            f->swCntl = val & ~1u;
            if (val & 1u) {
                const uint32_t totalBytes = (val >> 16) & 0x1Fu;
                const uint8_t action = f->txFifo[0] & 0xF0u;
                const uint8_t dataLen = (totalBytes >= 4u) ? static_cast<uint8_t>(f->txFifo[3] + 1u) : 0u;
                f->actionsSeen.push_back(action);

                if (f->injectDefersRemaining > 0u) {
                    --f->injectDefersRemaining;
                    // An I2C_DEFER on a write means the sink took the bytes and is still sending them.
                    if ((action & 0x30u) == 0u) {
                        for (uint8_t i = 0u; i < dataLen; ++i) f->i2cWritten.push_back(f->txFifo[4u + i]);
                    }
                    f->rxFifo[0] = static_cast<uint8_t>(kAuxReplyI2cDefer << 4);
                    f->rxLen = 1u;
                    f->swStat = 1u | (1u << 24);
                    return true;
                }

                const bool isWrite = (action & 0x10u) == 0u;
                if (isWrite) {
                    uint8_t accept = dataLen;
                    if (f->forcePartialWrite && dataLen > 4u) {
                        accept = 4u;
                        f->forcePartialWrite = false;
                        for (uint8_t i = 0u; i < accept; ++i) f->i2cWritten.push_back(f->txFifo[4u + i]);
                        f->rxFifo[0] = 0x00u;  // ACK
                        f->rxFifo[1] = accept;
                        f->rxLen = 2u;
                        f->swStat = 1u | (2u << 24);
                    } else {
                        for (uint8_t i = 0u; i < dataLen; ++i) f->i2cWritten.push_back(f->txFifo[4u + i]);
                        f->rxFifo[0] = 0x00u;  // ACK
                        f->rxLen = 1u;
                        f->swStat = 1u | (1u << 24);
                    }
                } else {
                    f->rxFifo[0] = 0x00u;  // ACK
                    uint8_t copied = 0u;
                    for (uint8_t i = 0u; i < dataLen; ++i) {
                        if (f->i2cReplyPos < f->i2cReplyStream.size()) {
                            f->rxFifo[1u + i] = f->i2cReplyStream[f->i2cReplyPos++];
                            ++copied;
                        }
                    }
                    f->rxLen = 1u + copied;
                    f->swStat = 1u | (f->rxLen << 24);
                }
            }
            return true;
        }
        return true;
    }

    static uint64_t cb_now_us(void *c) {
        return static_cast<FakeDpAux *>(c)->nowUsVal;
    }

    static void cb_delay_us(void *c, uint32_t us) {
        auto *f = static_cast<FakeDpAux *>(c);
        ++f->delayUsCalls;
        f->nowUsVal += us;
    }

    static void cb_sleep_ms(void *c, uint32_t ms) {
        auto *f = static_cast<FakeDpAux *>(c);
        ++f->sleepCalls;
        f->nowUsVal += static_cast<uint64_t>(ms) * 1000ULL;
        if (ms == kAuxDeferSleepMs) {
            ++f->deferSleepCount;
            if (f->preemptAfterDefers > 0u && f->deferSleepCount >= f->preemptAfterDefers) {
                f->preempted = true;
            }
        } else {
            if (f->lockHeld) f->sleptWithLockHeld = true;
            if (f->hwArbOwned) f->sleptWithHwArbOwned = true;
        }
    }

    static bool cb_preempted(void *c) {
        return static_cast<FakeDpAux *>(c)->preempted;
    }
};

int test_dp_aux_chunking_defer_and_preemption() {
    CHECK(!aux_bus_gated(false, false));
    CHECK(aux_bus_gated(true, false));
    CHECK(aux_bus_gated(false, true));
    CHECK(aux_bus_gated(true, true));

    // 1. Multi-chunk (>16 B) write with partial ACK + 40 ms lock-released delay + 38 B DDC/CI reply.
    FakeDpAux fake {};
    fake.init(/*auxIdx=*/2u, /*hpdIdx=*/2u);
    fake.forcePartialWrite = true;
    fake.injectDefersRemaining = 5u;  // 5 x 1 ms sleep-based I2C_DEFER retries

    uint8_t bigTx[24] {};
    for (uint8_t i = 0u; i < sizeof(bigTx); ++i) bigTx[i] = static_cast<uint8_t>(0x30u + i);

    // Construct a 38-byte capabilities reply (exceeds 16 B AUX chunk -> 2B hdr + 16B + 16B + 4B + STOP).
    const char *capsPayload = "(prot(monitor)vcp(10 12 62 8D))";  // 31 bytes
    const uint32_t capsLen = static_cast<uint32_t>(std::strlen(capsPayload));
    std::vector<uint8_t> replyBytes(6u + capsLen, 0u);
    replyBytes[0] = kDdcAddrWrite8;
    replyBytes[1] = static_cast<uint8_t>(0x80u | (3u + capsLen));
    replyBytes[2] = kCmdCapsReply;
    replyBytes[3] = 0x00u;
    replyBytes[4] = 0x00u;
    std::memcpy(replyBytes.data() + 5u, capsPayload, capsLen);
    replyBytes[5u + capsLen] = xor_checksum(kHostReplySeed, replyBytes.data(), 5u + capsLen);
    fake.i2cReplyStream = replyBytes;

    DpAuxHw hw {};
    hw.cookie = &fake;
    hw.lock = &FakeDpAux::cb_lock;
    hw.unlock = &FakeDpAux::cb_unlock;
    hw.rdSeg2 = &FakeDpAux::cb_rd_seg2;
    hw.wrSeg2 = &FakeDpAux::cb_wr_seg2;
    hw.nowUs = &FakeDpAux::cb_now_us;
    hw.delayUs = &FakeDpAux::cb_delay_us;
    hw.sleepMs = &FakeDpAux::cb_sleep_ms;
    hw.isPreempted = &FakeDpAux::cb_preempted;

    uint8_t rxBuf[64] {};
    TransportReq req {};
    req.sendType = kTxnSimple;
    req.replyType = kTxnDdcCiReply;
    req.sendAddress = 0x6Eu;
    req.replyAddress = 0x6Eu;
    req.minReplyDelayMs = kGetVcpDelayMs;
    req.sendBuf = bigTx;
    req.sendBytes = sizeof(bigTx);
    req.replyBuf = rxBuf;
    req.replyBytes = sizeof(rxBuf);

    const TransportResult res = dp_aux_execute(hw, 2u, 2u, /*mstActive=*/false, req);
    CHECK(res.status == XferStatus::kOk);
    CHECK(res.sendBytesDone == sizeof(bigTx));
    CHECK(res.replyBytesDone == replyBytes.size());
    CHECK(fake.i2cWritten.size() == sizeof(bigTx));
    CHECK(std::memcmp(fake.i2cWritten.data(), bigTx, sizeof(bigTx)) == 0);
    CHECK(std::memcmp(rxBuf, replyBytes.data(), replyBytes.size()) == 0);

    // Verify MOT=1 (0x40/0x50) and MOT=0 STOP (0x00/0x10) framing.
    CHECK(fake.actionsSeen.front() == kAuxI2cWriteMot);
    CHECK(fake.actionsSeen.back() == kAuxI2cReadStop);
    bool sawWriteStop = false;
    bool sawReadMot = false;
    for (uint8_t a : fake.actionsSeen) {
        if (a == kAuxI2cWriteStop) sawWriteStop = true;
        if (a == kAuxI2cReadMot) sawReadMot = true;
    }
    // The deferred write is followed by status updates, never by the same bytes again.
    CHECK(fake.actionsSeen[1] == (kAuxI2cWriteMot | kAuxI2cWriteStatusUpdate));
    CHECK(fake.actionsSeen[5] == (kAuxI2cWriteMot | kAuxI2cWriteStatusUpdate));
    CHECK(sawWriteStop && sawReadMot);

    // Verify sleep-based I2C_DEFER (ZERO busy-spin delayUs during defer!) and 40 ms lock release.
    CHECK(fake.deferSleepCount == 5u);
    CHECK(fake.delayUsCalls == 0u);
    CHECK(!fake.sleptWithLockHeld && !fake.sleptWithHwArbOwned);
    CHECK(!fake.lockHeld && !fake.hwArbOwned);
    CHECK(fake.allowRefusals == 0u);

    // 2. Modeset/HPD immediate preemption during I2C_DEFER loop releases lock & HW arb.
    FakeDpAux pre {};
    pre.init(/*auxIdx=*/1u, /*hpdIdx=*/1u);
    pre.injectDefersRemaining = 100u;
    pre.preemptAfterDefers = 2u;
    hw.cookie = &pre;
    uint8_t tx5[kGetVcpTxLen] {};
    encode_get_vcp(kVcpBrightness, tx5);
    req.sendBuf = tx5;
    req.sendBytes = sizeof(tx5);
    req.replyType = kTxnNone;
    const TransportResult preRes = dp_aux_execute(hw, 1u, 1u, false, req);
    CHECK(preRes.status == XferStatus::kPreempted);
    CHECK(pre.deferSleepCount == 2u);
    CHECK(!pre.lockHeld && !pre.hwArbOwned);

    // 3. Unbounded I2C_DEFER is strictly capped at <= 40 ms.
    FakeDpAux cap {};
    cap.init(/*auxIdx=*/3u, /*hpdIdx=*/3u);
    cap.injectDefersRemaining = 500u;
    hw.cookie = &cap;
    const TransportResult capRes = dp_aux_execute(hw, 3u, 3u, false, req);
    CHECK(capRes.status == XferStatus::kTimeout);
    CHECK(cap.deferSleepCount <= kAuxDeferMaxBudgetMs);
    CHECK(!cap.lockHeld && !cap.hwArbOwned);

    // 4. MST direct AUX DDC/CI fails closed; userspace link-config DPCD write denied.
    CHECK(dp_aux_execute(hw, 0u, 0u, /*mstActive=*/true, req).status == XferStatus::kUnsupported);

    uint8_t linkByte = 0x01u;
    TransportReq dpcdWrite {};
    dpcdWrite.sendType = kTxnDpNative;
    dpcdWrite.sendAddress = 0x00100u;
    dpcdWrite.sendBuf = &linkByte;
    dpcdWrite.sendBytes = 1u;
    dpcdWrite.fromUserspace = true;
    CHECK(dp_aux_execute(hw, 0u, 0u, false, dpcdWrite).status == XferStatus::kDenied);
    dpcdWrite.sendAddress = 0x00600u;
    CHECK(dp_aux_execute(hw, 0u, 0u, false, dpcdWrite).status == XferStatus::kDenied);

    return 0;
}

int test_dekker_quiesce_barrier() {
    QuiesceState q {};
    CHECK(q.is_quiesced() && !q.is_stopping());
    CHECK(q.enter_io());
    CHECK(!q.is_quiesced());
    CHECK(!q.begin_quiesce());
    CHECK(!q.enter_io());  // Blocked once stopping is published.
    q.leave_io();
    CHECK(q.is_quiesced());
    q.rearm();
    CHECK(q.enter_io());
    q.leave_io();

    // Multithreaded Dekker stress: racing I/O workers vs quiesce cycles must never leak inFlight.
    std::atomic<bool> done { false };
    std::atomic<uint32_t> enteredAfterQuiesce { 0u };
    std::atomic<bool> quiescedWindow { false };

    auto worker = [&]() {
        while (!done.load(std::memory_order_acquire)) {
            if (q.enter_io()) {
                if (quiescedWindow.load(std::memory_order_seq_cst)) {
                    enteredAfterQuiesce.fetch_add(1u, std::memory_order_relaxed);
                }
                q.leave_io();
            }
        }
    };

    std::thread t1(worker);
    std::thread t2(worker);
    for (int round = 0; round < 200; ++round) {
        (void)q.begin_quiesce();
        while (!q.is_quiesced()) {
            std::this_thread::yield();
        }
        quiescedWindow.store(true, std::memory_order_seq_cst);
        std::this_thread::yield();
        quiescedWindow.store(false, std::memory_order_seq_cst);
        q.rearm();
    }
    done.store(true, std::memory_order_release);
    t1.join();
    t2.join();
    CHECK(enteredAfterQuiesce.load() == 0u);
    CHECK(q.is_quiesced());

    return 0;
}

int test_boot_arg_policy() {
    const auto ddcDisabled = [](const BootPolicy &p) {
        return !(p.i2cEnabled && p.ddcParamHandlerEnabled);
    };

    // Default: GarnetI2CInterface, GarnetDisplayParameterHandler, and EDM capability tag all enabled.
    const BootPolicy def = compute_boot_policy(false, 0u, false, 0u, false, 0u);
    CHECK(def.i2cEnabled && def.ddcParamHandlerEnabled && def.edmCapabilityTag);
    CHECK(!ddcDisabled(def));

    // garnet-ddc=0: disables native parameter handler and EDM tag while keeping GarnetI2CInterface active.
    const BootPolicy ddcOff = compute_boot_policy(false, 0u, true, 0u, false, 0u);
    CHECK(ddcOff.i2cEnabled && !ddcOff.ddcParamHandlerEnabled && !ddcOff.edmCapabilityTag);
    CHECK(ddcDisabled(ddcOff));

    // garnet-i2c=0: full kill switch (disables I2C, parameter handler, and EDM even if garnet-ddc=1).
    const BootPolicy i2cOff = compute_boot_policy(true, 0u, true, 1u, false, 0u);
    CHECK(!i2cOff.i2cEnabled && !i2cOff.ddcParamHandlerEnabled && !i2cOff.edmCapabilityTag);
    CHECK(ddcDisabled(i2cOff));

    // Explicit garnet-ddc=1 / garnet-i2c=1 keeps the audio DDC/CI path enabled.
    const BootPolicy explicitOn = compute_boot_policy(true, 1u, true, 1u, false, 0u);
    CHECK(explicitOn.i2cEnabled && explicitOn.ddcParamHandlerEnabled);
    CHECK(!ddcDisabled(explicitOn));

    // garnet-ddc-edm=1 / 0: toggles IODisplayCapabilityString "(model(EDM))" OSData tag.
    const BootPolicy edmOn = compute_boot_policy(false, 0u, false, 0u, true, 1u);
    const BootPolicy edmOff = compute_boot_policy(false, 0u, false, 0u, true, 0u);
    CHECK(edmOn.i2cEnabled && edmOn.ddcParamHandlerEnabled && edmOn.edmCapabilityTag);
    CHECK(edmOff.i2cEnabled && edmOff.ddcParamHandlerEnabled && !edmOff.edmCapabilityTag);

    return 0;
}

int test_display_params_preserve_non_ddc_on_republish() {
    struct FakeParamEntry {
        int32_t minVal = 0;
        int32_t maxVal = 0;
        int32_t value = 0;
        uint32_t generation = 0u;
    };
    using FakeParamDict = std::map<std::string, FakeParamEntry>;

    // Classifier separates Garnet-managed DDC keys from AppleDisplay/framebuffer keys.
    CHECK(is_managed_ddc_param_key("brightness"));
    CHECK(is_managed_ddc_param_key("contrast"));
    CHECK(is_managed_ddc_param_key("speaker-volume"));
    CHECK(is_managed_ddc_param_key("audio-mute-and-screen-blank"));
    CHECK(is_managed_ddc_param_key("commit"));
    CHECK(!is_managed_ddc_param_key("bgsc"));
    CHECK(!is_managed_ddc_param_key("ggsc"));
    CHECK(!is_managed_ddc_param_key("rgsc"));
    CHECK(!is_managed_ddc_param_key("vblm"));
    CHECK(!is_managed_ddc_param_key("ownr"));
    CHECK(!is_managed_ddc_param_key(nullptr));

    // Existing AppleDisplay IODisplayParameters populated before DDC probe completes.
    const FakeParamDict initialLive = {
        { "bgsc", { 0, 65536, 65536, 1u } },
        { "ggsc", { 0, 65536, 65536, 1u } },
        { "rgsc", { 0, 65536, 65536, 1u } },
        { "vblm", { 0, 196608, 65536, 1u } },
        { "ownr", { 0, 0, 12345, 1u } },
    };

    auto runMerge = [](const FakeParamDict &liveBefore, const DisplayDdcState &st,
                       uint32_t gen, FakeParamDict &freshOut) -> bool {
        freshOut.clear();
        const VerifiedParamsSnapshot snap = snapshot_verified_params(st);
        return populate_merged_display_params(
            snap,
            [&]() -> bool {
                for (const auto &kv : liveBefore) {
                    if (is_managed_ddc_param_key(kv.first.c_str())) continue;
                    freshOut[kv.first] = kv.second;
                }
                return true;
            },
            [&](const VerifiedParamEntry &e) -> bool {
                const char *k = param_id_to_key_name(e.param);
                if (!k) return false;
                freshOut[k] = { e.minValue, e.maxValue, e.value, gen };
                return true;
            },
            [&]() -> bool {
                freshOut[kDisplayParamKeyCommit] = { 0, 1, 0, gen };
                return true;
            });
    };

    // 1. Non-DDC monitor must never publish or clobber AppleDisplay's existing params.
    DisplayDdcState ddc {};
    FakeParamDict published {};
    CHECK(!runMerge(initialLive, ddc, 2u, published));
    CHECK(published.empty());

    // 2. Verified VCPs merge with existing bgsc/ggsc/rgsc/vblm/ownr without losing any non-DDC entry.
    VcpReply rBr { true, 0u, kVcpBrightness, 0u, 100u, 40u };
    VcpReply rCt { true, 0u, kVcpContrast, 0u, 100u, 75u };
    VcpReply rVol { true, 0u, kVcpSpeakerVolume, 0u, 100u, 60u };
    VcpReply rMuteUnsupported { false, 1u, kVcpAudioMute, 0u, 0u, 0u };
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBr, 1000u));
    CHECK(ddc.apply_continuous_probe(kParamContrast, rCt, 1000u));
    CHECK(ddc.apply_continuous_probe(kParamSpeakerVolume, rVol, 1000u));
    CHECK(ddc.apply_mute_probe(rMuteUnsupported, 1000u));

    const VerifiedParamsSnapshot snap1 = snapshot_verified_params(ddc);
    CHECK(snap1.hasAny);
    CHECK(runMerge(initialLive, ddc, 2u, published));
    CHECK(published.count("bgsc") == 1u && published["bgsc"].maxVal == 65536 && published["bgsc"].generation == 1u);
    CHECK(published.count("ggsc") == 1u && published["ggsc"].maxVal == 65536 && published["ggsc"].generation == 1u);
    CHECK(published.count("rgsc") == 1u && published["rgsc"].maxVal == 65536 && published["rgsc"].generation == 1u);
    CHECK(published.count("vblm") == 1u && published["vblm"].maxVal == 196608 && published["vblm"].generation == 1u);
    CHECK(published.count("ownr") == 1u && published["ownr"].value == 12345 && published["ownr"].generation == 1u);
    CHECK(published.count("brightness") == 1u && published["brightness"].value == 40 && published["brightness"].generation == 2u);
    CHECK(published.count("contrast") == 1u && published["contrast"].value == 75 && published["contrast"].generation == 2u);
    CHECK(published.count("speaker-volume") == 1u && published["speaker-volume"].value == 60 && published["speaker-volume"].generation == 2u);
    CHECK(published.count("audio-mute-and-screen-blank") == 1u && published["audio-mute-and-screen-blank"].minVal == kAudioMuteOn);
    CHECK(published.count("commit") == 1u && published["commit"].maxVal == 1);

    // 3. Republish after external SetVCP snoop builds fresh private DDC entries, leaves previous
    //    published dictionary untouched, and continues preserving bgsc/ggsc/rgsc/vblm/ownr.
    ParamId updatedParam = kParamCount;
    CHECK(ddc.apply_external_set_vcp(kVcpBrightness, 55u, 2000u, &updatedParam));
    CHECK(updatedParam == kParamBrightness);
    const VerifiedParamsSnapshot snap2 = snapshot_verified_params(ddc);
    CHECK(snap2.signature != snap1.signature);

    FakeParamDict republished {};
    CHECK(runMerge(published, ddc, 3u, republished));
    CHECK(published["brightness"].value == 40 && published["brightness"].generation == 2u);
    CHECK(republished["brightness"].value == 55 && republished["brightness"].generation == 3u);
    CHECK(republished["bgsc"].maxVal == 65536 && republished["ggsc"].maxVal == 65536 &&
          republished["rgsc"].maxVal == 65536 && republished["vblm"].maxVal == 196608 &&
          republished["ownr"].value == 12345);

    // 4. Reprobe dropping a previously supported VCP removes the stale DDC key while preserving non-DDC entries.
    VcpReply rCtUnsupported { false, 1u, kVcpContrast, 0u, 0u, 0u };
    CHECK(!ddc.apply_continuous_probe(kParamContrast, rCtUnsupported, 3000u));
    FakeParamDict reprobed {};
    CHECK(runMerge(republished, ddc, 4u, reprobed));
    CHECK(reprobed.count("contrast") == 0u);
    CHECK(reprobed.count("brightness") == 1u && reprobed["brightness"].generation == 4u);
    CHECK(reprobed.count("bgsc") == 1u && reprobed.count("ggsc") == 1u &&
          reprobed.count("rgsc") == 1u && reprobed.count("vblm") == 1u &&
          reprobed.count("ownr") == 1u);

    return 0;
}

int test_probe_retry_backoff_modeset_rearm_and_update_recovery() {
    CHECK(is_transient_probe_status(XferStatus::kPreempted));
    CHECK(is_transient_probe_status(XferStatus::kBusy));
    CHECK(is_transient_probe_status(XferStatus::kNotReady));
    CHECK(!is_transient_probe_status(XferStatus::kOk));
    CHECK(!is_transient_probe_status(XferStatus::kNack));
    CHECK(!is_transient_probe_status(XferStatus::kTimeout));

    DisplayDdcState ddc {};
    uint32_t delayMs = 0u;
    const uint32_t expectedDelays[kProbeRetryMax] = { 500u, 1000u, 2000u, 4000u, 4000u };

    // 1. Repeated transient preemption schedules bounded backoff and never latches probeCompleted=true.
    for (uint32_t i = 0u; i < kProbeRetryMax; ++i) {
        CHECK(ddc.record_probe_outcome(/*verified=*/false, /*transientPreempt=*/true,
                                       1000u + i * 500u, &delayMs));
        CHECK(delayMs == expectedDelays[i]);
        CHECK(!ddc.probeCompleted);
        CHECK(ddc.probeRetryCount == i + 1u);
    }
    // Exhausted retries under preemption stop automatic re-arming without latching probeCompleted=true.
    CHECK(!ddc.record_probe_outcome(/*verified=*/false, /*transientPreempt=*/true, 10000u, &delayMs));
    CHECK(delayMs == 0u);
    CHECK(!ddc.probeCompleted);

    // 2. Modeset-complete / HPD / wake resets retry budget so probing resumes cleanly.
    ddc.on_hpd_reconnect_or_wake();
    CHECK(ddc.probeRetryCount == 0u);
    CHECK(ddc.lastProbeAttemptMs == 0u);
    CHECK(ddc.should_probe_on_update(10100u));

    // One more transient failure then verified brightness resets retries and latches probeCompleted.
    CHECK(ddc.record_probe_outcome(/*verified=*/false, /*transientPreempt=*/true, 10200u, &delayMs));
    CHECK(delayMs == 500u && ddc.probeRetryCount == 1u);
    VcpReply rBr { true, 0u, kVcpBrightness, 0u, 100u, 55u };
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBr, 10700u));
    CHECK(!ddc.record_probe_outcome(/*verified=*/true, /*transientPreempt=*/false, 10700u, &delayMs));
    CHECK(delayMs == 0u && ddc.probeCompleted && ddc.probeRetryCount == 0u);

    // 3. Unverified display doUpdate recovery: throttled by kReadCacheThrottleMs, never stuck permanently.
    DisplayDdcState unverified {};
    CHECK(unverified.should_probe_on_update(500u));
    for (uint32_t i = 0u; i < kProbeRetryMax; ++i) {
        CHECK(unverified.record_probe_outcome(/*verified=*/false, /*transientPreempt=*/false,
                                              1000u + i * 100u, &delayMs));
    }
    CHECK(!unverified.record_probe_outcome(/*verified=*/false, /*transientPreempt=*/false,
                                           2000u, &delayMs));
    CHECK(unverified.probeCompleted);
    CHECK(!unverified.should_probe_on_update(3999u));
    CHECK(unverified.should_probe_on_update(4000u));

    // Breaker open suppresses doUpdate until backoff expires, then re-enables recovery.
    unverified.breaker.record_failure(4000u);
    unverified.breaker.record_failure(4001u);
    unverified.breaker.record_failure(4002u);
    CHECK(!unverified.should_probe_on_update(4002u + kBreakerBackoffMs[0] - 1u));
    CHECK(unverified.should_probe_on_update(4002u + kBreakerBackoffMs[0]));

    // 4. Breaker-open during probe respects remaining breaker window when scheduling retry.
    DisplayDdcState brk {};
    brk.breaker.record_failure(1000u);
    brk.breaker.record_failure(1001u);
    brk.breaker.record_failure(1002u);
    CHECK(brk.record_probe_outcome(/*verified=*/false, /*transientPreempt=*/true, 1002u, &delayMs));
    CHECK(delayMs == kBreakerBackoffMs[0]);

    return 0;
}

int test_brightness_write_readback_persistence() {
    // 1. Display starts at brightness=0 alongside another verified VCP (contrast=50).
    DisplayDdcState ddc {};
    VcpReply rBrZero { true, 0u, kVcpBrightness, 0u, 100u, 0u };
    VcpReply rCt50   { true, 0u, kVcpContrast,   0u, 100u, 50u };
    VcpReply rVol60  { true, 0u, kVcpSpeakerVolume, 0u, 100u, 60u };
    VcpReply rMuteNo { false, 1u, kVcpAudioMute, 0u, 0u, 0u };
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBrZero, 1000u));
    CHECK(ddc.apply_continuous_probe(kParamContrast, rCt50, 1000u));
    CHECK(ddc.apply_continuous_probe(kParamSpeakerVolume, rVol60, 1000u));
    CHECK(ddc.apply_mute_probe(rMuteNo, 1000u));

    const VerifiedParamsSnapshot snap0 = snapshot_verified_params(ddc);
    CHECK(snap0.hasAny && snap0.entries[kParamBrightness].value == 0);

    // 2. Non-zero brightness write updates cachedValue and changes snapshot signature immediately.
    uint16_t clamped = 0u;
    CHECK(ddc.request_set_param(kParamBrightness, 100u, 5000u, &clamped));
    CHECK(clamped == 100u);
    CHECK(ddc.ch[kParamBrightness].cachedValue == 100u);
    CHECK(ddc.ch[kParamBrightness].pendingDirty);

    const VerifiedParamsSnapshot snap1 = snapshot_verified_params(ddc);
    CHECK(snap1.entries[kParamBrightness].value == 100);
    CHECK(snap1.signature != snap0.signature);

    // While pendingDirty, doUpdate must NOT schedule a probe (even though contrast lastProbeMs is old),
    // and an in-flight probe returning stale 0 or bad reply must NOT clobber cachedValue/supported.
    CHECK(!ddc.should_refresh_read_cache(kParamBrightness, 5050u));
    CHECK(!ddc.should_probe_on_update(5050u));
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBrZero, 5050u));
    CHECK(ddc.ch[kParamBrightness].cachedValue == 100u);
    CHECK(ddc.ch[kParamBrightness].targetValue == 100u);
    VcpReply badReply {};
    CHECK(ddc.apply_continuous_probe(kParamBrightness, badReply, 5055u));
    CHECK(ddc.ch[kParamBrightness].supported && ddc.ch[kParamBrightness].cachedValue == 100u);

    // 3. Pop write -> writeInFlight: probe still must NOT clobber cachedValue or fire on doUpdate.
    PendingWrite pw {};
    CHECK(ddc.pop_next_pending_write(5060u, &pw));
    CHECK(pw.param == kParamBrightness && pw.wireValue == 100u);
    CHECK(!ddc.ch[kParamBrightness].pendingDirty && ddc.ch[kParamBrightness].writeInFlight);
    CHECK(!ddc.should_refresh_read_cache(kParamBrightness, 5080u));
    CHECK(!ddc.should_probe_on_update(5080u));
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBrZero, 5080u));
    CHECK(ddc.ch[kParamBrightness].cachedValue == 100u);
    CHECK(ddc.ch[kParamBrightness].targetValue == 100u);

    // 4. Complete write -> post-write cooldown holds across kReadCacheThrottleMs (2000 ms).
    ddc.complete_write(pw, XferStatus::kOk, 5100u);
    CHECK(!ddc.ch[kParamBrightness].writeInFlight);
    CHECK(ddc.ch[kParamBrightness].cachedValue == 100u);
    CHECK(!ddc.should_refresh_read_cache(kParamBrightness, 7099u));
    CHECK(!ddc.should_probe_on_update(7099u));
    // Even if a probe lands during the post-write settling window, cachedValue stays 100.
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBrZero, 5500u));
    CHECK(ddc.ch[kParamBrightness].cachedValue == 100u);

    // 5. After cooldown expires (>= 5100 + 2000), doUpdate resumes and accepts external OSD readback.
    CHECK(ddc.should_refresh_read_cache(kParamBrightness, 7100u));
    CHECK(ddc.should_probe_on_update(7100u));
    VcpReply rBrOsd75 { true, 0u, kVcpBrightness, 0u, 100u, 75u };
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBrOsd75, 7100u));
    CHECK(ddc.ch[kParamBrightness].cachedValue == 75u);
    CHECK(snapshot_verified_params(ddc).entries[kParamBrightness].value == 75);

    // 6. IORegistry sync decision helpers: stale params or failed in-place update forces republish.
    CHECK(!do_integer_set_needs_republish(/*updatedInPlace=*/true, /*liveParamsMatched=*/true,
                                          /*paramsPublished=*/true, /*secondaryParamChanged=*/false));
    CHECK(do_integer_set_needs_republish(false, true, true, false));
    CHECK(do_integer_set_needs_republish(true, false, true, false));
    CHECK(do_integer_set_needs_republish(true, true, false, false));
    CHECK(do_integer_set_needs_republish(true, true, true, true));

    CHECK(!post_write_needs_display_sync(true, true, true, true, snap1.signature, snap1.signature));
    CHECK(post_write_needs_display_sync(true, true, true, true, snap0.signature, snap1.signature));
    CHECK(post_write_needs_display_sync(true, true, true, false, snap1.signature, snap1.signature));
    CHECK(!post_write_needs_display_sync(false, true, true, true, snap0.signature, snap1.signature));

    // Mute fallback write updates speaker-volume cachedValue and changes signature for worker sync.
    const uint32_t sigBeforeMute = snapshot_verified_params(ddc).signature;
    CHECK(ddc.request_set_param(kParamAudioMute, kAudioMuteOn, 8000u, &clamped));
    const uint32_t sigAfterReqMute = snapshot_verified_params(ddc).signature;
    CHECK(sigAfterReqMute != sigBeforeMute);
    CHECK(ddc.pop_next_pending_write(8010u, &pw));
    ddc.complete_write(pw, XferStatus::kOk, 8020u);
    const uint32_t sigAfterCompleteMute = snapshot_verified_params(ddc).signature;
    CHECK(ddc.ch[kParamSpeakerVolume].cachedValue == 0u);
    CHECK(sigAfterCompleteMute != sigAfterReqMute);
    CHECK(post_write_needs_display_sync(true, true, true, true, sigAfterReqMute, sigAfterCompleteMute));

    // 7. HDR10 exit while HDR brightness write is in flight must not latch hdrBrightnessLocked.
    CHECK(!ddc.set_hdr10_active(true));
    CHECK(ddc.request_set_param(kParamBrightness, 90u, 9000u, &clamped));
    CHECK(ddc.pop_next_pending_write(9010u, &pw));
    CHECK(pw.isHdrBrightness);
    CHECK(ddc.set_hdr10_active(false));
    ddc.complete_write(pw, XferStatus::kNack, 9020u);
    CHECK(!ddc.hdrBrightnessLocked);
    CHECK(!ddc.breaker.tripped && ddc.breaker.consecutiveFailures == 0u);
    CHECK(ddc.request_set_param(kParamBrightness, 85u, 9050u, &clamped));
    CHECK(clamped == 85u && ddc.ch[kParamBrightness].cachedValue == 85u);

    return 0;
}

int test_multihead_hdr_isolation_and_secondary_rebind() {
    // 1. Per-head DisplayDdcState isolation across primary DP (head 0) + secondary HDMI (head 1).
    DisplayDdcState head[4] {};
    const VcpReply rBr50 { true, 0u, kVcpBrightness, 0u, 100u, 50u };
    const VcpReply rBr80 { true, 0u, kVcpBrightness, 0u, 100u, 80u };
    for (uint32_t i = 0u; i < 4u; ++i) {
        CHECK(head[i].apply_continuous_probe(kParamBrightness, (i == 0u) ? rBr50 : rBr80, 1000u));
    }

    // Combination A: Primary DP in HDR (brightness NACK-locked), secondary HDMI in SDR.
    CHECK(!head[0].set_hdr10_active(true));
    uint16_t clamped = 0u;
    PendingWrite pw {};
    CHECK(head[0].request_set_param(kParamBrightness, 70u, 2000u, &clamped));
    CHECK(head[0].pop_next_pending_write(2010u, &pw));
    CHECK(pw.isHdrBrightness);
    head[0].complete_write(pw, XferStatus::kNack, 2020u);
    CHECK(head[0].hdr10Active && head[0].hdrBrightnessLocked);
    // Secondary HDMI remains completely unlocked and writable.
    CHECK(!head[1].hdr10Active && !head[1].hdrBrightnessLocked);
    CHECK(head[1].request_set_param(kParamBrightness, 40u, 2050u, &clamped));
    CHECK(clamped == 40u && head[1].ch[kParamBrightness].cachedValue == 40u);
    // Primary DP exits HDR -> SDR: returns exitedHdr=true, unlocks brightness, clears breaker,
    // and allows immediate SDR brightness writes (never stuck locked at 0.0 in SDR!).
    head[0].breaker.consecutiveFailures = 3u;
    head[0].breaker.tripped = true;
    CHECK(head[0].set_hdr10_active(false));
    CHECK(!head[0].set_hdr10_active(false)); // idempotent second call returns false
    CHECK(!head[0].hdr10Active && !head[0].hdrBrightnessLocked);
    CHECK(!head[0].breaker.tripped && head[0].breaker.consecutiveFailures == 0u);
    CHECK(head[0].request_set_param(kParamBrightness, 65u, 2200u, &clamped));
    CHECK(clamped == 65u && head[0].ch[kParamBrightness].cachedValue == 65u);

    // Combination B: Primary DP in SDR, secondary HDMI in HDR (locked), head 2 in SDR.
    CHECK(!head[1].set_hdr10_active(true));
    CHECK(head[1].request_set_param(kParamBrightness, 90u, 3000u, &clamped));
    CHECK(head[1].pop_next_pending_write(3010u, &pw));
    head[1].complete_write(pw, XferStatus::kNack, 3020u);
    CHECK(head[1].hdrBrightnessLocked);
    CHECK(!head[0].hdrBrightnessLocked && !head[2].hdrBrightnessLocked);
    CHECK(head[0].request_set_param(kParamBrightness, 55u, 3050u, &clamped));
    CHECK(head[2].request_set_param(kParamBrightness, 30u, 3060u, &clamped));

    // Combination C: Dual HDR (head 0 + head 1 both HDR locked), then head 1 exits HDR while head 0 stays HDR.
    CHECK(!head[0].set_hdr10_active(true));
    CHECK(head[0].request_set_param(kParamBrightness, 75u, 4000u, &clamped));
    CHECK(head[0].pop_next_pending_write(4010u, &pw));
    head[0].complete_write(pw, XferStatus::kNack, 4020u);
    CHECK(head[0].hdrBrightnessLocked && head[1].hdrBrightnessLocked);
    CHECK(head[1].set_hdr10_active(false));
    CHECK(!head[1].hdrBrightnessLocked);
    CHECK(head[0].hdrBrightnessLocked); // head 0 unaffected by head 1 HDR exit!
    CHECK(head[1].request_set_param(kParamBrightness, 60u, 4100u, &clamped));
    CHECK(clamped == 60u);

    // 2. EDID fingerprint stability and differentiation.
    uint8_t edidA[128] {};
    uint8_t edidB[128] {};
    edidA[0] = 0x00u; edidA[1] = 0xFFu; edidA[8] = 0x38u; edidA[9] = 0xA3u;
    edidB[0] = 0x00u; edidB[1] = 0xFFu; edidB[8] = 0x1Eu; edidB[9] = 0x6Du;
    const uint32_t fpA = edid_fingerprint(edidA, sizeof(edidA));
    const uint32_t fpB = edid_fingerprint(edidB, sizeof(edidB));
    CHECK(fpA != 0u && fpB != 0u && fpA != fpB);
    CHECK(edid_fingerprint(nullptr, 0u) == 0u);
    CHECK(edid_fingerprint(edidA, 0u) == 0u);

    // 3. Secondary DDC online action matrix (attach / reattach / reset+reconnect / hpd-reconnect).
    SecondaryDdcBusKey hdmiBus { false, 1u, 1u, 1u, fpA };
    SecondaryDdcBusKey hdmiSameBusNewMon { false, 1u, 1u, 1u, fpB };
    SecondaryDdcBusKey hdmiNewLine { false, 2u, 1u, 1u, fpA };
    SecondaryDdcBusKey dpBus { true, 1u, 1u, 1u, fpA };

    // Head 0 (primary) or out-of-range or missing FB -> kNone.
    CHECK(decide_secondary_ddc_online_action(0u, true, false, SecondaryDdcBusKey {}, hdmiBus) ==
          SecondaryDdcOnlineAction::kNone);
    CHECK(decide_secondary_ddc_online_action(4u, true, false, SecondaryDdcBusKey {}, hdmiBus) ==
          SecondaryDdcOnlineAction::kNone);
    CHECK(decide_secondary_ddc_online_action(1u, false, false, SecondaryDdcBusKey {}, hdmiBus) ==
          SecondaryDdcOnlineAction::kNone);

    // First online on head 1 -> kAttach.
    CHECK(decide_secondary_ddc_online_action(1u, true, false, SecondaryDdcBusKey {}, hdmiBus) ==
          SecondaryDdcOnlineAction::kAttach);

    // Same monitor, same bus (e.g. hotplug replug or modeset) -> kHpdReconnect.
    CHECK(decide_secondary_ddc_online_action(1u, true, true, hdmiBus, hdmiBus) ==
          SecondaryDdcOnlineAction::kHpdReconnect);

    // Different monitor swapped onto same HDMI port (EDID fingerprint changed) -> kResetAndReconnect.
    CHECK(decide_secondary_ddc_online_action(1u, true, true, hdmiBus, hdmiSameBusNewMon) ==
          SecondaryDdcOnlineAction::kResetAndReconnect);

    // Connector topology changed (ddcLine changed) -> kResetAndReconnect.
    CHECK(decide_secondary_ddc_online_action(1u, true, true, hdmiBus, hdmiNewLine) ==
          SecondaryDdcOnlineAction::kResetAndReconnect);

    // Transport changed (HDMI <-> DP) -> kReattach (recreates interface type!).
    CHECK(decide_secondary_ddc_online_action(1u, true, true, hdmiBus, dpBus) ==
          SecondaryDdcOnlineAction::kReattach);
    CHECK(decide_secondary_ddc_online_action(1u, true, true, dpBus, hdmiBus) ==
          SecondaryDdcOnlineAction::kReattach);

    return 0;
}

int test_hdr10_locked_brightness_slider_bridge() {
    // 1. BootPolicy: garnet-hdr-slider defaults ON (auto, not forced); =0 disables; =2 forces in HDR10.
    const BootPolicy pDef = compute_boot_policy(false, 1u, false, 1u, false, 1u);
    const BootPolicy pOff = compute_boot_policy(false, 1u, false, 1u, false, 1u, true, 0u);
    const BootPolicy pForce = compute_boot_policy(false, 1u, false, 1u, false, 1u, true, 2u);
    const BootPolicy pNoDdc = compute_boot_policy(false, 1u, true, 0u, false, 1u, true, 2u);
    CHECK(pDef.hdrSliderEnabled && !pDef.hdrSliderForce);
    CHECK(!pOff.hdrSliderEnabled && !pOff.hdrSliderForce && pOff.ddcParamHandlerEnabled);
    CHECK(pForce.hdrSliderEnabled && pForce.hdrSliderForce);
    CHECK(!pNoDdc.hdrSliderEnabled && !pNoDdc.hdrSliderForce);

    // 2. SDR probe establishes physical brightness=45/100; entering HDR10 saves 45 without bridging yet.
    DisplayDdcState ddc {};
    ddc.hdrSliderBridgeEnabled = true;
    const VcpReply rBr45 { true, 0u, kVcpBrightness, 0u, 100u, 45u };
    CHECK(ddc.apply_continuous_probe(kParamBrightness, rBr45, 1000u));
    CHECK(ddc.hasSavedSdrBrightness && ddc.savedSdrBrightness == 45u);
    CHECK(!ddc.is_hdr_slider_bridged());

    CHECK(!ddc.set_hdr10_active(true));
    CHECK(ddc.hdr10Active && !ddc.hdrBrightnessLocked && !ddc.is_hdr_slider_bridged());
    CHECK(ddc.savedSdrBrightness == 45u);

    // 3. First HDR brightness move queues physical VCP 0x10; monitor NAK locks & immediately bridges.
    uint16_t clamped = 0u;
    CHECK(ddc.request_set_param(kParamBrightness, 75u, 2000u, &clamped));
    CHECK(clamped == 75u);
    PendingWrite pw {};
    CHECK(ddc.pop_next_pending_write(2010u, &pw));
    CHECK(pw.isHdrBrightness && pw.logicalValue == 75u);

    bool lockedNow = false;
    uint32_t bridgeTargetNits = 0u;
    ddc.complete_write(pw, XferStatus::kNack, 2050u, &lockedNow, &bridgeTargetNits);
    CHECK(lockedNow && ddc.hdrBrightnessLocked && ddc.is_hdr_slider_bridged());
    CHECK(!ddc.breaker.tripped && ddc.breaker.consecutiveFailures == 0u);
    CHECK(ddc.ch[kParamBrightness].cachedValue == 45u && ddc.savedSdrBrightness == 45u);
    CHECK(ddc.hdrSliderValue == 75u);
    CHECK(bridgeTargetNits == rdna4hdr::slider_to_refwhite_nits(75u, 100u, DCN41_HDR_SLIDER_MAX_DEFAULT_NITS));
    CHECK(snapshot_verified_params(ddc).entries[kParamBrightness].value == 75);

    // 4. Subsequent HDR slider drags hit exact 203-nit anchor and never queue DDC I/O or corrupt SDR 45.
    const uint16_t anchor = rdna4hdr::slider_anchor_for_range(100u, DCN41_HDR_SLIDER_MAX_DEFAULT_NITS);
    uint32_t targetNits = 0u;
    CHECK(ddc.request_set_hdr_slider(anchor, &clamped, &targetNits));
    CHECK(clamped == anchor && targetNits == DCN41_HDR_REFWHITE_DEFAULT_NITS);
    CHECK(!ddc.ch[kParamBrightness].pendingDirty);
    CHECK(ddc.ch[kParamBrightness].cachedValue == 45u && ddc.savedSdrBrightness == 45u);
    CHECK(snapshot_verified_params(ddc).entries[kParamBrightness].value == static_cast<int32_t>(anchor));

    // Probe/refresh while locked must not drop brightness support or clobber hdrSliderValue.
    CHECK(!ddc.should_refresh_read_cache(kParamBrightness, 10000u));
    const VcpReply badReply {};
    CHECK(ddc.apply_continuous_probe(kParamBrightness, badReply, 10000u));
    CHECK(ddc.ch[kParamBrightness].supported && ddc.hdrSliderValue == anchor);

    // 5. External live refWhite change reverse-syncs slider position while keeping SDR 45 intact.
    CHECK(ddc.sync_hdr_refwhite_slider(350u, 600u));
    const uint16_t want350 = rdna4hdr::refwhite_nits_to_slider(350u, 100u, 600u);
    CHECK(ddc.hdrSliderValue == want350);
    CHECK(snapshot_verified_params(ddc).entries[kParamBrightness].value == static_cast<int32_t>(want350));
    CHECK(ddc.ch[kParamBrightness].cachedValue == 45u && ddc.savedSdrBrightness == 45u);

    // 6. Exiting HDR10 restores SDR physical brightness (45) cleanly and clears lock.
    CHECK(ddc.set_hdr10_active(false));
    CHECK(!ddc.hdr10Active && !ddc.hdrBrightnessLocked && !ddc.is_hdr_slider_bridged());
    CHECK(ddc.ch[kParamBrightness].cachedValue == 45u);
    CHECK(snapshot_verified_params(ddc).entries[kParamBrightness].value == 45);

    // 7. Kill-switch (hdrSliderBridgeEnabled=false / garnet-hdr-slider=0): NAK locks without bridging.
    DisplayDdcState ddcOff {};
    ddcOff.hdrSliderBridgeEnabled = false;
    CHECK(ddcOff.apply_continuous_probe(kParamBrightness, rBr45, 1000u));
    CHECK(!ddcOff.set_hdr10_active(true));
    CHECK(ddcOff.request_set_param(kParamBrightness, 80u, 2000u, &clamped));
    CHECK(ddcOff.pop_next_pending_write(2010u, &pw));
    lockedNow = false;
    bridgeTargetNits = 999u;
    ddcOff.complete_write(pw, XferStatus::kNack, 2050u, &lockedNow, &bridgeTargetNits);
    CHECK(lockedNow && ddcOff.hdrBrightnessLocked && !ddcOff.is_hdr_slider_bridged());
    CHECK(bridgeTargetNits == 0u);
    CHECK(!ddcOff.request_set_hdr_slider(50u, &clamped, &targetNits));
    CHECK(!ddcOff.request_set_param(kParamBrightness, 50u, 2100u, &clamped));

    // 8. Force mode (garnet-hdr-slider=2): bridges immediately on HDR10 entry even when VCP 0x10
    // is unlocked, while keeping SDR physical DDC brightness 100% isolated across enter/exit.
    DisplayDdcState ddcForce {};
    ddcForce.hdrSliderBridgeEnabled = true;
    ddcForce.hdrSliderBridgeForce = true;
    CHECK(ddcForce.apply_continuous_probe(kParamBrightness, rBr45, 1000u));
    CHECK(!ddcForce.is_hdr_slider_bridged() && !ddcForce.is_hdr_physical_brightness_gated());
    CHECK(ddcForce.can_write_param(kParamBrightness, 1500u));

    CHECK(!ddcForce.set_hdr10_active(true));
    CHECK(ddcForce.hdr10Active && !ddcForce.hdrBrightnessLocked);
    CHECK(ddcForce.is_hdr_slider_bridged() && ddcForce.is_hdr_physical_brightness_gated());
    CHECK(ddcForce.savedSdrBrightness == 45u && ddcForce.ch[kParamBrightness].cachedValue == 45u);
    CHECK(snapshot_verified_params(ddcForce).entries[kParamBrightness].value == static_cast<int32_t>(anchor));

    // Physical VCP 0x10 writes & read refreshes are gated while force-bridged in HDR10.
    CHECK(!ddcForce.can_write_param(kParamBrightness, 2000u));
    CHECK(!ddcForce.should_refresh_read_cache(kParamBrightness, 10000u));
    CHECK(ddcForce.apply_continuous_probe(kParamBrightness, badReply, 10000u));
    CHECK(ddcForce.ch[kParamBrightness].supported && ddcForce.hdrSliderValue == anchor);

    // Slider move in force mode immediately updates refWhite with zero DDC writes & zero SDR mutation.
    CHECK(ddcForce.request_set_hdr_slider(75u, &clamped, &targetNits));
    CHECK(clamped == 75u &&
          targetNits == rdna4hdr::slider_to_refwhite_nits(75u, 100u, DCN41_HDR_SLIDER_MAX_DEFAULT_NITS));
    CHECK(!ddcForce.ch[kParamBrightness].pendingDirty);
    CHECK(ddcForce.ch[kParamBrightness].cachedValue == 45u && ddcForce.savedSdrBrightness == 45u);
    CHECK(snapshot_verified_params(ddcForce).entries[kParamBrightness].value == 75);

    // External live refWhite reverse-syncs slider position in force mode too.
    CHECK(ddcForce.sync_hdr_refwhite_slider(350u, 600u));
    CHECK(ddcForce.hdrSliderValue == want350);
    CHECK(ddcForce.savedSdrBrightness == 45u);

    // Exiting HDR10 restores physical SDR brightness (45) and re-enables physical VCP 0x10 writes.
    CHECK(ddcForce.set_hdr10_active(false));
    CHECK(!ddcForce.is_hdr_slider_bridged() && !ddcForce.is_hdr_physical_brightness_gated());
    CHECK(ddcForce.ch[kParamBrightness].cachedValue == 45u);
    CHECK(snapshot_verified_params(ddcForce).entries[kParamBrightness].value == 45);
    CHECK(ddcForce.request_set_param(kParamBrightness, 60u, 11000u, &clamped));
    CHECK(clamped == 60u && ddcForce.ch[kParamBrightness].pendingDirty);

    // 9. Cold boot directly into HDR10 with force mode: initial probe still runs to verify VCP 0x10,
    // then immediately activates force bridging.
    DisplayDdcState ddcColdHdr {};
    ddcColdHdr.hdrSliderBridgeEnabled = true;
    ddcColdHdr.hdrSliderBridgeForce = true;
    CHECK(!ddcColdHdr.set_hdr10_active(true));
    CHECK(!ddcColdHdr.is_hdr_slider_bridged() && !ddcColdHdr.is_hdr_physical_brightness_gated());
    CHECK(ddcColdHdr.apply_continuous_probe(kParamBrightness, rBr45, 500u));
    CHECK(ddcColdHdr.ch[kParamBrightness].supported && ddcColdHdr.savedSdrBrightness == 45u);
    CHECK(ddcColdHdr.is_hdr_slider_bridged() && ddcColdHdr.is_hdr_physical_brightness_gated());
    CHECK(snapshot_verified_params(ddcColdHdr).entries[kParamBrightness].value == static_cast<int32_t>(anchor));
    return 0;
}

}  // namespace

static int test_write_retry_after_busy_bus() {
    DisplayDdcState st {};
    VcpReply rBr { true, 0u, kVcpBrightness, 0u, 100u, 70u };
    CHECK(st.apply_continuous_probe(kParamBrightness, rBr, 1000u));
    PendingWrite pw {};

    // Busy bus: the last value comes back after a short delay and is written.
    CHECK(st.request_set_param(kParamBrightness, 40u, 2000u));
    CHECK(st.request_commit(0u));
    CHECK(st.pop_next_pending_write(2000u, &pw));
    st.complete_write(pw, XferStatus::kBusy, 2000u);
    CHECK(!st.ch[kParamBrightness].writeInFlight && st.ch[kParamBrightness].pendingDirty);
    CHECK(st.next_write_retry_ms() == 2000u + kWriteRetryStepMs);
    CHECK(!st.pop_next_pending_write(2000u, &pw));
    CHECK(!st.should_send_save_now(2100u));  // never save while the value is still unwritten
    CHECK(st.pop_next_pending_write(st.next_write_retry_ms(), &pw));
    CHECK(pw.wireValue == 40u);
    st.complete_write(pw, XferStatus::kOk, 2300u);
    CHECK(!st.ch[kParamBrightness].pendingDirty && st.next_write_retry_ms() == 0u);
    CHECK(st.should_send_save_now(2300u));

    // A newer value arrives while the write is in flight: only the new one is written.
    CHECK(st.request_set_param(kParamBrightness, 50u, 3000u));
    CHECK(st.pop_next_pending_write(3000u, &pw));
    CHECK(st.request_set_param(kParamBrightness, 60u, 3001u));
    st.complete_write(pw, XferStatus::kPreempted, 3002u);
    CHECK(st.pop_next_pending_write(3002u, &pw));
    CHECK(pw.wireValue == 60u);
    st.complete_write(pw, XferStatus::kOk, 3050u);
    CHECK(!st.pop_next_pending_write(9000u, &pw));

    // The same value is retried kWriteRetryMax times, then dropped.
    CHECK(st.request_set_param(kParamBrightness, 80u, 10000u));
    uint64_t now = 10000u;
    uint32_t attempts = 0u;
    while (st.pop_next_pending_write(now, &pw) && attempts < 100u) {
        ++attempts;
        st.complete_write(pw, XferStatus::kNotReady, now);
        now += 10000u;
    }
    CHECK(attempts == 1u + kWriteRetryMax);
    CHECK(!st.ch[kParamBrightness].writeInFlight && !st.ch[kParamBrightness].pendingDirty);
    CHECK(!st.breaker.tripped);
    // A later request starts over.
    CHECK(st.request_set_param(kParamBrightness, 80u, now));
    CHECK(st.pop_next_pending_write(now, &pw));
    return 0;
}

int test_repeated_value_is_confirmed_not_written() {
    DisplayDdcState st {};
    const VcpReply br { true, 0u, kVcpBrightness, 0u, 100u, 42u };
    const VcpReply vol { true, 0u, kVcpSpeakerVolume, 0u, 100u, 30u };
    const VcpReply noMute { false, 1u, kVcpAudioMute, 0u, 0u, 0u };
    CHECK(st.apply_continuous_probe(kParamBrightness, br, 1000u));
    CHECK(st.apply_continuous_probe(kParamSpeakerVolume, vol, 1000u));
    CHECK(st.apply_mute_probe(noMute, 1000u));

    // A display reconfiguration repeats the current value: read first, and write nothing.
    PendingWrite pw {};
    CHECK(st.request_set_param(kParamBrightness, 42u, 5000u));
    CHECK(st.request_commit(5000u));
    CHECK(st.pop_next_pending_write(5000u, &pw) && pw.confirmFirst);
    CHECK(confirm_result(pw, XferStatus::kOk, br) == ConfirmResult::kAlreadyHeld);
    st.complete_write(pw, XferStatus::kOk, 5010u, nullptr, nullptr, /*alreadyHeld=*/true);
    CHECK(!st.ch[kParamBrightness].writeInFlight && !st.pop_next_pending_write(9000u, &pw));
    // Nothing changed, so there is nothing to save either, and the request does not linger.
    CHECK(st.should_send_save_now(9000u) && !st.mark_save_sent(9000u) && !st.commitPending);

    // The monitor's own menu moved the value: the write must go out.
    const VcpReply osd { true, 0u, kVcpBrightness, 0u, 100u, 90u };
    CHECK(st.request_set_param(kParamBrightness, 42u, 10000u));
    CHECK(st.pop_next_pending_write(10000u, &pw) && pw.confirmFirst);
    CHECK(confirm_result(pw, XferStatus::kOk, osd) == ConfirmResult::kWrite);
    st.complete_write(pw, XferStatus::kOk, 10010u);
    CHECK(st.request_commit(10010u) && st.should_send_save_now(13000u) && st.mark_save_sent(13000u));

    // A new value is written without the extra read, and becomes the value to compare with.
    CHECK(st.request_set_param(kParamBrightness, 60u, 20000u));
    CHECK(st.pop_next_pending_write(20000u, &pw) && !pw.confirmFirst);
    // While that write is refused, the monitor is not assumed to hold it.
    st.complete_write(pw, XferStatus::kNotReady, 20010u);
    CHECK(st.pop_next_pending_write(21000u, &pw) && pw.wireValue == 60u && !pw.confirmFirst);
    st.complete_write(pw, XferStatus::kOk, 21010u);
    CHECK(st.request_set_param(kParamBrightness, 60u, 22000u));
    CHECK(st.pop_next_pending_write(22000u, &pw) && pw.confirmFirst);
    st.complete_write(pw, XferStatus::kOk, 22010u, nullptr, nullptr, /*alreadyHeld=*/true);

    // Mute through volume 0: unmuting writes the old volume, which the monitor no longer holds.
    CHECK(st.request_set_param(kParamAudioMute, kAudioMuteOn, 23000u));
    CHECK(st.pop_next_pending_write(23000u, &pw) && pw.wireValue == 0u && !pw.confirmFirst);
    st.complete_write(pw, XferStatus::kOk, 23010u);
    CHECK(st.request_set_param(kParamAudioMute, kAudioMuteOff, 24000u));
    CHECK(st.pop_next_pending_write(24000u, &pw) && pw.wireValue == 30u && !pw.confirmFirst);
    st.complete_write(pw, XferStatus::kOk, 24010u);

    // The monitor garbles reads while it switches signals: wait for a readable reply, and write only
    // when the retries run out.
    uint64_t now = 30000u;
    uint32_t reads = 0u;
    CHECK(st.request_set_param(kParamBrightness, 60u, now));
    while (st.pop_next_pending_write(now, &pw)) {
        ++reads;
        CHECK(pw.confirmFirst && reads <= 1u + kWriteRetryMax);
        const ConfirmResult res = confirm_result(pw, XferStatus::kBadChecksum, VcpReply {});
        CHECK(res == (pw.lastAttempt ? ConfirmResult::kWrite : ConfirmResult::kReadLater));
        CHECK(confirm_result(pw, XferStatus::kBusy, VcpReply {}) == ConfirmResult::kReadLater);
        st.complete_write(pw, pw.lastAttempt ? XferStatus::kOk : XferStatus::kNotReady, now);
        if (st.next_write_retry_ms() > now) now = st.next_write_retry_ms();
    }
    CHECK(reads == 1u + kWriteRetryMax && now <= 33000u && st.unsavedWrite);

    // A replaced monitor starts unknown.
    st.reset_for_disconnect();
    CHECK(!st.monitor_should_hold(kVcpBrightness, 60u) && !st.unsavedWrite);
    return 0;
}

int main() {
    if (test_repeated_value_is_confirmed_not_written() != 0) return 1;
    if (test_write_retry_after_busy_bus() != 0) return 1;
    if (test_packets_and_checksums() != 0) return 1;
    if (test_capability_gating_mute_fallback_and_hdr10() != 0) return 1;
    if (test_coalescing_throttle_and_breaker() != 0) return 1;
    if (test_dc_i2c_transport_and_lock_release() != 0) return 1;
    if (test_dp_aux_chunking_defer_and_preemption() != 0) return 1;
    if (test_dekker_quiesce_barrier() != 0) return 1;
    if (test_boot_arg_policy() != 0) return 1;
    if (test_display_params_preserve_non_ddc_on_republish() != 0) return 1;
    if (test_probe_retry_backoff_modeset_rearm_and_update_recovery() != 0) return 1;
    if (test_brightness_write_readback_persistence() != 0) return 1;
    if (test_multihead_hdr_isolation_and_secondary_rebind() != 0) return 1;
    if (test_hdr10_locked_brightness_slider_bridge() != 0) return 1;

    std::printf("dcn41_ddc_ci_test: PASS (%u checks)\n", gChecks);
    return 0;
}
