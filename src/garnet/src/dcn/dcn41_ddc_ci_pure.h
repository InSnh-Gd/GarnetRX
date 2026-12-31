// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_ddc_ci_pure.h: VESA DDC/CI 1.1 + MCCS 2.2a packet framing, XOR checksums,
// hardware-only VCP capability gating, coalesced async write state machine,
// NAK circuit breaker, Dekker quiesce barrier, boot-arg policy, and DCN 4.1
// DC_I2C / DP_AUX transport state machines.

#ifndef RDNA4_DCN41_DDC_CI_PURE_H
#define RDNA4_DCN41_DDC_CI_PURE_H

#include <stddef.h>
#include <stdint.h>

#include "dispread.h"
#include "dcn41_hazard_pure.h"
#include "dcn_hdr_refwhite_pure.h"

namespace rdna4ddc {

// ---- VESA DDC/CI 1.1 & MCCS 2.2a Wire Constants ------------------------------------------------

constexpr uint8_t kDdcAddr7 = 0x37u;
constexpr uint8_t kDdcAddrWrite8 = 0x6Eu;
constexpr uint8_t kDdcAddrRead8 = 0x6Fu;
constexpr uint8_t kEdidAddr7 = 0x50u;
constexpr uint8_t kHostAddrWrite = 0x51u;
constexpr uint8_t kHostReplySeed = 0x50u;

constexpr uint8_t kCmdGetVcp = 0x01u;
constexpr uint8_t kCmdVcpReply = 0x02u;
constexpr uint8_t kCmdSetVcp = 0x03u;
constexpr uint8_t kCmdSaveSettings = 0x0Cu;
constexpr uint8_t kCmdCapsReply = 0xE3u;
constexpr uint8_t kCmdCapsReq = 0xF3u;

constexpr uint8_t kVcpBrightness = 0x10u;
constexpr uint8_t kVcpContrast = 0x12u;
constexpr uint8_t kVcpInputSource = 0x60u;
constexpr uint8_t kVcpSpeakerVolume = 0x62u;
constexpr uint8_t kVcpAudioMute = 0x8Du;

constexpr uint16_t kAudioMuteOn = 0x0001u;
constexpr uint16_t kAudioMuteOff = 0x0002u;

constexpr uint32_t kGetVcpTxLen = 5u;
constexpr uint32_t kGetVcpReplyLen = 11u;
constexpr uint32_t kSetVcpTxLen = 7u;
constexpr uint32_t kSaveTxLen = 4u;
constexpr uint32_t kCapsReqTxLen = 6u;
constexpr uint32_t kMaxDdcCiReadWindow = 40u;
constexpr uint32_t kMaxI2cPayload = 128u;
constexpr uint32_t kDcI2cFifoCapacity = 255u;
constexpr uint32_t kAuxMaxChunk = 16u;
constexpr uint32_t kMaxDdcLines = 4u;
constexpr uint32_t kMaxAuxInsts = 4u;
constexpr uint32_t kMaxHeads = 4u;

// Timing bounds (VESA DDC/CI 1.1 & anti-stall caps).
constexpr uint32_t kGetVcpDelayMs = 40u;
constexpr uint32_t kSetVcpSettleMs = 50u;
constexpr uint32_t kSaveSettleMs = 200u;
constexpr uint32_t kMaxReplyDelayMs = 250u;
constexpr uint32_t kAuxDeferSleepMs = 1u;
constexpr uint32_t kAuxDeferMaxBudgetMs = 40u;
constexpr uint32_t kTxHardDeadlineMs = 120u;
constexpr uint32_t kReadCacheThrottleMs = 2000u;
constexpr uint32_t kPostWakeSettleMs = 500u;
constexpr uint32_t kSaveDebounceMs = 2000u;
constexpr uint32_t kDdcCiI2cSpeedKhz = 50u;
constexpr uint32_t kStandardI2cSpeedKhz = 100u;
constexpr uint32_t kProbeRetryMax = 5u;
constexpr uint32_t kProbeRetryBackoffMs[kProbeRetryMax] = {
    500u, 1000u, 2000u, 4000u, 4000u
};

// DP AUX command nibbles (DisplayPort 1.4/2.1).
constexpr uint8_t kAuxI2cWriteStop = 0x00u;
constexpr uint8_t kAuxI2cReadStop = 0x10u;
constexpr uint8_t kAuxI2cWriteMot = 0x40u;
constexpr uint8_t kAuxI2cReadMot = 0x50u;
constexpr uint8_t kAuxI2cWriteStatusUpdate = 0x20u; // plus the MOT bit of the write it asks about
constexpr uint8_t kAuxNativeWrite = 0x80u;
constexpr uint8_t kAuxNativeRead = 0x90u;

// DP AUX reply nibbles.
constexpr int kAuxReplyAck = 0;
constexpr int kAuxReplyNack = 1;
constexpr int kAuxReplyDefer = 2;
constexpr int kAuxReplyI2cNack = 4;
constexpr int kAuxReplyI2cDefer = 8;

constexpr bool aux_bus_gated(bool modesetActive, bool dpmsBlanked) {
    return modesetActive || dpmsBlanked;
}

// DCN 4.1 DP_AUX0..3 and HPD0..3 DMU seg2 dword offsets (inside dcn41_allow_ranges.h).
constexpr uint32_t kSeg2AuxBase0 = 0x16b2u;
constexpr uint32_t kSeg2AuxStride = 0x1cu;
constexpr uint32_t kAuxRegControl = 0u;
constexpr uint32_t kAuxRegSwControl = 1u;
constexpr uint32_t kAuxRegArbControl = 2u;
constexpr uint32_t kAuxRegIntAck = 3u;
constexpr uint32_t kAuxRegSwStatus = 4u;
constexpr uint32_t kAuxRegSwData = 6u;
constexpr uint32_t kSeg2HpdBase0 = 0x175au;
constexpr uint32_t kSeg2HpdStride = 8u;

// IOI2CRequest transaction types & comm flags (matches IOKit/i2c/IOI2CInterface.h).
constexpr uint32_t kTxnNone = 0u;
constexpr uint32_t kTxnSimple = 1u;
constexpr uint32_t kTxnDdcCiReply = 2u;
constexpr uint32_t kTxnCombined = 3u;
constexpr uint32_t kTxnDpNative = 4u;
constexpr uint32_t kCommFlagUseSubAddress = 0x00000002u;

enum class XferStatus : uint32_t {
    kOk = 0,
    kBadArg,
    kUnsupported,
    kDenied,
    kNotReady,
    kDisconnected,
    kBusy,
    kPreempted,
    kNack,
    kTimeout,
    kAborted,
    kOverflow,
    kWriteRefused,
    kIoError,
    kBadChecksum,
    kVcpUnsupported,
    kBreakerOpen,
};

constexpr bool is_transient_probe_status(XferStatus st) {
    return st == XferStatus::kPreempted ||
           st == XferStatus::kBusy ||
           st == XferStatus::kNotReady;
}

enum ParamId : uint8_t {
    kParamBrightness = 0,
    kParamContrast = 1,
    kParamSpeakerVolume = 2,
    kParamAudioMute = 3,
    kParamCount = 4,
};

// ---- Addressing & Packet Framing ---------------------------------------------------------------

// IOKit callers pass either 0x6E or 0x6F in replyAddress; mask bit 0 out to recover 7-bit addr.
constexpr uint8_t normalize_i2c_addr7(uint32_t iokitAddr) {
    return static_cast<uint8_t>((iokitAddr >> 1) & 0x7Fu);
}

constexpr uint8_t i2c_write_addr8(uint8_t addr7) {
    return static_cast<uint8_t>((addr7 & 0x7Fu) << 1);
}

constexpr uint8_t i2c_read_addr8(uint8_t addr7) {
    return static_cast<uint8_t>(((addr7 & 0x7Fu) << 1) | 1u);
}

constexpr uint32_t clamp_reply_delay_ms(uint32_t ms) {
    return (ms > kMaxReplyDelayMs) ? kMaxReplyDelayMs : ms;
}

// Userspace native DPCD writes to link-config (0x100..0x1FF) and sink power (0x600) are refused.
constexpr bool dpcd_userspace_write_allowed(uint32_t addr, uint32_t len) {
    if (len == 0u || addr > 0xFFFFFu || len > kMaxI2cPayload || addr + len > 0x100000u) return false;
    const uint32_t end = addr + len - 1u;
    if (addr <= 0x001FFu && end >= 0x00100u) return false;
    if (addr <= 0x00600u && end >= 0x00600u) return false;
    return true;
}

inline uint8_t xor_checksum(uint8_t seed, const uint8_t *buf, size_t len) {
    uint8_t chk = seed;
    for (size_t i = 0u; i < len; ++i) {
        chk ^= buf[i];
    }
    return chk;
}

inline void encode_get_vcp(uint8_t vcp, uint8_t out[kGetVcpTxLen]) {
    out[0] = kHostAddrWrite;
    out[1] = 0x82u;
    out[2] = kCmdGetVcp;
    out[3] = vcp;
    out[4] = xor_checksum(kDdcAddrWrite8, out, 4u);
}

inline void encode_set_vcp(uint8_t vcp, uint16_t value, uint8_t out[kSetVcpTxLen]) {
    out[0] = kHostAddrWrite;
    out[1] = 0x84u;
    out[2] = kCmdSetVcp;
    out[3] = vcp;
    out[4] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    out[5] = static_cast<uint8_t>(value & 0xFFu);
    out[6] = xor_checksum(kDdcAddrWrite8, out, 6u);
}

inline void encode_save_settings(uint8_t out[kSaveTxLen]) {
    out[0] = kHostAddrWrite;
    out[1] = 0x81u;
    out[2] = kCmdSaveSettings;
    out[3] = xor_checksum(kDdcAddrWrite8, out, 3u);
}

inline void encode_caps_req(uint16_t offset, uint8_t out[kCapsReqTxLen]) {
    out[0] = kHostAddrWrite;
    out[1] = 0x83u;
    out[2] = kCmdCapsReq;
    out[3] = static_cast<uint8_t>((offset >> 8) & 0xFFu);
    out[4] = static_cast<uint8_t>(offset & 0xFFu);
    out[5] = xor_checksum(kDdcAddrWrite8, out, 5u);
}

// Parse DDC/CI reply framing header [0x6E, 0x80|payload_len] -> total bytes = 3 + payload_len.
inline bool ddc_reply_total_len(uint8_t byte0, uint8_t byte1, uint32_t *outTotalLen) {
    if (!outTotalLen) return false;
    if (byte0 != kDdcAddrWrite8 || (byte1 & 0x80u) == 0u) return false;
    const uint32_t payloadLen = static_cast<uint32_t>(byte1 & 0x7Fu);
    const uint32_t total = 3u + payloadLen;
    if (total > kMaxI2cPayload) return false;
    *outTotalLen = total;
    return true;
}

struct VcpReply {
    bool valid = false;
    uint8_t resultCode = 0xFFu;
    uint8_t vcp = 0u;
    uint8_t vcpType = 0u;
    uint16_t maxValue = 0u;
    uint16_t curValue = 0u;
};

// Decode 11-byte VCP Feature Reply (0x02). Checksum seed is virtual host destination 0x50.
inline bool decode_vcp_reply(const uint8_t *buf, size_t len, uint8_t expectedVcp, VcpReply *out) {
    if (!buf || !out) return false;
    *out = VcpReply {};
    if (len < kGetVcpReplyLen) return false;
    if (buf[0] != kDdcAddrWrite8 || buf[1] != 0x88u || buf[2] != kCmdVcpReply) return false;
    if (buf[4] != expectedVcp) return false;
    const uint8_t expectedChk = xor_checksum(kHostReplySeed, buf, kGetVcpReplyLen - 1u);
    if (buf[kGetVcpReplyLen - 1u] != expectedChk) return false;

    out->resultCode = buf[3];
    out->vcp = buf[4];
    out->vcpType = buf[5];
    out->maxValue = static_cast<uint16_t>((static_cast<uint16_t>(buf[6]) << 8) | buf[7]);
    out->curValue = static_cast<uint16_t>((static_cast<uint16_t>(buf[8]) << 8) | buf[9]);
    out->valid = (out->resultCode == 0x00u);
    return out->valid;
}

// Strict hardware-only capability check: reject zero/corrupt max or out-of-range cur.
constexpr bool vcp_reply_sane(const VcpReply &r) {
    return r.valid && r.resultCode == 0x00u && r.maxValue > 0u && r.curValue <= r.maxValue;
}

// MCCS 2.2a VCP 0x8D Audio Mute: low byte 0x01 = mute, 0x02 = unmute.
constexpr bool vcp_mute_reply_sane(const VcpReply &r) {
    const uint8_t low = static_cast<uint8_t>(r.curValue & 0xFFu);
    return vcp_reply_sane(r) && (low == kAudioMuteOn || low == kAudioMuteOff);
}

// Decode Capabilities Reply (0xE3) chunk; sets *outDataLen = 0 on terminal empty chunk (n == 3).
inline bool decode_caps_reply(const uint8_t *buf, size_t len, uint16_t expectedOffset,
                              const uint8_t **outData, uint32_t *outDataLen) {
    if (!buf || !outData || !outDataLen || len < 6u) return false;
    *outData = nullptr;
    *outDataLen = 0u;
    uint32_t total = 0u;
    if (!ddc_reply_total_len(buf[0], buf[1], &total) || len < total || total < 6u) return false;
    if (buf[2] != kCmdCapsReply) return false;
    const uint16_t off = static_cast<uint16_t>((static_cast<uint16_t>(buf[3]) << 8) | buf[4]);
    if (off != expectedOffset) return false;
    if (buf[total - 1u] != xor_checksum(kHostReplySeed, buf, total - 1u)) return false;
    *outData = buf + 5u;
    *outDataLen = total - 6u;
    return true;
}

// Snoop a userspace Set VCP write sent to 0x37 so IODisplayParameters stays coherent.
inline bool decode_set_vcp_snoop(const uint8_t *buf, size_t len, uint8_t *outVcp, uint16_t *outValue) {
    if (!buf || !outVcp || !outValue || len < kSetVcpTxLen) return false;
    if (buf[0] != kHostAddrWrite || buf[1] != 0x84u || buf[2] != kCmdSetVcp) return false;
    if (buf[6] != xor_checksum(kDdcAddrWrite8, buf, 6u)) return false;
    *outVcp = buf[3];
    *outValue = static_cast<uint16_t>((static_cast<uint16_t>(buf[4]) << 8) | buf[5]);
    return true;
}

inline bool decode_ddc_ci_command(const uint8_t *buf, size_t len, uint8_t *outCommand) {
    if (!buf || !outCommand || len < 3u || buf[0] != kHostAddrWrite ||
        (buf[1] & 0x80u) == 0u) {
        return false;
    }
    *outCommand = buf[2];
    return true;
}

// Shared per-head pacing for DDC/CI writes with asynchronous sink-side effects.
struct DdcCiPacing {
    uint64_t nextDdcAllowedMs = 0u;

