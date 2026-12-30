// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Dual anti-brick rollback state machine for SMU OverDrive V2.
// Persists a run=1 marker across boots, trips on 2 consecutive unclean boots or
// any GPU reset, and honors the garnet-od=0 boot-arg kill-switch.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../GarnetUserClientABI.h"

namespace garnet_od_rb {

constexpr const char *kOdNvramKey = "garnet-od-state";
constexpr uint32_t kUncleanBootTripThreshold = 2u;

// Persisted NVRAM payload encoded as compact ASCII "r=<0|1>;u=<0..9>;t=<0|1>;c=<0..3>".
struct PersistedMarker {
    bool     runMarker        = false;
    uint32_t uncleanBootCount = 0u;
    bool     tripped          = false;
    uint32_t reason           = RDNA4_OD_ROLLBACK_REASON_NONE;

    constexpr bool operator==(const PersistedMarker &o) const {
        return runMarker == o.runMarker &&
               uncleanBootCount == o.uncleanBootCount &&
               tripped == o.tripped &&
               reason == o.reason;
    }
    constexpr bool operator!=(const PersistedMarker &o) const {
        return !(*this == o);
    }
};

constexpr size_t format_marker(const PersistedMarker &m, char *out, size_t cap) {
    if (!out || cap < 16u) return 0u;
    const uint32_t u = (m.uncleanBootCount > 9u) ? 9u : m.uncleanBootCount;
    const uint32_t r = (m.reason <= RDNA4_OD_ROLLBACK_REASON_KILL_SWITCH) ? m.reason : 0u;
    out[0]  = 'r';
    out[1]  = '=';
    out[2]  = m.runMarker ? '1' : '0';
    out[3]  = ';';
    out[4]  = 'u';
    out[5]  = '=';
    out[6]  = static_cast<char>('0' + u);
    out[7]  = ';';
    out[8]  = 't';
    out[9]  = '=';
    out[10] = m.tripped ? '1' : '0';
    out[11] = ';';
    out[12] = 'c';
    out[13] = '=';
    out[14] = static_cast<char>('0' + r);
    out[15] = '\0';
    return 15u;
}

constexpr bool parse_marker(const uint8_t *buf, size_t len, PersistedMarker *out) {
    if (!out) return false;
    *out = PersistedMarker {};
    if (!buf || len < 15u) return false;
    if (buf[0] != 'r' || buf[1] != '=' || buf[3] != ';' ||
        buf[4] != 'u' || buf[5] != '=' || buf[7] != ';' ||
        buf[8] != 't' || buf[9] != '=' || buf[11] != ';' ||
        buf[12] != 'c' || buf[13] != '=') {
        return false;
    }
    if ((buf[2] != '0' && buf[2] != '1') ||
        (buf[6] < '0' || buf[6] > '9') ||
        (buf[10] != '0' && buf[10] != '1') ||
        (buf[14] < '0' || buf[14] > '3')) {
        return false;
    }
    out->runMarker        = (buf[2] == '1');
    out->uncleanBootCount = static_cast<uint32_t>(buf[6] - '0');
    out->tripped          = (buf[10] == '1');
    out->reason           = static_cast<uint32_t>(buf[14] - '0');
    return true;
}

constexpr bool od_v2_boot_enabled(bool argPresent, uint32_t argVal) {
    return !argPresent || argVal != 0u;
}

struct RollbackState {
    bool            killSwitch       = false;
    uint32_t        state            = RDNA4_OD_ROLLBACK_NONE;
    uint32_t        reason           = RDNA4_OD_ROLLBACK_REASON_NONE;
    uint32_t        uncleanBootCount = 0u;
    PersistedMarker persisted        {};

    constexpr PersistedMarker desired_marker() const {
        PersistedMarker m {};
        m.runMarker        = (state == RDNA4_OD_ROLLBACK_ARMED);
        m.uncleanBootCount = uncleanBootCount;
        m.tripped          = (state == RDNA4_OD_ROLLBACK_TRIPPED);
        m.reason           = (state == RDNA4_OD_ROLLBACK_TRIPPED)
                                 ? reason
                                 : RDNA4_OD_ROLLBACK_REASON_NONE;
        return m;
    }

