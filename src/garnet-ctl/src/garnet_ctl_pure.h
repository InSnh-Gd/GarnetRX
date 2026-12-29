// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure XPC message validation, root-owned allowlist parsing, and rate-limiting
// shared by the SMAppService privileged helper daemon and Linux unit tests.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../include/GarnetControlABI.h"
#include "../../garnet/src/GarnetUserClientABI.h"

namespace garnet_ctl {

constexpr const char *kAllowlistPath = "/Library/Application Support/Garnet/ctl-allowlist.txt";
constexpr const char *kBuiltInAppId  = "org.garnet.app";
constexpr const char *kBuiltInCliId  = "org.garnet.cli";

enum class XpcOp : uint32_t {
    OdV2Set         = 1u,
    FanSet          = 2u,
    HdrRefWhiteSet  = 3u,
    ApplyProfile    = 4u,
    AllowlistList   = 5u,
    AllowlistUpdate = 6u,
};

constexpr bool xpc_op_valid(uint32_t raw) {
    return raw >= static_cast<uint32_t>(XpcOp::OdV2Set) &&
           raw <= static_cast<uint32_t>(XpcOp::AllowlistUpdate);
}

// Allowlist file must be a regular file (never a symlink), owned by root (uid 0),
// and not group-writable or world-writable (mode & 0022 == 0).
constexpr bool allowlist_file_mode_safe(bool isRegularFile, bool isSymlink,
                                        uint32_t ownerUid, uint32_t fileMode) {
    if (!isRegularFile || isSymlink) return false;
    if (ownerUid != 0u) return false;
    if ((fileMode & 0022u) != 0u) return false;
    return true;
}

struct AllowlistEntry {
    char signingId[128];
    char teamId[32];
};

// Parses one line of the allowlist: "<signing_id>" or "<signing_id> <team_id>".
// Blank lines and '#' comments return false. Rejects whitespace/control chars in tokens.
inline bool parse_allowlist_line(const char *line, size_t len, AllowlistEntry *out) {
    if (!line || !out) return false;
    memset(out, 0, sizeof(*out));

    size_t i = 0u;
    while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r' || line[i] == '\n')) ++i;
    if (i >= len || line[i] == '#') return false;

    size_t idLen = 0u;
    while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') {
        const unsigned char c = static_cast<unsigned char>(line[i]);
        if (c < 0x21u || c > 0x7Eu || c == '/' || c == '\\') return false;
        if (idLen + 1u >= sizeof(out->signingId)) return false;
        out->signingId[idLen++] = line[i++];
    }
    if (idLen == 0u) return false;
    out->signingId[idLen] = '\0';

    while (i < len && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i < len && line[i] != '#' && line[i] != '\r' && line[i] != '\n') {
        size_t teamLen = 0u;
        while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\r' && line[i] != '\n') {
            const unsigned char c = static_cast<unsigned char>(line[i]);
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
            if (teamLen + 1u >= sizeof(out->teamId)) return false;
            out->teamId[teamLen++] = line[i++];
        }
        out->teamId[teamLen] = '\0';
    }
    return true;
}

inline bool peer_authorized(const char *signingId, const char *teamId,
                            bool codeSignatureValid,
                            const AllowlistEntry *entries, size_t entryCount) {
    if (!codeSignatureValid || !signingId || signingId[0] == '\0') return false;
    if (strcmp(signingId, kBuiltInAppId) == 0 || strcmp(signingId, kBuiltInCliId) == 0) {
        return true;
    }
    if (!entries || entryCount == 0u) return false;
    for (size_t i = 0u; i < entryCount; ++i) {
        if (strcmp(entries[i].signingId, signingId) != 0) continue;
        if (entries[i].teamId[0] == '\0') return true;
        if (teamId && strcmp(entries[i].teamId, teamId) == 0) return true;
    }
    return false;
}