    void after_set_vcp(uint64_t nowMs) {
        nextDdcAllowedMs = nowMs + kSetVcpSettleMs;
    }

    void after_save(uint64_t nowMs) {
        nextDdcAllowedMs = nowMs + kSaveSettleMs;
    }

    uint32_t wait_ms(uint64_t nowMs) const {
        return (nowMs < nextDdcAllowedMs)
                   ? static_cast<uint32_t>(nextDdcAllowedMs - nowMs)
                   : 0u;
    }
};

// ---- Boot-Arg Policy ---------------------------------------------------------------------------

struct BootPolicy {
    bool i2cEnabled = true;
    bool ddcParamHandlerEnabled = true;
    bool edmCapabilityTag = true;
    bool hdrSliderEnabled = true;
    bool hdrSliderForce = false;
};

// garnet-i2c=0 disables both GarnetI2CInterface and GarnetDisplayParameterHandler.
// garnet-ddc=0 disables GarnetDisplayParameterHandler while keeping GarnetI2CInterface active.
// garnet-ddc-edm=0/1 toggles "(model(EDM))" OSData in IODisplayCapabilityString (default ON).
// garnet-hdr-slider=0/1/2: 0 = disabled, 1/unset = auto (bridge ONLY when hdr10Active &&
// hdrBrightnessLocked), 2 = force (always bridge in HDR10 even if VCP 0x10 is unlocked).
constexpr BootPolicy compute_boot_policy(bool hasI2cArg, uint32_t i2cVal,
                                         bool hasDdcArg, uint32_t ddcVal,
                                         bool hasEdmArg, uint32_t edmVal,
                                         bool hasHdrSliderArg = false,
                                         uint32_t hdrSliderVal = 1u) {
    BootPolicy p {};
    p.i2cEnabled = (!hasI2cArg || i2cVal != 0u);
    p.ddcParamHandlerEnabled = p.i2cEnabled && (!hasDdcArg || ddcVal != 0u);
    p.edmCapabilityTag = p.ddcParamHandlerEnabled && (!hasEdmArg || edmVal != 0u);
    const uint32_t sliderMode = rdna4hdr::boot_arg_hdr_slider_mode(hasHdrSliderArg, hdrSliderVal);
    p.hdrSliderEnabled = p.ddcParamHandlerEnabled && (sliderMode != RDNA4_HDR_SLIDER_MODE_OFF);
    p.hdrSliderForce = p.ddcParamHandlerEnabled && (sliderMode == RDNA4_HDR_SLIDER_MODE_FORCE);
    return p;
}

// ---- Dekker S3 / HPD / Unload Quiesce Barrier --------------------------------------------------

struct QuiesceState {
    volatile uint32_t stopping = 0u;
    volatile uint32_t inFlight = 0u;

    bool enter_io() {
        __atomic_fetch_add(&inFlight, 1u, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&stopping, __ATOMIC_SEQ_CST) != 0u) {
            __atomic_fetch_sub(&inFlight, 1u, __ATOMIC_SEQ_CST);
            return false;
        }
        return true;
    }

    void leave_io() {
        __atomic_fetch_sub(&inFlight, 1u, __ATOMIC_SEQ_CST);
    }

    bool begin_quiesce() {
        __atomic_store_n(&stopping, 1u, __ATOMIC_SEQ_CST);
        return __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) == 0u;
    }

    bool is_quiesced() const {
        return __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) == 0u;
    }

    bool is_stopping() const {
        return __atomic_load_n(&stopping, __ATOMIC_SEQ_CST) != 0u;
    }

    void rearm() {
        __atomic_store_n(&stopping, 0u, __ATOMIC_SEQ_CST);
    }
};

// ---- NAK Circuit Breaker (3 failures -> 5s / 30s / 120s backoff) -------------------------------

constexpr uint32_t kBreakerTripThreshold = 3u;
constexpr uint32_t kBreakerBackoffMs[3] = { 5000u, 30000u, 120000u };

struct NakBreaker {
    uint32_t consecutiveFailures = 0u;
    uint32_t backoffLevel = 0u;
    uint64_t nextRetryMs = 0u;
    bool tripped = false;

    void reset() {
        consecutiveFailures = 0u;
        backoffLevel = 0u;
        nextRetryMs = 0u;
        tripped = false;
    }

    void record_success() {
        reset();
    }

    void record_failure(uint64_t nowMs) {
        if (consecutiveFailures < kBreakerTripThreshold) {
            ++consecutiveFailures;
        }
        if (consecutiveFailures >= kBreakerTripThreshold) {
            tripped = true;
            const uint32_t idx = (backoffLevel < 3u) ? backoffLevel : 2u;
            nextRetryMs = nowMs + kBreakerBackoffMs[idx];
            if (backoffLevel < 2u) {
                ++backoffLevel;
            }
        }
    }

    bool allows_io(uint64_t nowMs) const {
        if (!tripped) return true;
        return nowMs >= nextRetryMs;
    }
};

// ---- Per-Display VCP Capability, Coalescing Async Write, & Mute Fallback State -----------------

// A write that found the bus busy, preempted or not ready goes back in the queue, a bounded number
// of times per value, waiting a little longer each time (3 s in total, longer than a modeset).
constexpr uint32_t kWriteRetryMax = 5u;
constexpr uint32_t kWriteRetryStepMs = 200u;

struct VcpChannelState {
    bool supported = false;
    bool pendingDirty = false;
    bool writeInFlight = false;
    uint16_t maxValue = 0u;
    uint16_t cachedValue = 0u;
    uint16_t targetValue = 0u;
    uint64_t lastProbeMs = 0u;
    uint64_t lastWriteMs = 0u;
    uint32_t writeRetries = 0u;
    uint64_t retryAtMs = 0u;
    // Last value the monitor itself reported or accepted, as opposed to the requested one above.
    bool monitorValueKnown = false;
    uint16_t monitorValue = 0u;
};

struct PendingWrite {
    ParamId param = kParamBrightness;
    uint8_t vcp = 0u;
    uint16_t wireValue = 0u;
    uint16_t logicalValue = 0u;
    bool isHdrBrightness = false;
    // The monitor should already hold this value: read it first and write only if it differs.
    bool confirmFirst = false;
    bool lastAttempt = false;
};

enum class ConfirmResult : uint8_t { kAlreadyHeld, kWrite, kReadLater };

// Decide from the Get VCP reply whether a repeated value still has to be written. A monitor that is
// switching to a new signal garbles or refuses reads for a while, so an unreadable value waits in the
// queue and is written only when the retries run out.
constexpr ConfirmResult confirm_result(const PendingWrite &w, XferStatus st, const VcpReply &reply) {
    if (st == XferStatus::kOk && vcp_reply_sane(reply)) {
        return reply.curValue == w.wireValue ? ConfirmResult::kAlreadyHeld : ConfirmResult::kWrite;
    }
    if (is_transient_probe_status(st) || !w.lastAttempt) return ConfirmResult::kReadLater;
    return ConfirmResult::kWrite;
}

constexpr uint8_t vcp_of_param(ParamId p) {
    return p == kParamBrightness      ? kVcpBrightness
           : p == kParamContrast      ? kVcpContrast
           : p == kParamSpeakerVolume ? kVcpSpeakerVolume
                                      : kVcpAudioMute;
}

struct DisplayDdcState {
    VcpChannelState ch[kParamCount] {};
    NakBreaker breaker {};
    bool probeCompleted = false;
    uint32_t probeRetryCount = 0u;
    uint64_t lastProbeAttemptMs = 0u;
    bool hdr10Active = false;
    bool hdrBrightnessLocked = false;
    bool hdrSliderBridgeEnabled = true;
    bool hdrSliderBridgeForce = false;
    bool hasSavedSdrBrightness = false;
    uint16_t savedSdrBrightness = 0u;
    uint32_t hdrRefWhiteNits = DCN41_HDR_REFWHITE_DEFAULT_NITS;
    uint32_t hdrSliderMaxNits = DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
    uint16_t hdrSliderValue = 0u;
    bool muteViaVcp8D = false;
    bool muteFallbackToVol62 = false;
    bool muted = false;
    uint16_t savedVolumeBeforeMute = 0u;
    bool commitPending = false;
    uint64_t lastCommitRequestMs = 0u;
    uint64_t lastSaveSentMs = 0u;
    bool unsavedWrite = false;