    // Call once during driver start with the marker read from NVRAM (or default if absent).
    constexpr void on_boot(bool killSwitchActive, const PersistedMarker &disk,
                           bool *needNvramWrite) {
        killSwitch = killSwitchActive;
        persisted  = disk;
        if (killSwitchActive) {
            state            = RDNA4_OD_ROLLBACK_DISABLED;
            reason           = RDNA4_OD_ROLLBACK_REASON_KILL_SWITCH;
            uncleanBootCount = disk.uncleanBootCount;
            if (needNvramWrite) *needNvramWrite = false;
            return;
        }
        if (disk.tripped) {
            state            = RDNA4_OD_ROLLBACK_TRIPPED;
            reason           = (disk.reason != RDNA4_OD_ROLLBACK_REASON_NONE)
                                   ? disk.reason
                                   : RDNA4_OD_ROLLBACK_REASON_UNCLEAN_BOOTS;
            uncleanBootCount = disk.uncleanBootCount;
            if (needNvramWrite) *needNvramWrite = disk.runMarker;
            return;
        }
        if (disk.runMarker) {
            uncleanBootCount = (disk.uncleanBootCount < 9u) ? (disk.uncleanBootCount + 1u) : 9u;
            if (uncleanBootCount >= kUncleanBootTripThreshold) {
                state  = RDNA4_OD_ROLLBACK_TRIPPED;
                reason = RDNA4_OD_ROLLBACK_REASON_UNCLEAN_BOOTS;
            } else {
                state  = RDNA4_OD_ROLLBACK_NONE;
                reason = RDNA4_OD_ROLLBACK_REASON_NONE;
            }
            if (needNvramWrite) *needNvramWrite = true;
            return;
        }
        // Previous boot shut down cleanly (run=0): clear any prior single-unclean count.
        uncleanBootCount = 0u;
        state            = RDNA4_OD_ROLLBACK_NONE;
        reason           = RDNA4_OD_ROLLBACK_REASON_NONE;
        if (needNvramWrite) *needNvramWrite = (desired_marker() != persisted);
    }

    constexpr bool can_apply(bool isPersistedReplay, bool isAckRollback,
                             bool isResetToStock) const {
        if (killSwitch) return false;
        if (isResetToStock) return true;
        if (state == RDNA4_OD_ROLLBACK_TRIPPED && isPersistedReplay && !isAckRollback) {
            return false;
        }
        return true;
    }

    constexpr void on_apply(bool nonStockV2Active, bool isAckRollback,
                            bool *needNvramWrite) {
        if (killSwitch) {
            if (needNvramWrite) *needNvramWrite = false;
            return;
        }
        if (state == RDNA4_OD_ROLLBACK_TRIPPED && (isAckRollback || nonStockV2Active || !nonStockV2Active)) {
            if (isAckRollback || nonStockV2Active) {
                uncleanBootCount = 0u;
                reason           = RDNA4_OD_ROLLBACK_REASON_NONE;
            }
        }
        if (nonStockV2Active) {
            state  = RDNA4_OD_ROLLBACK_ARMED;
            reason = RDNA4_OD_ROLLBACK_REASON_NONE;
        } else if (state != RDNA4_OD_ROLLBACK_TRIPPED || isAckRollback) {
            state  = RDNA4_OD_ROLLBACK_NONE;
            reason = RDNA4_OD_ROLLBACK_REASON_NONE;
            if (isAckRollback) uncleanBootCount = 0u;
        }
        const PersistedMarker next = desired_marker();
        if (needNvramWrite) *needNvramWrite = (next != persisted);
    }

    // Triggered from a deferred thread_call on any GPU ring or full reset.
    constexpr bool on_gpu_reset(bool *needNvramWrite) {
        if (killSwitch) {
            if (needNvramWrite) *needNvramWrite = false;
            return false;
        }
        const bool wasArmed = (state == RDNA4_OD_ROLLBACK_ARMED);
        if (!wasArmed) {
            if (needNvramWrite) *needNvramWrite = false;
            return false;
        }
        state  = RDNA4_OD_ROLLBACK_TRIPPED;
        reason = RDNA4_OD_ROLLBACK_REASON_GPU_RESET;
        const PersistedMarker next = desired_marker();
        if (needNvramWrite) *needNvramWrite = (next != persisted);
        return true;
    }

    constexpr void on_clean_shutdown(bool *needNvramWrite) {
        if (killSwitch) {
            if (needNvramWrite) *needNvramWrite = false;
            return;
        }
        if (state == RDNA4_OD_ROLLBACK_ARMED) {
            state            = RDNA4_OD_ROLLBACK_NONE;
            reason           = RDNA4_OD_ROLLBACK_REASON_NONE;
            uncleanBootCount = 0u;
        }
        const PersistedMarker next = desired_marker();
        if (needNvramWrite) *needNvramWrite = (next != persisted);
    }

    constexpr void note_nvram_committed(const PersistedMarker &m) {
        persisted = m;
    }
};

} // namespace garnet_od_rb