// Converts a C ABI OD V2 request into the kernel 96-byte RDNA4OdRequestV2 wire struct,
// enforcing structural bounds and undervolt-only limits before forwarding to the kernel.
inline garnet_ctl_status_t encode_od_v2_wire(const garnet_ctl_od_v2_request_t *in,
                                             RDNA4OdRequestV2 *out) {
    if (!in || !out) return GARNET_CTL_ERR_INVALID_ARG;
    if (in->struct_size < sizeof(garnet_ctl_od_v2_request_t)) {
        return GARNET_CTL_ERR_ABI_MISMATCH;
    }
    if (in->op > RDNA4_OD_OP_SET_V2) return GARNET_CTL_ERR_INVALID_ARG;
    if ((in->v1_flags & ~RDNA4_OD_FLAG_VALID_MASK) != 0u) return GARNET_CTL_ERR_INVALID_ARG;
    if ((in->v2_flags & ~RDNA4_OD_V2_FLAG_VALID_MASK) != 0u) return GARNET_CTL_ERR_INVALID_ARG;

    if ((in->v2_flags & RDNA4_OD_V2_FLAG_HAS_VF_OFFSET) != 0u) {
        for (uint32_t i = 0u; i < RDNA4_OD_VF_ZONES; ++i) {
            if (in->vf_offset_mv[i] > 0 || in->vf_offset_mv[i] < RDNA4_OD_VF_FLOOR_MV) {
                return GARNET_CTL_ERR_INVALID_ARG;
            }
        }
    }
    if ((in->v2_flags & RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST) != 0u && in->busy_boost > 1u) {
        return GARNET_CTL_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));
    out->base.version = RDNA4_OD_V2_ABI_VERSION;
    out->base.op      = in->op;
    out->base.flags   = in->v1_flags;
    if ((in->v1_flags & RDNA4_OD_FLAG_HAS_FAN_CURVE) != 0u) {
        out->base.point_count = RDNA4_OD_FAN_POINTS;
        for (uint32_t i = 0u; i < RDNA4_OD_FAN_POINTS; ++i) {
            out->base.curve_temp_c[i]  = in->curve_temp_c[i];
            out->base.curve_pwm_pct[i] = in->curve_pwm_pct[i];
        }
    }
    out->base.zero_rpm_enable       = in->zero_rpm_enable;
    out->base.zero_rpm_stop_temp_c  = in->zero_rpm_stop_temp_c;
    out->base.zero_rpm_hysteresis_c = in->zero_rpm_hysteresis_c;
    out->base.ppt_offset_pct        = in->ppt_offset_pct;

    out->v2_flags           = in->v2_flags;
    for (uint32_t i = 0u; i < RDNA4_OD_VF_ZONES; ++i) {
        out->vf_offset_mv[i] = in->vf_offset_mv[i];
    }
    out->gfxclk_foffset_mhz = in->gfxclk_foffset_mhz;
    out->soft_min_mhz       = in->soft_min_mhz;
    out->soft_max_mhz       = in->soft_max_mhz;
    out->busy_boost         = in->busy_boost;
    return GARNET_CTL_OK;
}

inline garnet_ctl_status_t decode_od_v2_wire(const RDNA4OdStateV2 *in,
                                             garnet_ctl_od_v2_state_t *out) {
    if (!in || !out) return GARNET_CTL_ERR_INVALID_ARG;
    if (out->struct_size < sizeof(garnet_ctl_od_v2_state_t)) {
        return GARNET_CTL_ERR_ABI_MISMATCH;
    }
    const uint32_t sz = out->struct_size;
    memset(out, 0, sz);
    out->struct_size            = sz;
    out->caps_mask              = in->base.caps_mask;
    out->v2_flags_active        = in->v2_flags_active;
    out->fan_mode               = in->base.fan_mode;
    out->fan_rpm                = in->base.fan_rpm;
    out->fan_pwm_pct            = in->base.fan_pwm_pct;
    out->ppt_offset_pct         = in->base.ppt_offset_pct;
    out->ppt_min_pct            = in->base.ppt_min_pct;
    out->ppt_max_pct            = in->base.ppt_max_pct;
    for (uint32_t i = 0u; i < GARNET_CTL_VF_ZONES; ++i) {
        out->vf_offset_mv[i] = in->vf_offset_mv[i];
    }
    out->vf_offset_min_mv       = in->vf_offset_min_mv;
    out->vf_offset_max_mv       = in->vf_offset_max_mv;
    out->gfxclk_foffset_mhz     = in->gfxclk_foffset_mhz;
    out->gfxclk_foffset_min_mhz = in->gfxclk_foffset_min_mhz;
    out->gfxclk_foffset_max_mhz = in->gfxclk_foffset_max_mhz;
    out->soft_min_mhz           = in->soft_min_mhz;
    out->soft_max_mhz           = in->soft_max_mhz;
    out->dpm_min_mhz            = in->dpm_min_mhz;
    out->dpm_max_mhz            = in->dpm_max_mhz;
    out->busy_boost_enabled     = in->busy_boost_enabled;
    out->busy_boost_active      = in->busy_boost_active;
    out->zero_rpm_enable        = in->base.zero_rpm_enable;
    out->zero_rpm_stop_temp_c   = in->base.zero_rpm_stop_temp_c;
    out->rollback_state         = in->rollback_state;
    out->rollback_reason        = in->rollback_reason;
    out->unclean_boot_count     = in->unclean_boot_count;
    out->kill_switch            = in->kill_switch;
    return GARNET_CTL_OK;
}

inline bool validate_profile_name(const char *name) {
    if (!name || name[0] == '\0') return false;
    size_t n = 0u;
    for (; name[n] != '\0'; ++n) {
        if (n >= 64u) return false;
        const unsigned char c = static_cast<unsigned char>(name[n]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    return n > 0u;
}

// Token-bucket rate limiter (default 20 writes/sec, burst 30) to guard SMU RPCs.
struct RateLimiter {
    static constexpr uint32_t kBurst        = 30u;
    static constexpr uint64_t kRefillUnitNs = 50ULL * 1000ULL * 1000ULL; // 50 ms per token (20/s)

    uint32_t tokens       = kBurst;
    uint64_t lastRefillNs = 0ull;

    constexpr bool allow(uint64_t nowNs) {
        if (lastRefillNs == 0ull || nowNs < lastRefillNs) {
            lastRefillNs = nowNs;
        } else {
            const uint64_t delta = nowNs - lastRefillNs;
            const uint64_t add   = delta / kRefillUnitNs;
            if (add > 0ull) {
                const uint64_t next = static_cast<uint64_t>(tokens) + add;
                tokens = (next > kBurst) ? kBurst : static_cast<uint32_t>(next);
                lastRefillNs += add * kRefillUnitNs;
            }
        }
        if (tokens == 0u) return false;
        --tokens;
        return true;
    }
};

} // namespace garnet_ctl