    void note_monitor_value(uint8_t vcp, uint16_t value) {
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            if (vcp_of_param(static_cast<ParamId>(i)) != vcp) continue;
            ch[i].monitorValueKnown = true;
            ch[i].monitorValue = value;
        }
    }

    bool monitor_should_hold(uint8_t vcp, uint16_t value) const {
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            if (vcp_of_param(static_cast<ParamId>(i)) == vcp) {
                return ch[i].monitorValueKnown && ch[i].monitorValue == value;
            }
        }
        return false;
    }

    bool is_hdr_slider_bridged() const {
        return hdr10Active && hdrSliderBridgeEnabled &&
               (hdrBrightnessLocked || hdrSliderBridgeForce) &&
               ch[kParamBrightness].supported && ch[kParamBrightness].maxValue > 0u;
    }

    // Physical DDC VCP 0x10 is suppressed while in HDR10 if the monitor locked it
    // OR force-bridging (garnet-hdr-slider=2) is actively owning the HDR slider.
    bool is_hdr_physical_brightness_gated() const {
        return hdr10Active && (hdrBrightnessLocked || is_hdr_slider_bridged());
    }

    void reset_for_disconnect() {
        for (uint32_t i = 0u; i < kParamCount; ++i) ch[i] = VcpChannelState {};
        breaker.reset();
        probeCompleted = false;
        probeRetryCount = 0u;
        lastProbeAttemptMs = 0u;
        hdrBrightnessLocked = false;
        hasSavedSdrBrightness = false;
        savedSdrBrightness = 0u;
        hdrSliderValue = 0u;
        muteViaVcp8D = false;
        muteFallbackToVol62 = false;
        muted = false;
        savedVolumeBeforeMute = 0u;
        commitPending = false;
        lastCommitRequestMs = 0u;
        lastSaveSentMs = 0u;
        unsavedWrite = false;
    }

    void reset_probe_retries() {
        probeRetryCount = 0u;
        lastProbeAttemptMs = 0u;
    }

    void on_hpd_reconnect_or_wake() {
        breaker.reset();
        probeRetryCount = 0u;
        lastProbeAttemptMs = 0u;
        hdrBrightnessLocked = false;
    }

    // Record the outcome of one hardware VCP probe pass. Returns true with a
    // bounded backoff delay when the caller should schedule another probe pass.
    bool record_probe_outcome(bool verified, bool transientPreempt, uint64_t nowMs,
                              uint32_t *outRetryDelayMs) {
        if (outRetryDelayMs) *outRetryDelayMs = 0u;
        lastProbeAttemptMs = nowMs;
        if (verified) {
            probeCompleted = true;
            probeRetryCount = 0u;
            return false;
        }
        if (probeRetryCount < kProbeRetryMax) {
            uint32_t delayMs = kProbeRetryBackoffMs[probeRetryCount];
            if (breaker.tripped && breaker.nextRetryMs > nowMs) {
                const uint64_t waitBreaker = breaker.nextRetryMs - nowMs;
                if (waitBreaker > delayMs) {
                    delayMs = (waitBreaker > kBreakerBackoffMs[0])
                                  ? kBreakerBackoffMs[0]
                                  : static_cast<uint32_t>(waitBreaker);
                }
            }
            ++probeRetryCount;
            probeCompleted = false;
            if (outRetryDelayMs) *outRetryDelayMs = delayMs;
            return true;
        }
        probeCompleted = !transientPreempt;
        return false;
    }

    bool in_write_cooldown(ParamId p, uint64_t nowMs) const {
        if (p >= kParamCount || ch[p].lastWriteMs == 0u) return false;
        return (nowMs < ch[p].lastWriteMs) || (nowMs - ch[p].lastWriteMs < kReadCacheThrottleMs);
    }

    bool should_probe_on_update(uint64_t nowMs) const {
        if (!breaker.allows_io(nowMs)) return false;
        if (!has_any_verified_param()) {
            return (lastProbeAttemptMs == 0u) ||
                   (nowMs >= lastProbeAttemptMs + kReadCacheThrottleMs);
        }
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            const auto p = static_cast<ParamId>(i);
            if (!ch[i].supported) continue;
            if (ch[i].pendingDirty || ch[i].writeInFlight || in_write_cooldown(p, nowMs)) {
                return false;
            }
        }
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            if (should_refresh_read_cache(static_cast<ParamId>(i), nowMs)) {
                return true;
            }
        }
        return false;
    }

    bool set_hdr10_active(bool active) {
        const bool enteredHdr = !hdr10Active && active;
        const bool exitedHdr = hdr10Active && !active;
        hdr10Active = active;
        if (enteredHdr && ch[kParamBrightness].supported && ch[kParamBrightness].maxValue > 0u) {
            savedSdrBrightness = ch[kParamBrightness].cachedValue;
            hasSavedSdrBrightness = true;
            hdrSliderValue = rdna4hdr::refwhite_nits_to_slider(
                hdrRefWhiteNits, ch[kParamBrightness].maxValue, hdrSliderMaxNits);
        } else if (!active) {
            hdrBrightnessLocked = false;
            if (hasSavedSdrBrightness && ch[kParamBrightness].supported) {
                const uint16_t restored = (savedSdrBrightness > ch[kParamBrightness].maxValue)
                                              ? ch[kParamBrightness].maxValue
                                              : savedSdrBrightness;
                ch[kParamBrightness].cachedValue = restored;
                ch[kParamBrightness].targetValue = restored;
            }
            hasSavedSdrBrightness = false;
            if (exitedHdr) {
                breaker.reset();
                reset_probe_retries();
            }
        }
        return exitedHdr;
    }

    // Reverse-sync macOS brightness slider position when refWhite or panel peak changes externally.
    // Returns true when the HDR locked-brightness slider bridge is active and IODisplayParameters
    // should reflect the updated slider value.
    bool sync_hdr_refwhite_slider(uint32_t effNits, uint32_t sliderMaxNits) {
        hdrRefWhiteNits = dcn41_hdr_refwhite_clamp(effNits);
        hdrSliderMaxNits = (sliderMaxNits > DCN41_HDR_REFWHITE_DEFAULT_NITS &&
                            sliderMaxNits <= DCN41_HDR_REFWHITE_MAX_NITS)
                               ? sliderMaxNits
                               : DCN41_HDR_SLIDER_MAX_DEFAULT_NITS;
        if (ch[kParamBrightness].supported && ch[kParamBrightness].maxValue > 0u) {
            hdrSliderValue = rdna4hdr::refwhite_nits_to_slider(
                hdrRefWhiteNits, ch[kParamBrightness].maxValue, hdrSliderMaxNits);
        }
        return is_hdr_slider_bridged();
    }

    // Handle macOS brightness slider moves while bridged in HDR10 (locked-HDR auto or force mode).
    // Never mutates saved SDR physical brightness or queues DDC/I2C writes.
    bool request_set_hdr_slider(uint32_t rawValue, uint16_t *outClamped, uint32_t *outTargetNits) {
        if (!is_hdr_slider_bridged()) return false;
        const uint16_t maxV = ch[kParamBrightness].maxValue;
        const uint16_t clamped = static_cast<uint16_t>((rawValue > maxV) ? maxV : rawValue);
        hdrSliderValue = clamped;
        const uint32_t targetNits = rdna4hdr::slider_to_refwhite_nits(clamped, maxV, hdrSliderMaxNits);
        hdrRefWhiteNits = targetNits;
        if (outClamped) *outClamped = clamped;
        if (outTargetNits) *outTargetNits = targetNits;
        return true;
    }

    bool has_any_verified_param() const {
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            if (ch[i].supported) return true;
        }
        return false;
    }

    bool can_write_param(ParamId p, uint64_t nowMs) const {
        if (p >= kParamCount || !ch[p].supported) return false;
        if (p == kParamBrightness && is_hdr_physical_brightness_gated()) return false;
        return breaker.allows_io(nowMs);
    }

    // Apply hardware Get-VCP probe result for a continuous VCP (0x10, 0x12, 0x62).
    // Fails closed if checksum/framing/range is invalid so non-DDC displays expose nothing.
    // Never clobbers cachedValue/targetValue while a write is pending, in flight, or settling.
    bool apply_continuous_probe(ParamId p, const VcpReply &reply, uint64_t nowMs) {
        if (p != kParamBrightness && p != kParamContrast && p != kParamSpeakerVolume) return false;
        if (p == kParamBrightness && is_hdr_physical_brightness_gated()) {
            return ch[p].supported;
        }
        const bool busy = ch[p].pendingDirty || ch[p].writeInFlight;
        if (!vcp_reply_sane(reply)) {
            if (busy) {
                return ch[p].supported;
            }
            ch[p].supported = false;
            ch[p].maxValue = 0u;
            return false;
        }
        ch[p].supported = true;
        ch[p].maxValue = reply.maxValue;
        note_monitor_value(vcp_of_param(p), reply.curValue);
        if (!busy && !in_write_cooldown(p, nowMs)) {
            ch[p].cachedValue = reply.curValue;
            ch[p].targetValue = reply.curValue;
            ch[p].lastProbeMs = nowMs;
        } else if (ch[p].cachedValue > ch[p].maxValue) {
            ch[p].cachedValue = ch[p].maxValue;
            if (!ch[p].pendingDirty) {
                ch[p].targetValue = ch[p].maxValue;
            }
        }
        if (p == kParamBrightness) {
            if (!hdr10Active || !hasSavedSdrBrightness) {
                savedSdrBrightness = ch[p].cachedValue;
                hasSavedSdrBrightness = true;
            }
            hdrSliderValue = rdna4hdr::refwhite_nits_to_slider(
                hdrRefWhiteNits, ch[p].maxValue, hdrSliderMaxNits);
        }
        if (p == kParamSpeakerVolume && ch[p].cachedValue > 0u) {
            savedVolumeBeforeMute = ch[p].cachedValue;
        }
        breaker.record_success();
        return true;
    }

    // Apply hardware Get-VCP probe result for VCP 0x8D (Audio Mute).
    // If 0x8D is unsupported, automatically falls back to saving/restoring VCP 0x62 = 0
    // ONLY when VCP 0x62 was itself hardware-verified.
    bool apply_mute_probe(const VcpReply &reply8D, uint64_t nowMs) {
        const bool muteBusy = ch[kParamAudioMute].pendingDirty || ch[kParamAudioMute].writeInFlight;
        const bool muteProtected = muteBusy || in_write_cooldown(kParamAudioMute, nowMs);
        if (vcp_mute_reply_sane(reply8D)) {
            muteViaVcp8D = true;
            muteFallbackToVol62 = false;
            const uint16_t cur = static_cast<uint16_t>(reply8D.curValue & 0xFFu);
            note_monitor_value(kVcpAudioMute, cur);
            ch[kParamAudioMute].supported = true;
            ch[kParamAudioMute].maxValue = kAudioMuteOff;
            if (!muteProtected) {
                muted = (cur == kAudioMuteOn);
                ch[kParamAudioMute].cachedValue = cur;
                ch[kParamAudioMute].targetValue = cur;
                ch[kParamAudioMute].lastProbeMs = nowMs;
            }
            breaker.record_success();
            return true;
        }
        muteViaVcp8D = false;
        if (ch[kParamSpeakerVolume].supported) {
            muteFallbackToVol62 = true;
            ch[kParamAudioMute].supported = true;
            ch[kParamAudioMute].maxValue = kAudioMuteOff;
            if (!muteProtected) {
                muted = (ch[kParamSpeakerVolume].cachedValue == 0u);
                if (!muted) {
                    savedVolumeBeforeMute = ch[kParamSpeakerVolume].cachedValue;
                }
                ch[kParamAudioMute].cachedValue = muted ? kAudioMuteOn : kAudioMuteOff;
                ch[kParamAudioMute].targetValue = ch[kParamAudioMute].cachedValue;
                ch[kParamAudioMute].lastProbeMs = nowMs;
            }
            return true;
        }
        muteFallbackToVol62 = false;
        if (!muteBusy) {
            ch[kParamAudioMute].supported = false;
            ch[kParamAudioMute].maxValue = 0u;
        }
        return false;
    }

    // Coalescing non-blocking write request (latest value wins; drops intermediate ticks).
    bool request_set_param(ParamId p, uint32_t rawValue, uint64_t nowMs, uint16_t *outClamped = nullptr) {
        if (!can_write_param(p, nowMs)) return false;

        uint16_t val = 0u;
        if (p == kParamAudioMute) {
            const uint32_t low = rawValue & 0xFFu;
            val = (low == kAudioMuteOn) ? kAudioMuteOn : kAudioMuteOff;
            if (val == kAudioMuteOn && !muted && ch[kParamSpeakerVolume].supported &&
                ch[kParamSpeakerVolume].cachedValue > 0u) {
                savedVolumeBeforeMute = ch[kParamSpeakerVolume].cachedValue;
            }
            muted = (val == kAudioMuteOn);
        } else {
            const uint32_t maxV = ch[p].maxValue;
            val = static_cast<uint16_t>((rawValue > maxV) ? maxV : rawValue);
            if (p == kParamSpeakerVolume && val > 0u) {
                savedVolumeBeforeMute = val;
                if (muteFallbackToVol62 && muted) {
                    muted = false;
                    ch[kParamAudioMute].cachedValue = kAudioMuteOff;
                    ch[kParamAudioMute].targetValue = kAudioMuteOff;
                    ch[kParamAudioMute].lastWriteMs = nowMs;
                    ch[kParamAudioMute].lastProbeMs = nowMs;
                }
            }
        }

        ch[p].targetValue = val;
        ch[p].cachedValue = val;
        ch[p].pendingDirty = true;
        ch[p].writeRetries = 0u;
        ch[p].retryAtMs = 0u;
        ch[p].lastWriteMs = nowMs;
        ch[p].lastProbeMs = nowMs;
        if (outClamped) *outClamped = val;
        return true;
    }

    // Request deferred EEPROM save (VCP 0x0C) with >= 2s idle debounce so slider drags never wear NVRAM.
    bool request_commit(uint64_t nowMs) {
        if (!has_any_verified_param() || !breaker.allows_io(nowMs)) return false;
        commitPending = true;
        lastCommitRequestMs = nowMs;
        return true;
    }

    bool should_send_save_now(uint64_t nowMs) const {
        if (!commitPending || !breaker.allows_io(nowMs)) return false;
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            if (ch[i].supported && ch[i].pendingDirty) return false;
        }
        if (nowMs < lastCommitRequestMs + kSaveDebounceMs) return false;
        if (lastSaveSentMs != 0u && nowMs < lastSaveSentMs + kSaveDebounceMs) return false;
        return true;
    }

    // Consume the save request. Returns false when no value changed since the last save, so there is
    // nothing to send.
    bool mark_save_sent(uint64_t nowMs) {
        commitPending = false;
        if (!unsavedWrite) return false;
        unsavedWrite = false;
        lastSaveSentMs = nowMs;
        return true;
    }

    // Pop one dirty coalesced write for the async worker; translates mute 0x8D fallback to VCP 0x62.
    bool pop_next_pending_write(uint64_t nowMs, PendingWrite *out) {
        if (!out) return false;
        static constexpr ParamId kOrder[kParamCount] = {
            kParamBrightness, kParamContrast, kParamAudioMute, kParamSpeakerVolume
        };
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            const ParamId p = kOrder[i];
            if (!ch[p].supported || !ch[p].pendingDirty) continue;
            if (p == kParamBrightness && is_hdr_physical_brightness_gated()) {
                ch[p].pendingDirty = false;
                continue;
            }
            if (nowMs < ch[p].retryAtMs) continue;
            if (!breaker.allows_io(nowMs)) return false;

            out->param = p;
            out->logicalValue = ch[p].targetValue;
            out->isHdrBrightness = (p == kParamBrightness && hdr10Active);

            if (p == kParamBrightness) {
                out->vcp = kVcpBrightness;
                out->wireValue = ch[p].targetValue;
            } else if (p == kParamContrast) {
                out->vcp = kVcpContrast;
                out->wireValue = ch[p].targetValue;
            } else if (p == kParamSpeakerVolume) {
                out->vcp = kVcpSpeakerVolume;
                out->wireValue = ch[p].targetValue;
            } else {
                // kParamAudioMute
                if (muteViaVcp8D) {
                    out->vcp = kVcpAudioMute;
                    out->wireValue = ch[p].targetValue;
                } else if (muteFallbackToVol62 && ch[kParamSpeakerVolume].supported) {
                    out->vcp = kVcpSpeakerVolume;
                    if (ch[p].targetValue == kAudioMuteOn) {
                        out->wireValue = 0u;
                    } else {
                        uint16_t restore = savedVolumeBeforeMute;
                        if (restore == 0u) {
                            restore = static_cast<uint16_t>(ch[kParamSpeakerVolume].maxValue / 2u);
                            if (restore == 0u) restore = 1u;
                        }
                        if (restore > ch[kParamSpeakerVolume].maxValue) {
                            restore = ch[kParamSpeakerVolume].maxValue;
                        }
                        out->wireValue = restore;
                    }
                } else {
                    ch[p].pendingDirty = false;
                    continue;
                }
            }

            out->confirmFirst = monitor_should_hold(out->vcp, out->wireValue);
            out->lastAttempt = ch[p].writeRetries >= kWriteRetryMax;
            ch[p].pendingDirty = false;
            ch[p].writeInFlight = true;
            return true;
        }
        return false;
    }

    // Put a write that never reached the monitor back, unless a newer value is already queued.
    void requeue_write(ParamId p, uint64_t nowMs) {
        if (p >= kParamCount || !ch[p].supported || ch[p].pendingDirty ||
            ch[p].writeRetries >= kWriteRetryMax) {
            return;
        }
        ++ch[p].writeRetries;
        ch[p].retryAtMs = nowMs + kWriteRetryStepMs * ch[p].writeRetries;
        ch[p].pendingDirty = true;
    }

    // Earliest time a requeued write is due; 0 when none is waiting.
    uint64_t next_write_retry_ms() const {
        uint64_t due = 0u;
        for (uint32_t i = 0u; i < kParamCount; ++i) {
            if (ch[i].supported && ch[i].pendingDirty && ch[i].retryAtMs != 0u &&
                (due == 0u || ch[i].retryAtMs < due)) {
                due = ch[i].retryAtMs;
            }
        }
        return due;
    }

    void complete_write(const PendingWrite &w, XferStatus st, uint64_t nowMs,
                        bool *outHdrLockedNow = nullptr,
                        uint32_t *outBridgeTargetNits = nullptr,
                        bool alreadyHeld = false) {
        if (outHdrLockedNow) *outHdrLockedNow = false;
        if (outBridgeTargetNits) *outBridgeTargetNits = 0u;
        if (w.param < kParamCount) {
            ch[w.param].writeInFlight = false;
        }
        if (is_transient_probe_status(st)) {
            requeue_write(w.param, nowMs);
            return;
        }
        if (st == XferStatus::kOk) {
            note_monitor_value(w.vcp, w.wireValue);
            if (!alreadyHeld) unsavedWrite = true;
            if (w.param < kParamCount) {
                if (!ch[w.param].pendingDirty) ch[w.param].retryAtMs = 0u;
                ch[w.param].lastWriteMs = nowMs;
                ch[w.param].lastProbeMs = nowMs;
            }
            if (w.param == kParamBrightness && !hdr10Active) {
                savedSdrBrightness = w.logicalValue;
                hasSavedSdrBrightness = true;
            }
            if (w.param == kParamAudioMute && muteFallbackToVol62 &&
                ch[kParamSpeakerVolume].supported &&
                !ch[kParamSpeakerVolume].pendingDirty &&
                !ch[kParamSpeakerVolume].writeInFlight) {
                ch[kParamSpeakerVolume].cachedValue = w.wireValue;
                ch[kParamSpeakerVolume].targetValue = w.wireValue;
                ch[kParamSpeakerVolume].lastWriteMs = nowMs;
                ch[kParamSpeakerVolume].lastProbeMs = nowMs;
            }
            breaker.record_success();
            return;
        }
        if (w.isHdrBrightness && (st == XferStatus::kNack || st == XferStatus::kVcpUnsupported)) {
            // Many HDR10 monitors lock OSD luminance; gate HDR physical DDC brightness without
            // tripping the global breaker, preserve SDR physical brightness, and bridge slider
            // moves to HDR10 SDR reference white when enabled.
            if (hdr10Active) {
                hdrBrightnessLocked = true;
                ch[kParamBrightness].pendingDirty = false;
                if (hasSavedSdrBrightness && ch[kParamBrightness].supported) {
                    const uint16_t restored = (savedSdrBrightness > ch[kParamBrightness].maxValue)
                                                  ? ch[kParamBrightness].maxValue
                                                  : savedSdrBrightness;
                    ch[kParamBrightness].cachedValue = restored;
                    ch[kParamBrightness].targetValue = restored;
                }
                if (outHdrLockedNow) *outHdrLockedNow = true;
                if (is_hdr_slider_bridged()) {
                    const uint16_t maxV = ch[kParamBrightness].maxValue;
                    const uint16_t clamped = (w.logicalValue > maxV) ? maxV : w.logicalValue;
                    hdrSliderValue = clamped;
                    const uint32_t targetNits =
                        rdna4hdr::slider_to_refwhite_nits(clamped, maxV, hdrSliderMaxNits);
                    hdrRefWhiteNits = targetNits;
                    if (outBridgeTargetNits) *outBridgeTargetNits = targetNits;
                }
            }
            return;
        }
        if (st == XferStatus::kNack || st == XferStatus::kTimeout || st == XferStatus::kAborted) {
            breaker.record_failure(nowMs);
        }
    }

    // 0 Hz idle polling: UI read refresh is strictly throttled to >= 2000 ms
    // and suppressed while a write is pending, in flight, or settling.
    bool should_refresh_read_cache(ParamId p, uint64_t nowMs) const {
        if (p >= kParamCount || !ch[p].supported || !breaker.allows_io(nowMs)) return false;
        if (p == kParamBrightness && is_hdr_physical_brightness_gated()) return false;
        if (ch[p].pendingDirty || ch[p].writeInFlight || in_write_cooldown(p, nowMs)) return false;
        if (ch[p].lastProbeMs == 0u) return true;
        return nowMs >= ch[p].lastProbeMs + kReadCacheThrottleMs;
    }

    // Synchronize cached state when third-party tools write VCP directly through GarnetI2CInterface.
    bool apply_external_set_vcp(uint8_t vcp, uint16_t value, uint64_t nowMs, ParamId *outUpdated) {
        ParamId p = kParamCount;
        if (vcp == kVcpBrightness) p = kParamBrightness;
        else if (vcp == kVcpContrast) p = kParamContrast;
        else if (vcp == kVcpSpeakerVolume) p = kParamSpeakerVolume;
        else if (vcp == kVcpAudioMute) p = kParamAudioMute;
        else return false;

        if (!ch[p].supported) return false;
        const uint16_t previous = ch[p].cachedValue;
        uint16_t clamped = value;
        if (p == kParamAudioMute) {
            const uint8_t low = static_cast<uint8_t>(value & 0xFFu);
            if (low != kAudioMuteOn && low != kAudioMuteOff) return false;
            clamped = low;
            muted = (low == kAudioMuteOn);
        } else {
            if (clamped > ch[p].maxValue) clamped = ch[p].maxValue;
            if (p == kParamSpeakerVolume && clamped > 0u) {
                savedVolumeBeforeMute = clamped;
            }
        }
        note_monitor_value(vcp, clamped);
        ch[p].cachedValue = clamped;
        ch[p].targetValue = clamped;
        ch[p].lastWriteMs = nowMs;
        ch[p].lastProbeMs = nowMs;
        if (outUpdated) *outUpdated = p;
        return clamped != previous;
    }
};

