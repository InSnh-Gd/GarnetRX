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

constexpr const char *kAllowlistPath   = "/Library/Application Support/Garnet/ctl-allowlist.txt";
constexpr const char *kSmuProfilesPath = "/Library/Application Support/Garnet/smu-profiles.conf";
constexpr const char *kBuiltInAppId    = "org.garnet.app";
constexpr const char *kBuiltInCliId    = "org.garnet.cli";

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

// Allowlist and profile files must be regular files (never symlinks), owned by root (uid 0),
// and not group-writable or world-writable (mode & 0022 == 0).
constexpr bool allowlist_file_mode_safe(bool isRegularFile, bool isSymlink,
                                        uint32_t ownerUid, uint32_t fileMode) {
    if (!isRegularFile || isSymlink) return false;
    if (ownerUid != 0u) return false;
    if ((fileMode & 0022u) != 0u) return false;
    return true;
}

// Prevents local ad-hoc `codesign -s - -i org.garnet.app` spoofing against the root XPC helper:
// - If the daemon itself carries a CA root certificate, built-in peers must not be ad-hoc signed
//   and must chain to the exact same root certificate DER bytes.
// - If the daemon is ad-hoc signed (local dev build), built-in peers must reside in a root-trusted
//   install location (/Applications/Garnet.app/ or /Library/Application Support/Garnet/native/).
inline bool builtin_peer_trust_matches(bool daemonHasRootCert,
                                       const uint8_t *daemonRootDer, size_t daemonRootLen,
                                       bool peerIsAdhoc,
                                       const uint8_t *peerRootDer, size_t peerRootLen,
                                       bool peerInTrustedInstallPath) {
    if (daemonHasRootCert) {
        if (peerIsAdhoc || !daemonRootDer || !peerRootDer) return false;
        if (daemonRootLen == 0u || daemonRootLen != peerRootLen) return false;
        return memcmp(daemonRootDer, peerRootDer, daemonRootLen) == 0;
    }
    return peerInTrustedInstallPath;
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

inline bool is_builtin_signing_id(const char *signingId) {
    if (!signingId || signingId[0] == '\0') return false;
    return strcmp(signingId, kBuiltInAppId) == 0 || strcmp(signingId, kBuiltInCliId) == 0;
}

inline bool peer_authorized(const char *signingId, const char *teamId,
                            bool codeSignatureValid,
                            const AllowlistEntry *entries, size_t entryCount,
                            bool builtinTrustVerified = true) {
    if (!codeSignatureValid || !signingId || signingId[0] == '\0') return false;
    if (is_builtin_signing_id(signingId)) {
        return builtinTrustVerified;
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
    out->caps_mask              = in->base.caps_mask | in->v2_caps;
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

static_assert(sizeof(garnet_ctl_od_v2_request_t) == 52u, "garnet_ctl_od_v2_request_t wire size");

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

namespace detail {

inline void trim_span(const char *buf, size_t *start, size_t *end) {
    while (*start < *end && (buf[*start] == ' ' || buf[*start] == '\t' || buf[*start] == '\r')) {
        ++(*start);
    }
    while (*end > *start && (buf[*end - 1u] == ' ' || buf[*end - 1u] == '\t' || buf[*end - 1u] == '\r')) {
        --(*end);
    }
}

inline bool span_equals(const char *buf, size_t s, size_t e, const char *lit) {
    const size_t n = strlen(lit);
    return (e - s == n) && (memcmp(buf + s, lit, n) == 0);
}

inline bool parse_int32_span(const char *buf, size_t s, size_t e,
                             int32_t minVal, int32_t maxVal, int32_t *out) {
    trim_span(buf, &s, &e);
    if (s >= e || !out) return false;
    bool neg = false;
    if (buf[s] == '-' || buf[s] == '+') {
        neg = (buf[s] == '-');
        ++s;
    }
    if (s >= e) return false;
    int64_t acc = 0;
    for (size_t i = s; i < e; ++i) {
        if (buf[i] < '0' || buf[i] > '9') return false;
        acc = acc * 10 + (buf[i] - '0');
        if (acc > 1000000) return false;
    }
    const int64_t v = neg ? -acc : acc;
    if (v < minVal || v > maxVal) return false;
    *out = static_cast<int32_t>(v);
    return true;
}

inline bool parse_vf_zones_span(const char *buf, size_t s, size_t e, int16_t outZones[GARNET_CTL_VF_ZONES]) {
    trim_span(buf, &s, &e);
    if (s >= e) return false;
    bool hasComma = false;
    for (size_t i = s; i < e; ++i) {
        if (buf[i] == ',') { hasComma = true; break; }
    }
    if (!hasComma) {
        int32_t uniform = 0;
        if (!parse_int32_span(buf, s, e, RDNA4_OD_VF_FLOOR_MV, 0, &uniform)) return false;
        for (uint32_t z = 0u; z < GARNET_CTL_VF_ZONES; ++z) outZones[z] = static_cast<int16_t>(uniform);
        return true;
    }
    size_t cur = s;
    for (uint32_t z = 0u; z < GARNET_CTL_VF_ZONES; ++z) {
        size_t next = cur;
        while (next < e && buf[next] != ',') ++next;
        if (z + 1u < GARNET_CTL_VF_ZONES && next >= e) return false;
        if (z + 1u == GARNET_CTL_VF_ZONES && next != e) return false;
        int32_t val = 0;
        if (!parse_int32_span(buf, cur, next, RDNA4_OD_VF_FLOOR_MV, 0, &val)) return false;
        outZones[z] = static_cast<int16_t>(val);
        cur = next + 1u;
    }
    return true;
}

inline bool parse_fan_curve_span(const char *buf, size_t s, size_t e,
                                 uint8_t outTemp[GARNET_CTL_FAN_PTS],
                                 uint8_t outPwm[GARNET_CTL_FAN_PTS]) {
    trim_span(buf, &s, &e);
    size_t cur = s;
    for (uint32_t p = 0u; p < GARNET_CTL_FAN_PTS; ++p) {
        size_t comma = cur;
        while (comma < e && buf[comma] != ',') ++comma;
        if (p + 1u < GARNET_CTL_FAN_PTS && comma >= e) return false;
        if (p + 1u == GARNET_CTL_FAN_PTS && comma != e) return false;
        size_t colon = cur;
        while (colon < comma && buf[colon] != ':') ++colon;
        if (colon >= comma) return false;
        int32_t t = 0;
        int32_t pwm = 0;
        if (!parse_int32_span(buf, cur, colon, 20, 110, &t)) return false;
        if (!parse_int32_span(buf, colon + 1u, comma, 0, 100, &pwm)) return false;
        if (p > 0u && (t <= outTemp[p - 1u] || pwm < outPwm[p - 1u])) return false;
        outTemp[p] = static_cast<uint8_t>(t);
        outPwm[p]  = static_cast<uint8_t>(pwm);
        cur = comma + 1u;
    }
    return true;
}

} // namespace detail

// Resolves a named SMU profile from root-owned smu-profiles.conf (if defined there) or
// hardware-generic built-in presets, then validates through encode_od_v2_wire.
inline garnet_ctl_status_t resolve_named_smu_profile(const char *name,
                                                     const char *confText, size_t confLen,
                                                     RDNA4OdRequestV2 *out) {
    if (!validate_profile_name(name) || !out) return GARNET_CTL_ERR_INVALID_ARG;

    garnet_ctl_od_v2_request_t req {};
    req.struct_size = sizeof(req);
    req.op = RDNA4_OD_OP_SET_V2;

    if (confText && confLen > 0u) {
        bool inTarget = false;
        bool foundSection = false;
        bool hasAnyField = false;
        bool resetMode = false;
        size_t pos = 0u;
        while (pos < confLen) {
            size_t lineStart = pos;
            while (pos < confLen && confText[pos] != '\n') ++pos;
            size_t lineEnd = pos;
            if (pos < confLen && confText[pos] == '\n') ++pos;

            for (size_t k = lineStart; k < lineEnd; ++k) {
                if (confText[k] == '#' || confText[k] == ';') {
                    lineEnd = k;
                    break;
                }
            }
            detail::trim_span(confText, &lineStart, &lineEnd);
            if (lineStart >= lineEnd) continue;

            if (confText[lineStart] == '[') {
                if (confText[lineEnd - 1u] != ']') return GARNET_CTL_ERR_INVALID_ARG;
                size_t secS = lineStart + 1u;
                size_t secE = lineEnd - 1u;
                detail::trim_span(confText, &secS, &secE);
                char secName[65] {};
                if (secE <= secS || (secE - secS) >= sizeof(secName)) return GARNET_CTL_ERR_INVALID_ARG;
                memcpy(secName, confText + secS, secE - secS);
                if (!validate_profile_name(secName)) return GARNET_CTL_ERR_INVALID_ARG;
                inTarget = (strcmp(secName, name) == 0);
                if (inTarget) {
                    if (foundSection) return GARNET_CTL_ERR_INVALID_ARG;
                    foundSection = true;
                }
                continue;
            }
            if (!inTarget) continue;

            size_t eq = lineStart;
            while (eq < lineEnd && confText[eq] != '=') ++eq;
            if (eq >= lineEnd) return GARNET_CTL_ERR_INVALID_ARG;
            size_t keyS = lineStart, keyE = eq;
            size_t valS = eq + 1u, valE = lineEnd;
            detail::trim_span(confText, &keyS, &keyE);
            detail::trim_span(confText, &valS, &valE);
            if (keyS >= keyE || valS >= valE) return GARNET_CTL_ERR_INVALID_ARG;

            int32_t v = 0;
            if (detail::span_equals(confText, keyS, keyE, "mode")) {
                if (!detail::span_equals(confText, valS, valE, "reset")) return GARNET_CTL_ERR_INVALID_ARG;
                resetMode = true;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "ppt_offset_pct")) {
                if (!detail::parse_int32_span(confText, valS, valE, -100, 100, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.ppt_offset_pct = static_cast<int16_t>(v);
                req.v1_flags |= RDNA4_OD_FLAG_HAS_PPT;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "vf_offset_mv")) {
                if (!detail::parse_vf_zones_span(confText, valS, valE, req.vf_offset_mv)) return GARNET_CTL_ERR_INVALID_ARG;
                req.v2_flags |= RDNA4_OD_V2_FLAG_HAS_VF_OFFSET;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "gfxclk_offset_mhz")) {
                if (!detail::parse_int32_span(confText, valS, valE, -1000, 1000, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.gfxclk_foffset_mhz = static_cast<int16_t>(v);
                req.v2_flags |= RDNA4_OD_V2_FLAG_HAS_GFXCLK_OFFSET;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "soft_min_mhz")) {
                if (!detail::parse_int32_span(confText, valS, valE, 0, 5000, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.soft_min_mhz = static_cast<uint16_t>(v);
                req.v2_flags |= RDNA4_OD_V2_FLAG_HAS_SOFT_GFXCLK;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "soft_max_mhz")) {
                if (!detail::parse_int32_span(confText, valS, valE, 0, 5000, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.soft_max_mhz = static_cast<uint16_t>(v);
                req.v2_flags |= RDNA4_OD_V2_FLAG_HAS_SOFT_GFXCLK;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "busy_boost")) {
                if (!detail::parse_int32_span(confText, valS, valE, 0, 1, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.busy_boost = static_cast<uint8_t>(v);
                req.v2_flags |= RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "zero_rpm")) {
                if (!detail::parse_int32_span(confText, valS, valE, 0, 1, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.zero_rpm_enable = static_cast<uint8_t>(v);
                if (req.zero_rpm_stop_temp_c == 0u) req.zero_rpm_stop_temp_c = 50u;
                if (req.zero_rpm_hysteresis_c == 0u) req.zero_rpm_hysteresis_c = 5u;
                req.v1_flags |= RDNA4_OD_FLAG_HAS_ZERO_RPM;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "zero_rpm_stop_temp_c")) {
                if (!detail::parse_int32_span(confText, valS, valE, 25, 75, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.zero_rpm_stop_temp_c = static_cast<uint8_t>(v);
                req.v1_flags |= RDNA4_OD_FLAG_HAS_ZERO_RPM;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "zero_rpm_hysteresis_c")) {
                if (!detail::parse_int32_span(confText, valS, valE, 2, 20, &v)) return GARNET_CTL_ERR_INVALID_ARG;
                req.zero_rpm_hysteresis_c = static_cast<uint8_t>(v);
                req.v1_flags |= RDNA4_OD_FLAG_HAS_ZERO_RPM;
                hasAnyField = true;
            } else if (detail::span_equals(confText, keyS, keyE, "fan_curve")) {
                if (!detail::parse_fan_curve_span(confText, valS, valE, req.curve_temp_c, req.curve_pwm_pct)) {
                    return GARNET_CTL_ERR_INVALID_ARG;
                }
                req.v1_flags |= RDNA4_OD_FLAG_HAS_FAN_CURVE;
                hasAnyField = true;
            } else {
                return GARNET_CTL_ERR_INVALID_ARG;
            }
        }

        if (foundSection) {
            if (!hasAnyField) return GARNET_CTL_ERR_INVALID_ARG;
            if (resetMode) {
                memset(&req, 0, sizeof(req));
                req.struct_size = sizeof(req);
                req.op = RDNA4_OD_OP_RESET_STOCK;
            }
            return encode_od_v2_wire(&req, out);
        }
    }

    if (strcmp(name, "default") == 0 || strcmp(name, "stock") == 0 || strcmp(name, "balanced") == 0) {
        req.op = RDNA4_OD_OP_RESET_STOCK;
        return encode_od_v2_wire(&req, out);
    }
    if (strcmp(name, "quiet") == 0 || strcmp(name, "quiet-3d") == 0 || strcmp(name, "eco") == 0) {
        req.op = RDNA4_OD_OP_SET_V2;
        req.v1_flags = RDNA4_OD_FLAG_HAS_PPT | RDNA4_OD_FLAG_HAS_ZERO_RPM;
        req.ppt_offset_pct = -10;
        req.zero_rpm_enable = 1u;
        req.zero_rpm_stop_temp_c = 50u;
        req.zero_rpm_hysteresis_c = 5u;
        req.v2_flags = RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST;
        req.busy_boost = 0u;
        return encode_od_v2_wire(&req, out);
    }
    if (strcmp(name, "performance") == 0 || strcmp(name, "compute") == 0) {
        req.op = RDNA4_OD_OP_SET_V2;
        req.v1_flags = RDNA4_OD_FLAG_HAS_PPT;
        req.ppt_offset_pct = 0;
        req.v2_flags = RDNA4_OD_V2_FLAG_HAS_BUSY_BOOST;
        req.busy_boost = 1u;
        return encode_od_v2_wire(&req, out);
    }
    return GARNET_CTL_ERR_NOT_FOUND;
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