// ---- IODisplayParameters Snapshot & Non-Destructive Merge --------------------------------------

constexpr char kDisplayParamKeyBrightness[]    = "brightness";
constexpr char kDisplayParamKeyContrast[]      = "contrast";
constexpr char kDisplayParamKeySpeakerVolume[] = "speaker-volume";
constexpr char kDisplayParamKeyAudioMute[]     = "audio-mute-and-screen-blank";
constexpr char kDisplayParamKeyCommit[]        = "commit";

inline bool ddc_cstr_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

inline const char *param_id_to_key_name(ParamId p) {
    switch (p) {
        case kParamBrightness:    return kDisplayParamKeyBrightness;
        case kParamContrast:      return kDisplayParamKeyContrast;
        case kParamSpeakerVolume: return kDisplayParamKeySpeakerVolume;
        case kParamAudioMute:     return kDisplayParamKeyAudioMute;
        default:                  return nullptr;
    }
}

inline bool is_managed_ddc_param_key(const char *keyName) {
    return ddc_cstr_eq(keyName, kDisplayParamKeyBrightness) ||
           ddc_cstr_eq(keyName, kDisplayParamKeyContrast) ||
           ddc_cstr_eq(keyName, kDisplayParamKeySpeakerVolume) ||
           ddc_cstr_eq(keyName, kDisplayParamKeyAudioMute) ||
           ddc_cstr_eq(keyName, kDisplayParamKeyCommit);
}

struct VerifiedParamEntry {
    ParamId param     = kParamBrightness;
    bool    supported = false;
    int32_t minValue  = 0;
    int32_t maxValue  = 0;
    int32_t value     = 0;
};

struct VerifiedParamsSnapshot {
    VerifiedParamEntry entries[kParamCount] {};
    uint32_t signature = 0u;
    bool     hasAny    = false;
};

inline VerifiedParamsSnapshot snapshot_verified_params(const DisplayDdcState &ddc) {
    VerifiedParamsSnapshot snap {};
    uint32_t sig = 2166136261u;
    for (uint32_t i = 0u; i < kParamCount; ++i) {
        const auto p = static_cast<ParamId>(i);
        const VcpChannelState &ch = ddc.ch[i];
        snap.entries[i].param = p;
        snap.entries[i].supported = ch.supported;
        sig = (sig ^ static_cast<uint32_t>(ch.supported)) * 16777619u;
        if (!ch.supported) continue;
        snap.hasAny = true;
        const uint16_t reportedVal =
            (p == kParamBrightness && ddc.is_hdr_slider_bridged()) ? ddc.hdrSliderValue : ch.cachedValue;
        snap.entries[i].minValue = (p == kParamAudioMute) ? static_cast<int32_t>(kAudioMuteOn) : 0;
        snap.entries[i].maxValue = static_cast<int32_t>(ch.maxValue);
        snap.entries[i].value    = static_cast<int32_t>(reportedVal);
        sig = (sig ^ static_cast<uint32_t>(ch.maxValue)) * 16777619u;
        sig = (sig ^ static_cast<uint32_t>(reportedVal)) * 16777619u;
    }
    snap.signature = sig;
    return snap;
}

// Decide whether an accepted doIntegerSet can rely on in-place mutation of IODisplay's
// IODisplayParameters dictionary, or must republish a fresh merged dictionary to IORegistry.
constexpr bool do_integer_set_needs_republish(bool updatedInPlace,
                                              bool liveParamsMatched,
                                              bool paramsPublished,
                                              bool secondaryParamChanged) {
    return !updatedInPlace || !liveParamsMatched || !paramsPublished || secondaryParamChanged;
}

// Decide whether a completed async write requires republishing IODisplayParameters to IORegistry.
constexpr bool post_write_needs_display_sync(bool hasDisplay,
                                             bool paramHandlerEnabled,
                                             bool snapHasAny,
                                             bool paramsPublished,
                                             uint32_t publishedSignature,
                                             uint32_t currentSignature) {
    return hasDisplay && paramHandlerEnabled && snapHasAny &&
           (!paramsPublished || publishedSignature != currentSignature);
}

// Populate a fresh private IODisplayParameters dictionary by preserving non-DDC entries
// (e.g. AppleDisplay bgsc/ggsc/rgsc/vblm/ownr) and recreating only verified DDC entries.
template <typename PreserveExistingFn, typename SetParamFn, typename SetCommitFn>
inline bool populate_merged_display_params(const VerifiedParamsSnapshot &snap,
                                           PreserveExistingFn &&preserveNonDdcExisting,
                                           SetParamFn &&setVerifiedParam,
                                           SetCommitFn &&setCommitParam) {
    if (!snap.hasAny) return false;
    if (!preserveNonDdcExisting()) return false;
    bool anyAdded = false;
    for (uint32_t i = 0u; i < kParamCount; ++i) {
        const VerifiedParamEntry &e = snap.entries[i];
        if (!e.supported) continue;
        if (setVerifiedParam(e)) {
            anyAdded = true;
        }
    }
    if (!anyAdded) return false;
    (void)setCommitParam();
    return true;
}

// ---- Pure DCN 4.1 Transport Request & Hardware Callbacks ---------------------------------------

struct TransportReq {
    uint32_t sendType = kTxnNone;
    uint32_t replyType = kTxnNone;
    uint32_t commFlags = 0u;
    uint32_t sendAddress = 0u;
    uint32_t replyAddress = 0u;
    uint8_t sendSubAddress = 0u;
    uint8_t replySubAddress = 0u;
    uint32_t minReplyDelayMs = 0u;
    const uint8_t *sendBuf = nullptr;
    uint32_t sendBytes = 0u;
    uint8_t *replyBuf = nullptr;
    uint32_t replyBytes = 0u;
    bool fromUserspace = false;
};

struct TransportResult {
    XferStatus status = XferStatus::kBadArg;
    uint32_t sendBytesDone = 0u;
    uint32_t replyBytesDone = 0u;
};

// ---- Pure HDMI/DVI DC_I2C Multi-Byte Transport (lines 0..3, up to 128 B, lock-released delay) --

struct DcI2cHw {
    void *cookie = nullptr;
    void (*lock)(void *) = nullptr;
    void (*unlock)(void *) = nullptr;
    uint32_t (*rd)(void *, uint32_t baseIdx, uint32_t off) = nullptr;
    bool (*wr2)(void *, uint32_t off, uint32_t val) = nullptr;
    uint64_t (*nowUs)(void *) = nullptr;
    void (*delayUs)(void *, uint32_t us) = nullptr;
    void (*sleepMs)(void *, uint32_t ms) = nullptr;
    bool (*isPreempted)(void *) = nullptr;
};

namespace detail {

inline XferStatus dc_i2c_run_burst_locked(const DcI2cHw &hw, uint32_t line, uint32_t speedKhz,
                                          bool hasWrite, uint8_t writeAddr8,
                                          bool hasSubAddr, uint8_t subAddr,
                                          const uint8_t *writeBuf, uint32_t writeLen,
                                          bool hasRead, uint8_t readAddr8,
                                          uint8_t *readBuf, uint32_t readLen) {
    if (line >= kMaxDdcLines || !hw.rd || !hw.wr2 || !hw.delayUs) return XferStatus::kBadArg;
    if (!hasWrite && !hasRead) return XferStatus::kBadArg;

    const uint32_t totalWriteData = (hasWrite ? (writeLen + (hasSubAddr ? 1u : 0u)) : 0u);
    const uint32_t fifoPush = (hasWrite ? (1u + totalWriteData) : 0u) + (hasRead ? 1u : 0u);
    const uint32_t totalFifo = fifoPush + (hasRead ? readLen : 0u);
    if (totalWriteData > kDcI2cFifoCapacity || (hasRead && (readLen == 0u || readLen > kDcI2cFifoCapacity)) ||
        totalFifo > kDcI2cFifoCapacity) {
        return XferStatus::kBadArg;
    }

    const uint32_t rSetup = RDNA4DR_I2C_DDC1_SETUP + 2u * line;
    const uint32_t rSpeed = RDNA4DR_I2C_DDC1_SPEED + 2u * line;

    uint32_t arb = hw.rd(hw.cookie, 2u, RDNA4DR_I2C_ARBITRATION);
    uint32_t entry = rdna4dr_arb_entry(arb);
    if (entry == RDNA4DR_ENGINE_DEAD) return XferStatus::kIoError;
    if (entry != 0u) return XferStatus::kBusy;

    // Wake engine and DIO I2C SRAM before arbitration request (matches dispread_flow.h).
    if (!hw.wr2(hw.cookie, RDNA4DR_I2C_CONTROL, 0u)) return XferStatus::kWriteRefused;
    const uint32_t memPwr = hw.rd(hw.cookie, 2u, RDNA4DR_DIO_MEM_PWR_CTRL);
    if (memPwr != 0xFFFFFFFFu && (memPwr & 1u) != 0u) {
        if (!hw.wr2(hw.cookie, RDNA4DR_DIO_MEM_PWR_CTRL, memPwr & ~1u)) return XferStatus::kWriteRefused;
        for (int i = 0; i < 10; ++i) {
            const uint32_t pwrSt = hw.rd(hw.cookie, 2u, RDNA4DR_DIO_MEM_PWR_STATUS);
            if (pwrSt == 0xFFFFFFFFu || (pwrSt & 1u) == 0u) break;
            hw.delayUs(hw.cookie, 1u);
        }
    }
    if (!hw.wr2(hw.cookie, rSetup, hw.rd(hw.cookie, 2u, rSetup) | RDNA4DR_SETUP_CLK_EN)) {
        return XferStatus::kWriteRefused;
    }

    arb = hw.rd(hw.cookie, 2u, RDNA4DR_I2C_ARBITRATION);
    entry = rdna4dr_arb_entry(arb);
    if (entry != 0u) return (entry == RDNA4DR_ENGINE_DEAD) ? XferStatus::kIoError : XferStatus::kBusy;
    if (!hw.wr2(hw.cookie, RDNA4DR_I2C_ARBITRATION, arb | RDNA4DR_ARB_SW_USE_REQ)) {
        return XferStatus::kWriteRefused;
    }
    arb = hw.rd(hw.cookie, 2u, RDNA4DR_I2C_ARBITRATION);
    if (!rdna4dr_arb_granted(arb)) {
        (void)hw.wr2(hw.cookie, RDNA4DR_I2C_ARBITRATION,
                     hw.rd(hw.cookie, 2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
        return XferStatus::kBusy;
    }

    XferStatus st = XferStatus::kOk;
    do {
        if (!hw.wr2(hw.cookie, rSetup, RDNA4DR_SETUP_VALUE) ||
            !hw.wr2(hw.cookie, RDNA4DR_I2C_CONTROL,
                    RDNA4DR_CTL_SW_STATUS_RESET | (line << RDNA4DR_CTL_DDC_SELECT_SHIFT)) ||
            !hw.wr2(hw.cookie, RDNA4DR_I2C_ARBITRATION,
                    (hw.rd(hw.cookie, 2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_USE_REQ) &
                        ~RDNA4DR_ARB_NO_QUEUED_SW_GO)) {
            st = XferStatus::kWriteRefused;
            break;
        }

        const uint32_t mtb = hw.rd(hw.cookie, 1u, RDNA4DR_MICROSECOND_TIME_BASE_DIV);
        const uint32_t refBase = mtb & 0x7Fu;
        uint32_t xtalDiv = (mtb >> 8) & 0x7Fu;
        if (mtb != 0xFFFFFFFFu && refBase != 0u) {
            if (xtalDiv == 0u) xtalDiv = 2u;
            const uint32_t targetKhz = (speedKhz >= 10u && speedKhz <= 400u) ? speedKhz : kDdcCiI2cSpeedKhz;
            uint32_t prescale = (refBase * 1000u / xtalDiv) / targetKhz;
            if (prescale == 0u) prescale = 1u;
            if (prescale > 0xFFFFu) prescale = 0xFFFFu;
            if (!hw.wr2(hw.cookie, rSpeed, (prescale << 16) | (2u << 8) | 2u)) {
                st = XferStatus::kWriteRefused;
                break;
            }
        }

        uint32_t txnIdx = 0u;
        if (hasWrite) {
            uint32_t tx = RDNA4DR_TXN_STOP_ON_NACK | RDNA4DR_TXN_START |
                          ((totalWriteData & 0xFFu) << RDNA4DR_TXN_COUNT_SHIFT);
            if (!hasRead) tx |= RDNA4DR_TXN_STOP;
            if (!hw.wr2(hw.cookie, RDNA4DR_I2C_TRANSACTION0 + txnIdx, tx)) {
                st = XferStatus::kWriteRefused;
                break;
            }
            ++txnIdx;
        }
        if (hasRead) {
            const uint32_t tx = RDNA4DR_TXN_STOP_ON_NACK | RDNA4DR_TXN_START | RDNA4DR_TXN_STOP |
                                RDNA4DR_TXN_READ | ((readLen & 0xFFu) << RDNA4DR_TXN_COUNT_SHIFT);
            if (!hw.wr2(hw.cookie, RDNA4DR_I2C_TRANSACTION0 + txnIdx, tx)) {
                st = XferStatus::kWriteRefused;
                break;
            }
            ++txnIdx;
        }

        bool firstPush = true;
        auto pushByte = [&](uint8_t b) -> bool {
            const uint32_t word = (firstPush ? RDNA4DR_DATA_INDEX_WRITE : 0u) |
                                  (static_cast<uint32_t>(b) << RDNA4DR_DATA_SHIFT);
            firstPush = false;
            return hw.wr2(hw.cookie, RDNA4DR_I2C_DATA, word);
        };

        if (hasWrite) {
            if (!pushByte(writeAddr8)) { st = XferStatus::kWriteRefused; break; }
            if (hasSubAddr && !pushByte(subAddr)) { st = XferStatus::kWriteRefused; break; }
            for (uint32_t i = 0u; i < writeLen; ++i) {
                if (!pushByte(writeBuf[i])) { st = XferStatus::kWriteRefused; break; }
            }
            if (st != XferStatus::kOk) break;
        }
        if (hasRead) {
            if (!pushByte(readAddr8)) { st = XferStatus::kWriteRefused; break; }
        }

        const uint32_t ctl = (line << RDNA4DR_CTL_DDC_SELECT_SHIFT) |
                             ((txnIdx - 1u) << RDNA4DR_CTL_TXN_COUNT_SHIFT);
        if (!hw.wr2(hw.cookie, RDNA4DR_I2C_CONTROL, ctl) ||
            !hw.wr2(hw.cookie, RDNA4DR_I2C_CONTROL, ctl | RDNA4DR_CTL_GO)) {
            st = XferStatus::kWriteRefused;
            break;
        }

        // Bounded poll: 20 ms per transaction (10 us steps).
        const uint32_t maxPolls = txnIdx * RDNA4DR_DDC_POLL_PER_TXN;
        bool finished = false;
        for (uint32_t poll = 0u; poll < maxPolls; ++poll) {
            if (hw.isPreempted && hw.isPreempted(hw.cookie)) {
                st = XferStatus::kPreempted;
                finished = true;
                break;
            }
            const uint32_t sw = hw.rd(hw.cookie, 2u, RDNA4DR_I2C_SW_STATUS);
            const int vd = rdna4dr_sw_status_verdict(sw);
            if (vd == 0) {
                finished = true;
                break;
            }
            if (vd > 0) {
                if (vd == static_cast<int>(RDNA4DR_NACK)) st = XferStatus::kNack;
                else if (vd == static_cast<int>(RDNA4DR_TIMEOUT)) st = XferStatus::kTimeout;
                else if (vd == static_cast<int>(RDNA4DR_ABORTED)) st = XferStatus::kAborted;
                else st = XferStatus::kOverflow;
                finished = true;
                break;
            }
            hw.delayUs(hw.cookie, RDNA4DR_DDC_POLL_STEP_US);
        }
        if (!finished) {
            st = XferStatus::kTimeout;
            break;
        }
        if (st != XferStatus::kOk) break;

        if (hasRead) {
            if (!hw.wr2(hw.cookie, RDNA4DR_I2C_DATA,
                        RDNA4DR_DATA_INDEX_WRITE | RDNA4DR_DATA_READ |
                            (fifoPush << RDNA4DR_DATA_INDEX_SHIFT))) {
                st = XferStatus::kWriteRefused;
                break;
            }
            for (uint32_t i = 0u; i < readLen; ++i) {
                readBuf[i] = static_cast<uint8_t>((hw.rd(hw.cookie, 2u, RDNA4DR_I2C_DATA) >> RDNA4DR_DATA_SHIFT) & 0xFFu);
            }
        }
    } while (false);

    // Always release HW arbitration before returning so no sleep ever holds DC_I2C ownership.
    (void)hw.wr2(hw.cookie, RDNA4DR_I2C_CONTROL, RDNA4DR_CTL_SOFT_RESET | RDNA4DR_CTL_SW_STATUS_RESET);
    (void)hw.wr2(hw.cookie, rSetup, 0u);
    (void)hw.wr2(hw.cookie, RDNA4DR_I2C_ARBITRATION,
                 hw.rd(hw.cookie, 2u, RDNA4DR_I2C_ARBITRATION) | RDNA4DR_ARB_SW_DONE_USING);
    return st;
}

}  // namespace detail

// Execute an I2C / DDC/CI transaction over DCN 4.1 DC_I2C (HDMI/DVI lines 0..3).
// Explicitly releases BOTH HW arbitration and gDcnI2cLock across minReplyDelayMs.
inline TransportResult dc_i2c_execute(const DcI2cHw &hw, uint32_t line, const TransportReq &req) {
    TransportResult res {};
    if (line >= kMaxDdcLines || !hw.rd || !hw.wr2 || !hw.delayUs) {
        res.status = XferStatus::kBadArg;
        return res;
    }
    if (req.sendType == kTxnDpNative || req.replyType == kTxnDpNative) {
        res.status = XferStatus::kUnsupported;
        return res;
    }
    if (req.sendType == kTxnNone && req.replyType == kTxnNone) {
        res.status = XferStatus::kOk;
        return res;
    }

    const bool useSub = (req.commFlags & kCommFlagUseSubAddress) != 0u;
    const bool hasSend = (req.sendType != kTxnNone);
    const bool hasReply = (req.replyType != kTxnNone);
    if (hasSend && req.sendBytes > kMaxI2cPayload) { res.status = XferStatus::kBadArg; return res; }
    if (hasSend && req.sendBytes > 0u && !req.sendBuf) { res.status = XferStatus::kBadArg; return res; }
    if (hasReply && (req.replyBytes == 0u || req.replyBytes > kMaxI2cPayload || !req.replyBuf)) {
        res.status = XferStatus::kBadArg;
        return res;
    }

    const uint8_t sendAddr7 = normalize_i2c_addr7(req.sendAddress);
    const uint8_t replyAddr7 = normalize_i2c_addr7(req.replyAddress);
    const uint32_t speedKhz = (sendAddr7 == kDdcAddr7 || replyAddr7 == kDdcAddr7)
                                  ? kDdcCiI2cSpeedKhz
                                  : kStandardI2cSpeedKhz;

    const bool isCombined =
        hasSend && hasReply &&
        (req.sendType == kTxnCombined || req.replyType == kTxnCombined) &&
        req.minReplyDelayMs == 0u;

    if (isCombined) {
        if (hw.lock) hw.lock(hw.cookie);
        res.status = detail::dc_i2c_run_burst_locked(
            hw, line, speedKhz,
            true, i2c_write_addr8(sendAddr7), useSub, req.sendSubAddress, req.sendBuf, req.sendBytes,
            true, i2c_read_addr8(replyAddr7), req.replyBuf, req.replyBytes);
        if (hw.unlock) hw.unlock(hw.cookie);
        if (res.status == XferStatus::kOk) {
            res.sendBytesDone = req.sendBytes;
            res.replyBytesDone = req.replyBytes;
        }
        return res;
    }

    // Phase 1: optional write burst (holds HW arb + gDcnI2cLock only for the wire burst).
    if (hasSend) {
        if (hw.lock) hw.lock(hw.cookie);
        res.status = detail::dc_i2c_run_burst_locked(
            hw, line, speedKhz,
            true, i2c_write_addr8(sendAddr7), useSub, req.sendSubAddress, req.sendBuf, req.sendBytes,
            false, 0u, nullptr, 0u);
        if (hw.unlock) hw.unlock(hw.cookie);
        if (res.status != XferStatus::kOk) return res;
        res.sendBytesDone = req.sendBytes;
    }

    // Inter-transaction DDC/CI delay: BOTH HW arb and gDcnI2cLock are released here.
    if (hasSend && hasReply) {
        const uint32_t delayMs = clamp_reply_delay_ms(req.minReplyDelayMs);
        if (delayMs > 0u) {
            if (hw.sleepMs) hw.sleepMs(hw.cookie, delayMs);
            else hw.delayUs(hw.cookie, delayMs * 1000u);
        }
        if (hw.isPreempted && hw.isPreempted(hw.cookie)) {
            res.status = XferStatus::kPreempted;
            return res;
        }
    }

    // Phase 2: optional read burst.
    if (hasReply) {
        uint32_t readLen = req.replyBytes;
        if (req.replyType == kTxnDdcCiReply && readLen > kMaxDdcCiReadWindow) {
            readLen = kMaxDdcCiReadWindow;
        }
        const bool subOnlyWrite = (!hasSend && useSub);
        if (hw.lock) hw.lock(hw.cookie);
        res.status = detail::dc_i2c_run_burst_locked(
            hw, line, speedKhz,
            subOnlyWrite, i2c_write_addr8(replyAddr7), subOnlyWrite, req.replySubAddress, nullptr, 0u,
            true, i2c_read_addr8(replyAddr7), req.replyBuf, readLen);
        if (hw.unlock) hw.unlock(hw.cookie);
        if (res.status != XferStatus::kOk) return res;

        if (req.replyType == kTxnDdcCiReply && readLen >= 2u) {
            uint32_t embeddedLen = 0u;
            if (ddc_reply_total_len(req.replyBuf[0], req.replyBuf[1], &embeddedLen)) {
                res.replyBytesDone = (embeddedLen <= readLen) ? embeddedLen : readLen;
            } else {
                res.replyBytesDone = readLen;
            }
        } else {
            res.replyBytesDone = readLen;
        }
    }

    res.status = XferStatus::kOk;
    return res;
}

// ---- Pure DisplayPort DP_AUX0..3 Multi-Chunk I2C-over-AUX & Native Transport -------------------

struct DpAuxHw {
    void *cookie = nullptr;
    void (*lock)(void *) = nullptr;
    void (*unlock)(void *) = nullptr;
    uint32_t (*rdSeg2)(void *, uint32_t seg2Off) = nullptr;
    bool (*wrSeg2)(void *, uint32_t seg2Off, uint32_t val) = nullptr;
    uint64_t (*nowUs)(void *) = nullptr;
    void (*delayUs)(void *, uint32_t us) = nullptr;
    void (*sleepMs)(void *, uint32_t ms) = nullptr;
    bool (*isPreempted)(void *) = nullptr;
};

namespace detail {

constexpr uint32_t aux_reg_off(uint32_t inst, uint32_t reg) {
    return kSeg2AuxBase0 + inst * kSeg2AuxStride + reg;
}

constexpr uint32_t hpd_reg_off(uint32_t hpd) {
    return kSeg2HpdBase0 + hpd * kSeg2HpdStride;
}

struct AuxSession {
    const DpAuxHw *hw = nullptr;
    uint32_t inst = 0u;
    uint32_t hpd = 0u;
    bool requested = false;
    bool owned = false;
    uint64_t deadlineUs = 0u;
    XferStatus fault = XferStatus::kOk;
};

inline bool aux_preempted(const AuxSession &s) {
    return s.hw->isPreempted && s.hw->isPreempted(s.hw->cookie);
}

inline bool aux_time_ok(AuxSession &s) {
    if (aux_preempted(s)) {
        s.fault = XferStatus::kPreempted;
        return false;
    }
    if (s.hw->nowUs(s.hw->cookie) >= s.deadlineUs) {
        s.fault = XferStatus::kTimeout;
        return false;
    }
    return true;
}

inline bool aux_hpd_connected(AuxSession &s) {
    const uint32_t hs = s.hw->rdSeg2(s.hw->cookie, hpd_reg_off(s.hpd));
    if (hs == 0xFFFFFFFFu) {
        s.fault = XferStatus::kIoError;
        return false;
    }
    if ((hs & 0x12u) != 0x12u) {
        s.fault = XferStatus::kDisconnected;
        return false;
    }
    return true;
}

inline XferStatus aux_acquire(AuxSession &s) {
    s.owned = false;
    s.requested = false;
    if (!aux_time_ok(s)) return s.fault;
    if (!aux_hpd_connected(s)) return s.fault;

    uint32_t arb = 0u;
    uint32_t sw = 0u;
    bool freeNow = false;
    for (uint32_t attempt = 0u; attempt < 20u; ++attempt) {
        if (!aux_time_ok(s)) return s.fault;
        arb = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegArbControl));
        sw = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwControl));
        if (arb == 0xFFFFFFFFu || sw == 0xFFFFFFFFu) {
            return s.fault = XferStatus::kIoError;
        }
        const uint32_t owner = (arb >> 2) & 3u;
        if (owner != 2u && (sw & 1u) == 0u) {
            freeNow = true;
            break;
        }
        if (s.hw->sleepMs) s.hw->sleepMs(s.hw->cookie, 1u);
        else s.hw->delayUs(s.hw->cookie, 250u);
    }
    if (!freeNow) return s.fault = XferStatus::kBusy;

    if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegArbControl),
                      (arb & ~0x20000u) | 0x10000u)) {
        return s.fault = XferStatus::kWriteRefused;
    }
    s.requested = true;
    for (uint32_t poll = 0u; poll < 20u; ++poll) {
        arb = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegArbControl));
        if (arb == 0xFFFFFFFFu) return s.fault = XferStatus::kIoError;
        if (((arb >> 2) & 3u) == 1u) {
            s.owned = true;
            return s.fault = XferStatus::kOk;
        }
        s.hw->delayUs(s.hw->cookie, 50u);
    }
    return s.fault = XferStatus::kBusy;
}

inline void aux_release(AuxSession &s) {
    if (!s.requested) {
        s.owned = false;
        return;
    }
    const uint32_t arb = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegArbControl));
    if (arb != 0xFFFFFFFFu && ((arb & 0xCu) == 0u || (s.owned && (arb & 0xCu) == 4u))) {
        (void)s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegArbControl),
                           (arb & ~0x10000u) | 0x20000u);
    }
    s.owned = false;
    s.requested = false;
}

// Single raw DP AUX packet (<= 16 B). On write ACK with 1 payload byte, sets *outWriteAckBytes = M;
// a bare ACK leaves it at len, or at 0xFF ("all of it") for a write status update.
inline int aux_xfer_once(AuxSession &s, uint8_t action, uint32_t address,
                         const uint8_t *txData, uint8_t len,
                         uint8_t *rxData, uint8_t rxCap, uint8_t *outRxGot,
                         uint8_t *outWriteAckBytes) {
    if (outRxGot) *outRxGot = 0u;
    if (outWriteAckBytes) {
        *outWriteAckBytes = ((action & kAuxI2cWriteStatusUpdate) != 0u) ? uint8_t { 0xFFu } : len;
    }
    const bool isWrite = (action & 0x10u) == 0u;
    if (!s.owned || address > 0xFFFFFu || len > kAuxMaxChunk || rxCap > kAuxMaxChunk) {
        s.fault = XferStatus::kBadArg;
        return -1;
    }
    if (!aux_time_ok(s) || !aux_hpd_connected(s)) return -1;

    const uint32_t arb = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegArbControl));
    uint32_t sw = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwControl));
    if (arb == 0xFFFFFFFFu || sw == 0xFFFFFFFFu) { s.fault = XferStatus::kIoError; return -1; }
    if (((arb >> 2) & 3u) != 1u || (sw & 1u) != 0u) { s.fault = XferStatus::kBusy; return -1; }

    if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegIntAck), 2u)) {
        s.fault = XferStatus::kWriteRefused;
        return -1;
    }
    uint32_t sts = 0u;
    uint32_t i = 0u;
    for (; i < 100u; ++i) {
        sts = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwStatus));
        if (sts == 0xFFFFFFFFu) { s.fault = XferStatus::kIoError; return -1; }
        if ((sts & 1u) == 0u) break;
        s.hw->delayUs(s.hw->cookie, 10u);
    }
    if (i == 100u) { s.fault = XferStatus::kBusy; return -1; }

    const uint32_t hdrLen = (len > 0u) ? 4u : 3u;
    const uint32_t totalBytes = hdrLen + (isWrite ? static_cast<uint32_t>(len) : 0u);
    sw = (sw & ~0x1F0001u) | (totalBytes << 16);
    if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwControl), sw)) {
        s.fault = XferStatus::kWriteRefused;
        return -1;
    }

    uint8_t hdr[4];
    hdr[0] = static_cast<uint8_t>(action | ((address >> 16) & 0x0Fu));
    hdr[1] = static_cast<uint8_t>((address >> 8) & 0xFFu);
    hdr[2] = static_cast<uint8_t>(address & 0xFFu);
    hdr[3] = static_cast<uint8_t>(len > 0u ? (len - 1u) : 0u);
    for (i = 0u; i < hdrLen; ++i) {
        const uint32_t w = (static_cast<uint32_t>(hdr[i]) << 8) | (i == 0u ? 0x80000000u : 0u);
        if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwData), w)) {
            s.fault = XferStatus::kWriteRefused;
            return -1;
        }
    }
    if (isWrite) {
        for (i = 0u; i < len; ++i) {
            if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwData),
                              static_cast<uint32_t>(txData[i]) << 8)) {
                s.fault = XferStatus::kWriteRefused;
                return -1;
            }
        }
    }

    if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwControl), sw | 1u)) {
        s.fault = XferStatus::kWriteRefused;
        return -1;
    }
    for (i = 0u; i < 2000u; ++i) {
        sts = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwStatus));
        if (sts == 0xFFFFFFFFu) { s.fault = XferStatus::kIoError; return -1; }
        if ((sts & 1u) != 0u) break;
        s.hw->delayUs(s.hw->cookie, 10u);
    }
    if (i == 2000u) { s.fault = XferStatus::kTimeout; return -1; }
    if (sts & 0x200u) { s.fault = XferStatus::kDisconnected; return -1; }
    if (sts & 0xF0u) { s.fault = XferStatus::kTimeout; return -1; }

    const uint32_t replyCount = (sts >> 24) & 0x1Fu;
    if (replyCount == 0u || replyCount > 17u) { s.fault = XferStatus::kIoError; return -1; }

    if (!s.hw->wrSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwData), 0x80000001u)) {
        s.fault = XferStatus::kWriteRefused;
        return -1;
    }
    const uint32_t firstWord = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwData));
    if (firstWord == 0xFFFFFFFFu) { s.fault = XferStatus::kIoError; return -1; }
    const int code = static_cast<int>((firstWord >> 12) & 0x0Fu);
    if (code != kAuxReplyAck) {
        s.fault = (code == kAuxReplyDefer || code == kAuxReplyI2cDefer)
                      ? XferStatus::kTimeout
                      : XferStatus::kNack;
        return code;
    }

    const uint8_t payloadBytes = static_cast<uint8_t>(replyCount - 1u);
    if (isWrite) {
        if (payloadBytes >= 1u && outWriteAckBytes) {
            const uint32_t mWord = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwData));
            if (mWord == 0xFFFFFFFFu) { s.fault = XferStatus::kIoError; return -1; }
            const uint8_t m = static_cast<uint8_t>((mWord >> 8) & 0xFFu);
            // A status update carries no data; its count refers to the write it asks about.
            *outWriteAckBytes = (len == 0u || m <= len) ? m : len;
        }
    } else if (rxData) {
        const uint8_t toCopy = (payloadBytes <= rxCap) ? payloadBytes : rxCap;
        for (i = 0u; i < toCopy; ++i) {
            const uint32_t w = s.hw->rdSeg2(s.hw->cookie, aux_reg_off(s.inst, kAuxRegSwData));
            if (w == 0xFFFFFFFFu) { s.fault = XferStatus::kIoError; return -1; }
            rxData[i] = static_cast<uint8_t>((w >> 8) & 0xFFu);
        }
        if (outRxGot) *outRxGot = toCopy;
    }

    s.fault = XferStatus::kOk;
    return kAuxReplyAck;
}

// Sleep-based I2C_DEFER / AUX_DEFER backoff (1 ms sleeps, <= 40 ms cap, immediate preemption).
inline int aux_xfer_with_sleep_defer(AuxSession &s, uint8_t action, uint32_t address,
                                     const uint8_t *txData, uint8_t len,
                                     uint8_t *rxData, uint8_t rxCap, uint8_t *outRxGot,
                                     uint8_t *outWriteAckBytes) {
    const uint64_t deferStartUs = s.hw->nowUs(s.hw->cookie);
    const uint64_t deferBudgetUs = static_cast<uint64_t>(kAuxDeferMaxBudgetMs) * 1000ULL;
    const uint8_t writeLen = len;
    bool pollingWrite = false;
    for (uint32_t attempt = 0u; attempt <= kAuxDeferMaxBudgetMs; ++attempt) {
        if (!aux_time_ok(s)) return -1;
        const int rc = aux_xfer_once(s, action, address, txData, len, rxData, rxCap, outRxGot, outWriteAckBytes);
        // A count in the reply to a status update means the write is still short of its end.
        const bool stillWriting = pollingWrite && outWriteAckBytes && *outWriteAckBytes < writeLen;
        if (rc == kAuxReplyAck && !stillWriting) {
            if (pollingWrite && outWriteAckBytes) *outWriteAckBytes = writeLen;
            return kAuxReplyAck;
        }
        if (rc != kAuxReplyAck && rc != kAuxReplyDefer && rc != kAuxReplyI2cDefer) return rc;
        // The sink already holds the bytes and is putting them on its I2C bus. Sending them again
        // would write them twice, so ask how the write is going instead.
        if (rc == kAuxReplyI2cDefer && len > 0u &&
            (action == kAuxI2cWriteMot || action == kAuxI2cWriteStop)) {
            action |= kAuxI2cWriteStatusUpdate;
            txData = nullptr;
            len = 0u;
            pollingWrite = true;
        }
        const uint64_t elapsedUs = s.hw->nowUs(s.hw->cookie) - deferStartUs;
        if (elapsedUs >= deferBudgetUs || attempt == kAuxDeferMaxBudgetMs) {
            s.fault = XferStatus::kTimeout;
            return (rc == kAuxReplyAck) ? static_cast<int>(kAuxReplyI2cDefer) : rc;
        }
        if (s.hw->sleepMs) s.hw->sleepMs(s.hw->cookie, kAuxDeferSleepMs);
        else s.hw->delayUs(s.hw->cookie, kAuxDeferSleepMs * 1000u);
    }
    s.fault = XferStatus::kTimeout;
    return kAuxReplyI2cDefer;
}

inline XferStatus aux_write_i2c_chunks(AuxSession &s, uint8_t addr7,
                                       bool hasSubAddr, uint8_t subAddr,
                                       const uint8_t *buf, uint32_t len, bool sendStop,
                                       uint32_t *outSent) {
    uint8_t combined[kMaxI2cPayload + 1u];
    uint32_t total = 0u;
    if (hasSubAddr) combined[total++] = subAddr;
    for (uint32_t i = 0u; i < len; ++i) combined[total++] = buf[i];

    if (total == 0u) {
        const uint8_t cmd = sendStop ? kAuxI2cWriteStop : kAuxI2cWriteMot;
        const int rc = aux_xfer_with_sleep_defer(s, cmd, addr7, nullptr, 0u, nullptr, 0u, nullptr, nullptr);
        if (rc != kAuxReplyAck) return (s.fault != XferStatus::kOk) ? s.fault : XferStatus::kNack;
        if (outSent) *outSent = 0u;
        return XferStatus::kOk;
    }

    uint32_t pos = 0u;
    uint32_t zeroProgress = 0u;
    while (pos < total) {
        const uint32_t rem = total - pos;
        const uint8_t chunk = static_cast<uint8_t>((rem > kAuxMaxChunk) ? kAuxMaxChunk : rem);
        const bool isLast = (pos + chunk == total);
        const uint8_t cmd = (isLast && sendStop) ? kAuxI2cWriteStop : kAuxI2cWriteMot;
        uint8_t acked = chunk;
        const int rc = aux_xfer_with_sleep_defer(s, cmd, addr7, combined + pos, chunk,
                                                 nullptr, 0u, nullptr, &acked);
        if (rc != kAuxReplyAck) {
            return (s.fault != XferStatus::kOk) ? s.fault : XferStatus::kNack;
        }
        if (acked == 0u) {
            if (++zeroProgress >= 4u) return XferStatus::kIoError;
            if (s.hw->sleepMs) s.hw->sleepMs(s.hw->cookie, kAuxDeferSleepMs);
            continue;
        }
        zeroProgress = 0u;
        pos += acked;
    }
    if (outSent) *outSent = len;
    return XferStatus::kOk;
}

inline XferStatus aux_read_i2c_chunks(AuxSession &s, uint8_t addr7,
                                      uint8_t *buf, uint32_t len, uint32_t *outRead) {
    uint32_t pos = 0u;
    uint32_t emptyReads = 0u;
    while (pos < len) {
        const uint32_t rem = len - pos;
        const uint8_t chunk = static_cast<uint8_t>((rem > kAuxMaxChunk) ? kAuxMaxChunk : rem);
        uint8_t got = 0u;
        const int rc = aux_xfer_with_sleep_defer(s, kAuxI2cReadMot, addr7, nullptr, chunk,
                                                 buf + pos, chunk, &got, nullptr);
        if (rc != kAuxReplyAck) {
            return (s.fault != XferStatus::kOk) ? s.fault : XferStatus::kNack;
        }
        if (got == 0u) {
            if (++emptyReads >= 4u) return XferStatus::kIoError;
            if (s.hw->sleepMs) s.hw->sleepMs(s.hw->cookie, kAuxDeferSleepMs);
            continue;
        }
        emptyReads = 0u;
        pos += got;
    }
    if (outRead) *outRead = pos;
    return XferStatus::kOk;
}

inline void aux_send_i2c_read_stop(AuxSession &s, uint8_t addr7) {
    if (s.owned && !aux_preempted(s)) {
        (void)aux_xfer_with_sleep_defer(s, kAuxI2cReadStop, addr7, nullptr, 0u, nullptr, 0u, nullptr, nullptr);
    }
}

inline XferStatus aux_read_ddcci_reply(AuxSession &s, uint8_t addr7,
                                       uint8_t *buf, uint32_t cap, uint32_t *outRead) {
    if (cap < 2u) return XferStatus::kBadArg;
    uint32_t hdrRead = 0u;
    XferStatus st = aux_read_i2c_chunks(s, addr7, buf, 2u, &hdrRead);
    if (st != XferStatus::kOk || hdrRead < 2u) {
        aux_send_i2c_read_stop(s, addr7);
        return (st != XferStatus::kOk) ? st : XferStatus::kIoError;
    }
    uint32_t totalLen = 0u;
    if (!ddc_reply_total_len(buf[0], buf[1], &totalLen)) {
        aux_send_i2c_read_stop(s, addr7);
        return XferStatus::kBadChecksum;
    }
    const uint32_t wantTotal = (totalLen <= cap) ? totalLen : cap;
    uint32_t bodyRead = 0u;
    if (wantTotal > 2u) {
        st = aux_read_i2c_chunks(s, addr7, buf + 2u, wantTotal - 2u, &bodyRead);
    }
    aux_send_i2c_read_stop(s, addr7);
    if (st != XferStatus::kOk) return st;
    if (outRead) *outRead = 2u + bodyRead;
    return XferStatus::kOk;
}

}  // namespace detail

// Execute an I2C-over-AUX or DPCD native request on DP_AUX0..3.
// Releases HW arb and gDcnAuxLock[inst] across minReplyDelayMs, uses 1 ms sleep defer backoff,
// and aborts immediately when modeset/HPD preemption is signaled.
inline TransportResult dp_aux_execute(const DpAuxHw &hw, uint32_t auxInst, uint32_t hpdInst,
                                      bool mstActive, const TransportReq &req) {
    TransportResult res {};
    if (auxInst >= kMaxAuxInsts || hpdInst >= kMaxAuxInsts || !hw.rdSeg2 || !hw.wrSeg2 ||
        !hw.nowUs || !hw.delayUs) {
        res.status = XferStatus::kBadArg;
        return res;
    }
    const bool isNative = (req.sendType == kTxnDpNative || req.replyType == kTxnDpNative);
    if (mstActive && !isNative) {
        // Direct I2C-over-AUX talks to the MST branch, not downstream sinks; require SST.
        res.status = XferStatus::kUnsupported;
        return res;
    }
    if (req.sendType == kTxnNone && req.replyType == kTxnNone) {
        res.status = XferStatus::kOk;
        return res;
    }

    const bool useSub = (req.commFlags & kCommFlagUseSubAddress) != 0u;
    const bool hasSend = (req.sendType != kTxnNone);
    const bool hasReply = (req.replyType != kTxnNone);
    if (hasSend && req.sendBytes > kMaxI2cPayload) { res.status = XferStatus::kBadArg; return res; }
    if (hasSend && req.sendBytes > 0u && !req.sendBuf) { res.status = XferStatus::kBadArg; return res; }
    if (hasReply && (req.replyBytes == 0u || req.replyBytes > kMaxI2cPayload || !req.replyBuf)) {
        res.status = XferStatus::kBadArg;
        return res;
    }

    if (hw.isPreempted && hw.isPreempted(hw.cookie)) {
        res.status = XferStatus::kPreempted;
        return res;
    }

    // Native DPCD pass-through (<= 16 B chunks), gating userspace writes to link/power DPCD.
    if (isNative) {
        if (hasSend && req.fromUserspace && !dpcd_userspace_write_allowed(req.sendAddress, req.sendBytes)) {
            res.status = XferStatus::kDenied;
            return res;
        }
        if (hw.lock) hw.lock(hw.cookie);
        detail::AuxSession s { &hw, auxInst, hpdInst, false, false,
                               hw.nowUs(hw.cookie) + static_cast<uint64_t>(kTxHardDeadlineMs) * 1000ULL,
                               XferStatus::kOk };
        res.status = detail::aux_acquire(s);
        if (res.status == XferStatus::kOk) {
            if (hasSend) {
                uint32_t pos = 0u;
                while (pos < req.sendBytes) {
                    const uint8_t chunk = static_cast<uint8_t>((req.sendBytes - pos > kAuxMaxChunk)
                                                                   ? kAuxMaxChunk
                                                                   : (req.sendBytes - pos));
                    const int rc = detail::aux_xfer_with_sleep_defer(
                        s, kAuxNativeWrite, req.sendAddress + pos, req.sendBuf + pos, chunk,
                        nullptr, 0u, nullptr, nullptr);
                    if (rc != kAuxReplyAck) {
                        res.status = (s.fault != XferStatus::kOk) ? s.fault : XferStatus::kNack;
                        break;
                    }
                    pos += chunk;
                }
                if (res.status == XferStatus::kOk) res.sendBytesDone = pos;
            }
            if (res.status == XferStatus::kOk && hasReply) {
                uint32_t pos = 0u;
                while (pos < req.replyBytes) {
                    const uint8_t chunk = static_cast<uint8_t>((req.replyBytes - pos > kAuxMaxChunk)
                                                                   ? kAuxMaxChunk
                                                                   : (req.replyBytes - pos));
                    uint8_t got = 0u;
                    const int rc = detail::aux_xfer_with_sleep_defer(
                        s, kAuxNativeRead, req.replyAddress + pos, nullptr, chunk,
                        req.replyBuf + pos, chunk, &got, nullptr);
                    if (rc != kAuxReplyAck || got == 0u) {
                        res.status = (s.fault != XferStatus::kOk) ? s.fault : XferStatus::kNack;
                        break;
                    }
                    pos += got;
                }
                if (res.status == XferStatus::kOk) res.replyBytesDone = pos;
            }
        }
        detail::aux_release(s);
        if (hw.unlock) hw.unlock(hw.cookie);
        return res;
    }

    const uint8_t sendAddr7 = normalize_i2c_addr7(req.sendAddress);
    const uint8_t replyAddr7 = normalize_i2c_addr7(req.replyAddress);
    const bool isCombined =
        hasSend && hasReply &&
        (req.sendType == kTxnCombined || req.replyType == kTxnCombined) &&
        req.minReplyDelayMs == 0u;

    if (isCombined) {
        if (hw.lock) hw.lock(hw.cookie);
        detail::AuxSession s { &hw, auxInst, hpdInst, false, false,
                               hw.nowUs(hw.cookie) + static_cast<uint64_t>(kTxHardDeadlineMs) * 1000ULL,
                               XferStatus::kOk };
        res.status = detail::aux_acquire(s);
        if (res.status == XferStatus::kOk) {
            res.status = detail::aux_write_i2c_chunks(s, sendAddr7, useSub, req.sendSubAddress,
                                                      req.sendBuf, req.sendBytes, false, &res.sendBytesDone);
            if (res.status == XferStatus::kOk) {
                if (req.replyType == kTxnDdcCiReply) {
                    res.status = detail::aux_read_ddcci_reply(s, replyAddr7, req.replyBuf,
                                                              req.replyBytes, &res.replyBytesDone);
                } else {
                    res.status = detail::aux_read_i2c_chunks(s, replyAddr7, req.replyBuf,
                                                             req.replyBytes, &res.replyBytesDone);
                    detail::aux_send_i2c_read_stop(s, replyAddr7);
                }
            } else if (s.owned && !detail::aux_preempted(s)) {
                (void)detail::aux_xfer_with_sleep_defer(s, kAuxI2cWriteStop, sendAddr7, nullptr, 0u,
                                                        nullptr, 0u, nullptr, nullptr);
            }
        }
        detail::aux_release(s);
        if (hw.unlock) hw.unlock(hw.cookie);
        return res;
    }

    // Phase 1: write with MOT=0 STOP at final chunk, then release HW arb + lock.
    if (hasSend) {
        if (hw.lock) hw.lock(hw.cookie);
        detail::AuxSession s { &hw, auxInst, hpdInst, false, false,
                               hw.nowUs(hw.cookie) + static_cast<uint64_t>(kTxHardDeadlineMs) * 1000ULL,
                               XferStatus::kOk };
        res.status = detail::aux_acquire(s);
        if (res.status == XferStatus::kOk) {
            res.status = detail::aux_write_i2c_chunks(s, sendAddr7, useSub, req.sendSubAddress,
                                                      req.sendBuf, req.sendBytes, true, &res.sendBytesDone);
        }
        detail::aux_release(s);
        if (hw.unlock) hw.unlock(hw.cookie);
        if (res.status != XferStatus::kOk) return res;
    }

    // Inter-transaction delay with BOTH HW arb and gDcnAuxLock[inst] released.
    if (hasSend && hasReply) {
        const uint32_t delayMs = clamp_reply_delay_ms(req.minReplyDelayMs);
        if (delayMs > 0u) {
            if (hw.sleepMs) hw.sleepMs(hw.cookie, delayMs);
            else hw.delayUs(hw.cookie, delayMs * 1000u);
        }
        if (hw.isPreempted && hw.isPreempted(hw.cookie)) {
            res.status = XferStatus::kPreempted;
            return res;
        }
    }

    // Phase 2: read (DDC/CI exact embedded-length or simple multi-chunk) + MOT=0 STOP.
    if (hasReply) {
        if (hw.lock) hw.lock(hw.cookie);
        detail::AuxSession s { &hw, auxInst, hpdInst, false, false,
                               hw.nowUs(hw.cookie) + static_cast<uint64_t>(kTxHardDeadlineMs) * 1000ULL,
                               XferStatus::kOk };
        res.status = detail::aux_acquire(s);
        if (res.status == XferStatus::kOk) {
            if (!hasSend && useSub) {
                uint32_t subDone = 0u;
                res.status = detail::aux_write_i2c_chunks(s, replyAddr7, true, req.replySubAddress,
                                                          nullptr, 0u, false, &subDone);
            }
            if (res.status == XferStatus::kOk) {
                if (req.replyType == kTxnDdcCiReply) {
                    res.status = detail::aux_read_ddcci_reply(s, replyAddr7, req.replyBuf,
                                                              req.replyBytes, &res.replyBytesDone);
                } else {
                    res.status = detail::aux_read_i2c_chunks(s, replyAddr7, req.replyBuf,
                                                             req.replyBytes, &res.replyBytesDone);
                    detail::aux_send_i2c_read_stop(s, replyAddr7);
                }
            }
        }
        detail::aux_release(s);
        if (hw.unlock) hw.unlock(hw.cookie);
        if (res.status != XferStatus::kOk) return res;
    }

    res.status = XferStatus::kOk;
    return res;
}

// ---- Multi-Head Secondary DDC Routing & Topology Rebind Helpers --------------------------------

inline uint32_t edid_fingerprint(const uint8_t *edid, size_t len) {
    if (!edid || len == 0u) return 0u;
    uint32_t h = 2166136261u;
    for (size_t i = 0u; i < len; ++i) {
        h = (h ^ static_cast<uint32_t>(edid[i])) * 16777619u;
    }
    return (h == 0u) ? 1u : h;
}

struct SecondaryDdcBusKey {
    bool isDp = false;
    uint8_t ddcLine = 0u;
    uint8_t auxInst = 0u;
    uint8_t hpdInst = 0u;
    uint32_t edidFingerprint = 0u;
};

enum class SecondaryDdcOnlineAction : uint8_t {
    kNone = 0u,
    kAttach,            // First attach on this framebuffer
    kReattach,          // Transport changed (HDMI <-> DP): recreate GarnetI2CInterface bus type
    kResetAndReconnect, // Same transport, but bus line/HPD or physical monitor EDID changed
    kHpdReconnect,      // Same monitor/bus coming back online after disconnect/wake
};

// Decide how a secondary display slot updates GarnetDisplayDdc when coming online.
constexpr SecondaryDdcOnlineAction decide_secondary_ddc_online_action(
    uint32_t headIndex,
    bool hasFb,
    bool ddcAttached,
    const SecondaryDdcBusKey &prev,
    const SecondaryDdcBusKey &next) {
    if (headIndex == 0u || headIndex >= kMaxHeads || !hasFb) {
        return SecondaryDdcOnlineAction::kNone;
    }
    if (!ddcAttached) {
        return SecondaryDdcOnlineAction::kAttach;
    }
    if (prev.isDp != next.isDp) {
        return SecondaryDdcOnlineAction::kReattach;
    }
    const bool busChanged = prev.ddcLine != next.ddcLine ||
                            prev.auxInst != next.auxInst ||
                            prev.hpdInst != next.hpdInst;
    const bool edidChanged = prev.edidFingerprint != 0u &&
                             next.edidFingerprint != 0u &&
                             prev.edidFingerprint != next.edidFingerprint;
    if (busChanged || edidChanged) {
        return SecondaryDdcOnlineAction::kResetAndReconnect;
    }
    return SecondaryDdcOnlineAction::kHpdReconnect;
}

}  // namespace rdna4ddc

#endif  // RDNA4_DCN41_DDC_CI_PURE_H
