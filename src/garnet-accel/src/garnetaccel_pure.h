// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure policy and ABI-gate decisions shared between GarnetAccel.kext and host tests.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "GarnetDisplayOps.h"
#include "GarnetMetalOps.h"

namespace garnetaccel {

constexpr int32_t kIoSuccess       = 0;
constexpr int32_t kIoInternalError = static_cast<int32_t>(0xE00002C9u);

// ---- Boot-arg gates ----

inline bool aux_enabled(bool argPresent, uint32_t argValue) {
    return !(argPresent && argValue == 0u);
}

inline bool gl_enabled(bool present, uint32_t value) {
    return !(present && value == 0u);
}

inline bool ioreport_enabled(bool present, uint32_t value) {
    return !present || value != 0u;
}

inline bool metal_ws_on(bool present, uint32_t value) {
    return !present || value != 0u;
}

inline bool m6_on(bool present, uint32_t value) {
    return present && value == 1u;
}

inline bool multi_display_enabled(bool multiPresent, uint32_t multiVal,
                                  bool legacyDualPresent = false, uint32_t legacyDualVal = 1u) {
    if (multiPresent) return multiVal != 0u;
    if (legacyDualPresent) return legacyDualVal != 0u;
    return true;
}

inline bool dual_display_enabled(bool present, uint32_t value) {
    return multi_display_enabled(present, value);
}

inline bool fb_metal_ws_blocks(bool metalWsPresent, bool m6On) {
    return metalWsPresent && !m6On;
}

// Secondary GarnetFramebuffer boot-arg gate:
// - garnet-multi-display=0 (or legacy garnet-dual-display=0 when garnet-multi-display
//   is absent) disables secondary FBs unless legacy garnet-m6=1 is set.
// - Explicit garnet-metal-ws=1 blocks secondary FBs unless explicit garnet-m6=1 or
//   explicit garnet-multi-display=1 / garnet-dual-display=1 is also passed.
inline bool fb_secondary_blocked_multi(bool multiPresent, uint32_t multiVal,
                                       bool legacyDualPresent, uint32_t legacyDualVal,
                                       bool mwsPresent, uint32_t mwsVal,
                                       bool m6Present, uint32_t m6Val) {
    const bool m6Explicit = m6_on(m6Present, m6Val);
    if (!multi_display_enabled(multiPresent, multiVal, legacyDualPresent, legacyDualVal) && !m6Explicit) {
        return true;
    }
    const bool explicitMultiOverride = m6Explicit ||
                                       (multiPresent && multiVal == 1u) ||
                                       (!multiPresent && legacyDualPresent && legacyDualVal == 1u);
    return fb_metal_ws_blocks(mwsPresent && metal_ws_on(mwsPresent, mwsVal), explicitMultiOverride);
}

inline bool fb_secondary_blocked(bool dualPresent, uint32_t dualVal,
                                 bool mwsPresent, uint32_t mwsVal,
                                 bool m6Present, uint32_t m6Val) {
    return fb_secondary_blocked_multi(false, 1u, dualPresent, dualVal,
                                      mwsPresent, mwsVal, m6Present, m6Val);
}

// ---- GarnetMetalOps validation and capability routing ----

enum OpsVerdict : uint32_t {
    kOpsOk      = 0u,
    kOpsNull    = 1u,
    kOpsMagic   = 2u,
    kOpsAbi     = 3u,
    kOpsSize    = 4u,
    kOpsMissing = 5u,
};

inline OpsVerdict ops_check(const GarnetMetalOps *ops, uint32_t minSize = GARNET_METAL_OPS_MIN) {
    if (!ops) return kOpsNull;
    if (ops->magic != GARNET_METAL_OPS_MAGIC) return kOpsMagic;
    if (ops->abi < GARNET_METAL_ABI_MIN) return kOpsAbi;
    if (ops->size < minSize) return kOpsSize;
    if (!ops->device_open || !ops->device_close || !ops->populate_config ||
        !ops->stamp_memory || !ops->stamp_va || !ops->task_window) {
        return kOpsMissing;
    }
    return kOpsOk;
}

inline bool config_keep(bool opsOk, int rc) {
    return opsOk && rc == 0;
}

inline bool cap_has(const GarnetMetalOps *ops, uint64_t bit) {
    return ops != nullptr && (ops->caps & bit) != 0u;
}

inline bool factory_allowed(bool opsOk, uint32_t mask, uint32_t bit) {
    return opsOk && (mask & bit) != 0u;
}

inline bool mm_result(bool opsOk, bool haveHook, int rc) {
    return opsOk && haveHook && rc == 0;
}

// Short-circuit ABI/size checks guard against reading past shorter append-only tables.
inline bool disp_enabled(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 2u &&
           ops->size >= GARNET_METAL_OPS_V2 &&
           (ops->disp_flags & GARNET_DISP_F_ON) != 0u &&
           ops->disp_hook != nullptr;
}

enum PipeChoice : uint32_t {
    kPipeOurs   = 1u,
    kPipeFamily = 2u,
};

inline PipeChoice pipe_choice(bool dispOn, bool allocated) {
    return (dispOn && allocated) ? kPipeOurs : kPipeFamily;
}

inline bool native_open_usable(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 3u &&
           ops->size >= GARNET_METAL_OPS_V3 &&
           cap_has(ops, GARNET_CAP_NATIVE_OPEN) &&
           ops->native_open != nullptr;
}

inline bool link_usable(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 4u &&
           ops->size >= GARNET_METAL_OPS_V4 &&
           cap_has(ops, GARNET_CAP_PRE_REGISTER) &&
           ops->pre_register != nullptr;
}

inline bool telemetry_enabled(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 5u &&
           ops->size >= GARNET_METAL_OPS_V5 &&
           cap_has(ops, GARNET_CAP_TELEMETRY) &&
           ops->get_telemetry != nullptr;
}

inline bool telemetry_v2_enabled(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 6u &&
           ops->size >= GARNET_METAL_OPS_V6 &&
           cap_has(ops, GARNET_CAP_TELEMETRY_V2) &&
           ops->get_telemetry_v2 != nullptr;
}

inline bool telemetry_v3_enabled(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 7u &&
           ops->size >= GARNET_METAL_OPS_V7 &&
           cap_has(ops, GARNET_CAP_TELEMETRY_V3) &&
           ops->get_telemetry_v3 != nullptr;
}

inline bool accel_v8_header_ok(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 8u &&
           ops->size >= GARNET_METAL_OPS_V8 &&
           cap_has(ops, GARNET_CAP_ACCEL_LIFECYCLE);
}

inline bool restart_cb_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->set_gpu_restart_callback != nullptr;
}

inline bool describe_allocs_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->describe_allocations != nullptr;
}

inline bool purgeable_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->set_resource_purgeable != nullptr;
}

inline bool display_triage_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->get_display_triage != nullptr;
}

inline bool vrr_stamp_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->get_vrr_stamp_info != nullptr;
}

inline bool lifecycle_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->notify_lifecycle != nullptr;
}

inline bool swap_copy_enabled(const GarnetMetalOps *ops) {
    return accel_v8_header_ok(ops) && ops->submit_swap_copy != nullptr;
}

inline bool submitter_enabled(const GarnetMetalOps *ops) {
    return ops != nullptr &&
           ops->abi >= 6u &&
           ops->size >= GARNET_METAL_OPS_V6 &&
           cap_has(ops, GARNET_CAP_TELEMETRY_V2) &&
           ops->get_client_gpu_time != nullptr &&
           ops->submitter_open != nullptr &&
           ops->submitter_close != nullptr &&
           ops->submitter_external_method != nullptr &&
           ops->submitter_client_memory != nullptr;
}

enum NucPlan : uint32_t {
    kNucFamily      = 1u,
    kNucNative      = 2u,
    kNucUnsupported = 3u,
};

// 'GRNT' opens never fall through to the Apple accelerator family.
inline NucPlan nuc_plan(uint32_t type, bool auxOn, bool gatePass,
                        const GarnetMetalOps *ops, bool haveDevice) {
    if (type != GARNET_METAL_UC_GARNETN) return kNucFamily;
    if (auxOn && gatePass && haveDevice &&
        (native_open_usable(ops) || submitter_enabled(ops))) {
        return kNucNative;
    }
    return kNucUnsupported;
}

inline int32_t nuc_result(int32_t rc, bool haveClient) {
    if (rc != kIoSuccess) return rc;
    return haveClient ? kIoSuccess : kIoInternalError;
}

struct StartPlan {
    bool registerService;
    bool unwindFamily;
};

inline StartPlan start_plan(bool familyOk, int32_t preRegRc) {
    if (!familyOk) return { false, false };
    if (preRegRc == kIoSuccess) return { true, false };
    return { false, true };
}

enum StatsChoice : uint32_t {
    kStatsOurs   = 1u,
    kStatsFamily = 2u,
};

inline StatsChoice stats_choice(bool telemOn, bool allocated) {
    return (telemOn && allocated) ? kStatsOurs : kStatsFamily;
}

// ---- Runtime and host-twin vtable layout gate ----

enum GateVerdict : uint32_t {
    kGateOk               = 0u,
    kGateNull             = 1u,
    kGateSlotDiffers      = 2u,
    kGateOverrideOutside  = 3u,
    kGateNoTerminator     = 4u,
    kGateFamilyNull       = 5u,
    kGateEmpty            = 6u,
    kGateOverrideIsFamily = 7u,
    kGateFamilyLonger     = 8u,
};

struct GateResult {
    GateVerdict v;
    uint32_t    slot;
    uint64_t    ours;
    uint64_t    fam;
    uint32_t    compared;
};

inline bool slot_in_list(uint32_t slot, const uint16_t *ovr, uint32_t novr) {
    for (uint32_t k = 0u; k < novr; ++k) {
        if (static_cast<uint32_t>(ovr[k]) == slot) return true;
    }
    return false;
}

inline GateResult gate_compare(const uintptr_t *ours, const uintptr_t *fam,
                               uint32_t nslots, const uint16_t *ovr, uint32_t novr,
                               uintptr_t textLo, uintptr_t textHi) {
    if (!ours || !fam || (novr > 0u && !ovr)) {
        return { kGateNull, 0u, 0u, 0u, 0u };
    }
    if (nslots == 0u) {
        return { kGateEmpty, 0u, 0u, 0u, 0u };
    }

    const uint64_t lo64 = static_cast<uint64_t>(textLo);
    const uint64_t hi64 = static_cast<uint64_t>(textHi);

    for (uint32_t i = 0u; i < nslots; ++i) {
        const uint64_t f = static_cast<uint64_t>(fam[i]);
        const uint64_t o = static_cast<uint64_t>(ours[i]);
        if (f == 0u) {
            return { kGateFamilyNull, i, o, f, i };
        }
        if (slot_in_list(i, ovr, novr)) {
            if (o < lo64 || o >= hi64) {
                return { kGateOverrideOutside, i, o, f, i };
            }
            if (o == f) {
                return { kGateOverrideIsFamily, i, o, f, i };
            }
        } else {
            if (o != f) {
                return { kGateSlotDiffers, i, o, f, i };
            }
        }
    }

    if (ours[nslots] != 0u) {
        return {
            kGateNoTerminator,
            nslots,
            static_cast<uint64_t>(ours[nslots]),
            static_cast<uint64_t>(fam[nslots]),
            nslots,
        };
    }
    if (fam[nslots] != 0u) {
        return {
            kGateFamilyLonger,
            nslots,
            static_cast<uint64_t>(ours[nslots]),
            static_cast<uint64_t>(fam[nslots]),
            nslots,
        };
    }
    return { kGateOk, 0u, 0u, 0u, nslots };
}

inline bool text_window(uintptr_t anchor, uintptr_t kaddr, uintptr_t ksize,
                        uintptr_t *lo, uintptr_t *hi) {
    if (!lo || !hi) return false;
    if (kaddr != 0u && ksize != 0u) {
        const uintptr_t end = kaddr + ksize;
        if (end > kaddr && anchor >= kaddr && anchor < end) {
            *lo = kaddr;
            *hi = end;
            return true;
        }
    }
    constexpr uintptr_t kFallbackHalf = static_cast<uintptr_t>(4u * 1024u * 1024u);
    *lo = (anchor >= kFallbackHalf) ? (anchor - kFallbackHalf) : 0u;
    *hi = (anchor <= (~static_cast<uintptr_t>(0u) - kFallbackHalf))
              ? (anchor + kFallbackHalf)
              : ~static_cast<uintptr_t>(0u);
    return false;
}

inline bool size_ok(uint32_t have, uint32_t want) {
    return have == want;
}

// ---- Event machine init order and GPU task VA window ----

enum EmStep : uint32_t {
    kEmNone      = 0u,
    kEmInitSuper = 1u,
    kEmSetStamp  = 2u,
};

struct EmInitPlan {
    EmStep   steps[2];
    uint32_t count;
    bool     ok;
};

inline EmInitPlan em_init_plan(bool superInitOk, bool haveStampVA) {
    EmInitPlan plan {};
    plan.steps[0] = kEmInitSuper;
    plan.steps[1] = kEmNone;
    plan.count = 1u;
    plan.ok = false;
    if (superInitOk && haveStampVA) {
        plan.steps[1] = kEmSetStamp;
        plan.count = 2u;
        plan.ok = true;
    }
    return plan;
}

inline bool task_window_ok(uint64_t size, uint64_t reserve) {
    constexpr uint64_t kMinWindow = 0x100000ull;
    constexpr uint64_t kPageMask  = 0xFFFull;
    return size >= kMinWindow &&
           (size & kPageMask) == 0ull &&
           (reserve & kPageMask) == 0ull &&
           reserve < size;
}

// ---- Secondary framebuffer snapshot policy ----

enum FbStartVerdict : uint32_t {
    kFbStartOk       = 0u,
    kFbStartAuxOff   = 1u,
    kFbStartMetalWs  = 2u,
    kFbStartNotNub   = 3u,
    kFbStartLayout   = 4u,
    kFbStartOps      = 5u,
    kFbStartSnapshot = 6u,
};

inline FbStartVerdict fb_start_verdict(bool auxOn, bool metalWsBlocks,
                                       bool providerIsNub, bool layoutOk,
                                       uint32_t opsVerdict, int snapRc,
                                       uint32_t snapVerdict) {
    if (!auxOn) return kFbStartAuxOff;
    if (metalWsBlocks) return kFbStartMetalWs;
    if (!providerIsNub) return kFbStartNotNub;
    if (!layoutOk) return kFbStartLayout;
    if (opsVerdict != GARNET_DOV_OK) return kFbStartOps;
    if (snapRc != 0 || snapVerdict != GARNET_DSV_OK) return kFbStartSnapshot;
    return kFbStartOk;
}

inline uint32_t fb_provider_index(bool haveNumber, uint32_t value) {
    return (haveNumber && value >= 1u && value <= GARNET_DISP_INDEX_MAX) ? value : 0u;
}

inline uint32_t fb_snap_for_index_ops(const GarnetDispOps *ops,
                                      const GarnetDispSnap *snap,
                                      uint32_t providerIndex) {
    const uint32_t v = garnetdisp_snap_valid_for_ops(ops, snap);
    if (v != GARNET_DSV_OK) return v;
    if (providerIndex < 1u || providerIndex > GARNET_DISP_INDEX_MAX ||
        snap->index != providerIndex) {
        return GARNET_DSV_INDEX;
    }
    return GARNET_DSV_OK;
}

inline FbStartVerdict fb_start_state_verdict(bool auxOn, bool metalWsBlocks,
                                             bool providerIsNub, bool layoutOk,
                                             uint32_t opsVerdict,
                                             const GarnetDispOps *ops,
                                             uint32_t providerIndex,
                                             bool hasStateFn,
                                             const GarnetDispState *state,
                                             int legacySnapRc,
                                             uint32_t legacySnapVerdict) {
    if (!auxOn) return kFbStartAuxOff;
    if (metalWsBlocks) return kFbStartMetalWs;
    if (!providerIsNub) return kFbStartNotNub;
    if (!layoutOk) return kFbStartLayout;
    if (opsVerdict != GARNET_DOV_OK) return kFbStartOps;
    if (hasStateFn) {
        if (!state || state->abi != GARNET_DISP_STATE_ABI || providerIndex == 0u) {
            return kFbStartSnapshot;
        }
        if (state->online != 0u) {
            return (fb_snap_for_index_ops(ops, &state->snap, providerIndex) == GARNET_DSV_OK)
                       ? kFbStartOk
                       : kFbStartSnapshot;
        }
        return (state->offlineAperPhys != 0ull && state->offlineAperLen != 0ull)
                   ? kFbStartOk
                   : kFbStartSnapshot;
    }
    if (legacySnapRc != 0 || legacySnapVerdict != GARNET_DSV_OK) return kFbStartSnapshot;
    return kFbStartOk;
}

inline uint32_t fb_snap_for_index(const GarnetDispSnap *snap, uint32_t providerIndex) {
    const uint32_t v = garnetdisp_snap_valid(snap);
    if (v != GARNET_DSV_OK) return v;
    if ((providerIndex != GARNET_DISP_INDEX && providerIndex != GARNET_DISPA_INDEX) ||
        snap->index != providerIndex) {
        return GARNET_DSV_INDEX;
    }
    return GARNET_DSV_OK;
}

constexpr uint32_t kFbModeId = 1u;

constexpr uint32_t fb_mode_count() {
    return 1u;
}

inline bool fb_mode_ok(int32_t mode, int32_t depth) {
    return mode == static_cast<int32_t>(kFbModeId) && depth == 0;
}

struct FbModeInfo {
    uint32_t width;
    uint32_t height;
    uint32_t refresh1616;
    int32_t  maxDepthIndex;
    uint32_t flags;
};

constexpr uint32_t kFbModeValidSafeDefault = 0x7u;

inline bool fb_mode_info(const GarnetDispSnap *snap, int32_t mode, FbModeInfo *out) {
    if (!snap || !out || mode != static_cast<int32_t>(kFbModeId)) return false;
    out->width = snap->w;
    out->height = snap->h;
    out->refresh1616 = snap->refresh1616;
    out->maxDepthIndex = 0;
    out->flags = kFbModeValidSafeDefault;
    return true;
}

struct FbPixelInfo {
    uint32_t bytesPerRow;
    uint32_t bitsPerPixel;
    uint32_t pixelType;
    uint32_t componentCount;
    uint32_t bitsPerComponent;
    uint32_t maskR;
    uint32_t maskG;
    uint32_t maskB;
    uint32_t activeWidth;
    uint32_t activeHeight;
    char     pixelFormat[64];
};

inline bool fb_pixel_info(const GarnetDispSnap *snap, int32_t mode, int32_t depth,
                          int32_t aperture, FbPixelInfo *out) {
    if (!snap || !out || !fb_mode_ok(mode, depth) || aperture != 0) return false;
    memset(out, 0, sizeof(*out));
    out->bytesPerRow = snap->pitchBytes;
    out->bitsPerPixel = 32u;
    out->pixelType = 2u; // kIORGBDirectPixels
    out->componentCount = 3u;
    out->bitsPerComponent = 8u;
    out->maskR = 0x00FF0000u;
    out->maskG = 0x0000FF00u;
    out->maskB = 0x000000FFu;
    out->activeWidth = snap->w;
    out->activeHeight = snap->h;
    static constexpr char kFmt[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB";
    memcpy(out->pixelFormat, kFmt, sizeof(kFmt));
    return true;
}

struct FbAperture {
    uint64_t phys;
    uint64_t len;
};

inline bool fb_aperture(const GarnetDispSnap *snap, int32_t aperture, FbAperture *out) {
    if (!snap || !out || aperture != 0 || snap->aperPhys == 0u || snap->aperLen == 0u) {
        return false;
    }
    out->phys = snap->aperPhys;
    out->len = snap->aperLen;
    return true;
}

inline bool fb_state_aperture(const GarnetDispState *st, int32_t aperture, FbAperture *out) {
    if (!st || !out || aperture != 0) return false;
    if (st->online != 0u) {
        return fb_aperture(&st->snap, aperture, out);
    }
    if (st->offlineAperPhys == 0ull || st->offlineAperLen == 0ull) return false;
    out->phys = st->offlineAperPhys;
    out->len = st->offlineAperLen;
    return true;
}

constexpr uint32_t fb_state_mode_count(bool online) {
    return online ? 1u : 0u;
}

constexpr uint32_t kFbAttrEnable       = 0x656E6162u; // 'enab'
constexpr uint32_t kFbAttrCheckEnable  = 0x63656E61u; // 'cena'
constexpr uint32_t kFbAttrChanged      = 0x63686E67u; // 'chng'
constexpr uint32_t kFbAttrFlags        = 0x666C6773u; // 'flgs'
constexpr uint32_t kFbAttrHLDDC        = 0x68646463u; // 'hddc'
constexpr uint32_t kFbAttrHWCursor     = 0x63727372u; // 'crsr'
constexpr uint32_t kFbAttrPower        = 0x706F7772u; // 'powr'
constexpr uint32_t kFbAttrVrr          = 0x7672723Fu; // 'vrr?' (kIOFBVariableRefreshRate)
constexpr uint32_t kFbAttrTransform    = 0x7472666Du; // 'trfm' (kIOFBTransformAttribute)
constexpr uint32_t kFbAttrHdrMeta      = 0x6864726Du; // 'hdrm' (kIOFBHDRMetaDataAttribute)
constexpr uint32_t kFbAttrHdcp         = 0x68646370u; // 'hdcp' (kIOFBLimitHDCPAttribute)
constexpr uint32_t kFbAttrHdcpState    = 0x73484443u; // 'sHDC' (kIOFBLimitHDCPStateAttribute)
constexpr uint32_t kFbIrqConnect       = 0x64636920u; // 'dci '

// Exact-size validation for secondary Garnet,HdrMetaV1 (64-byte IOFBHDRMetaDataV1) payloads.
enum class HdrMetaPayloadAction : uint8_t {
    Invalid = 0u,
    Clear   = 1u,
    Apply   = 2u,
};

constexpr HdrMetaPayloadAction classify_hdr_meta_payload(bool isData, size_t dataLen, bool isBoolFalse) {
    if (isBoolFalse) return HdrMetaPayloadAction::Clear;
    if (!isData) return HdrMetaPayloadAction::Invalid;
    if (dataLen == 0u) return HdrMetaPayloadAction::Clear;
    if (dataLen == 64u) return HdrMetaPayloadAction::Apply;
    return HdrMetaPayloadAction::Invalid;
}

constexpr bool fb_rotate_flags_valid(uint32_t flags) {
    return flags == 0x00u || flags == 0x30u || flags == 0x60u || flags == 0x50u;
}

constexpr uint32_t kFbProbeOptionSetTransform = 0x00000400u; // kIOFBSetTransform (IOFBProbeOptions bit 10)
constexpr uint32_t kFbScalerFeatureRotate     = 0x00000020u; // kIOScaleCanRotate

constexpr uint32_t fb_probe_options_for_scaler(uint32_t hasScaler, const uint8_t scalerInfo[48]) {
    if (hasScaler == 0u || !scalerInfo) return 0u;
    const uint32_t features =
        static_cast<uint32_t>(scalerInfo[16]) |
        (static_cast<uint32_t>(scalerInfo[17]) << 8u) |
        (static_cast<uint32_t>(scalerInfo[18]) << 16u) |
        (static_cast<uint32_t>(scalerInfo[19]) << 24u);
    return ((features & kFbScalerFeatureRotate) != 0u) ? kFbProbeOptionSetTransform : 0u;
}

constexpr bool fb_attr_forwards_to_nub(uint32_t attr) {
    return attr == kFbAttrVrr || attr == kFbAttrTransform || attr == kFbAttrHdrMeta ||
           attr == kFbAttrHdcp || attr == kFbAttrHdcpState;
}

constexpr uint32_t kFbGammaWidthBits   = 16u;
constexpr uint32_t kFbGammaEntryCount  = 256u;
constexpr uint32_t kFbGammaHeaderBytes = 0u;
constexpr uint32_t kFbGammaScaleOneQ16 = 0x10000u;

constexpr uint32_t kFbCursorMaxDim     = 128u;
constexpr uint32_t kFbCursorSlotBytes  = 65536u;

constexpr bool fb_cursor_image_valid(uint32_t width, uint32_t height) {
    return width >= 1u && width <= kFbCursorMaxDim &&
           height >= 1u && height <= kFbCursorMaxDim;
}

enum FbAttrAction : uint32_t {
    kFbAttrSuper       = 0u,
    kFbAttrHandled     = 1u,
    kFbAttrUnsupported = 2u,
};

inline FbAttrAction fb_connection_attr(int32_t connectIndex, uint32_t attr,
                                       uint32_t edidLen, uint64_t *value) {
    if (connectIndex != 0) return kFbAttrUnsupported;
    switch (attr) {
    case kFbAttrEnable:
    case kFbAttrCheckEnable:
        if (!value) return kFbAttrUnsupported;
        *value = 1u;
        return kFbAttrHandled;
    case kFbAttrFlags:
        if (!value) return kFbAttrUnsupported;
        *value = 0u;
        return kFbAttrHandled;
    case kFbAttrHLDDC:
        return (edidLen != 0u) ? kFbAttrHandled : kFbAttrUnsupported;
    default:
        return kFbAttrSuper;
    }
}

inline FbAttrAction fb_connection_attr_state(int32_t connectIndex, uint32_t attr,
                                             bool online, uint32_t edidLen,
                                             uint64_t *value) {
    if (connectIndex != 0) return kFbAttrUnsupported;
    switch (attr) {
    case kFbAttrEnable:
    case kFbAttrCheckEnable:
        if (!value) return kFbAttrUnsupported;
        *value = online ? 1u : 0u;
        return kFbAttrHandled;
    case kFbAttrChanged:
        if (value) *value = 0u;
        return kFbAttrHandled;
    case kFbAttrFlags:
        if (!value) return kFbAttrUnsupported;
        *value = 0u;
        return kFbAttrHandled;
    case kFbAttrHLDDC:
        return (online && edidLen != 0u) ? kFbAttrHandled : kFbAttrUnsupported;
    default:
        return kFbAttrSuper;
    }
}

inline FbAttrAction fb_attr_with_cursor(uint32_t attr, bool hwCursorReady, uint64_t *value) {
    if (attr == kFbAttrHWCursor) {
        if (!value) return kFbAttrUnsupported;
        *value = hwCursorReady ? 1u : 0u;
        return kFbAttrHandled;
    }
    return kFbAttrSuper;
}

inline FbAttrAction fb_attr(uint32_t attr, uint64_t *value) {
    return fb_attr_with_cursor(attr, false, value);
}

inline bool fb_power_attr(uint32_t attr) {
    return attr == kFbAttrPower;
}

inline uint32_t fb_effective_power(uint32_t fbPowerState, uint32_t connPower) {
    return (fbPowerState >= 2u && connPower != 0u) ? 2u : 0u;
}

// IOFramebuffer::handleEvent() plan for kIOPowerAttribute transitions across
// sleep (0), doze / display-sleep (1), and active wake (2), matching
// IOGraphicsFamily's sleep/wake notification contract.
struct FbPowerEventPlan {
    bool preWillPowerOff  { false }; // kIOFBNotifyWillPowerOff (7, nullptr)
    bool preWillSleep     { false }; // kIOFBNotifyWillSleep    (3, (void*)1)
    bool preWillPowerOn   { false }; // kIOFBNotifyWillPowerOn  (6, nullptr)
    bool postDidPowerOff  { false }; // kIOFBNotifyDidPowerOff  (5, nullptr)
    bool postDidWake      { false }; // kIOFBNotifyDidWake      (4, (void*)1)
    bool postDidPowerOn   { false }; // kIOFBNotifyDidPowerOn   (8, nullptr)
};

constexpr FbPowerEventPlan plan_fb_power_events(uint32_t prevState, uint32_t nextState) {
    const uint32_t prev = (prevState > 2u) ? 2u : prevState;
    const uint32_t next = (nextState > 2u) ? 2u : nextState;
    FbPowerEventPlan p {};
    if (prev == next) return p;
    if (next == 0u) {
        p.preWillPowerOff = true;
        p.preWillSleep    = true;
        p.postDidPowerOff = true;
    } else if (prev == 0u) {
        p.preWillPowerOn  = true;
        p.postDidWake     = true;
        p.postDidPowerOn  = true;
    } else if (prev >= 2u && next == 1u) {
        p.preWillPowerOff = true;
    } else if (prev == 1u && next >= 2u) {
        p.postDidPowerOn  = true;
    }
    return p;
}

inline bool fb_has_ddc(int32_t connectIndex, uint32_t edidLen) {
    return connectIndex == 0 && edidLen >= 128u;
}

inline bool fb_has_ddc_state(int32_t connectIndex, bool online, uint32_t edidLen) {
    return connectIndex == 0 && online && edidLen >= 128u;
}

inline bool fb_ddc_block(const GarnetDispSnap *snap, int32_t connectIndex,
                         uint32_t blockNumber, uint32_t blockType,
                         uint8_t *out, uint64_t *lenInOut) {
    if (!snap || !out || !lenInOut) return false;
    if (connectIndex != 0 || blockType != 0u || blockNumber == 0u) return false;
    if (snap->edidLen > GARNET_DISP_EDID_BYTES || (snap->edidLen % 128u) != 0u) return false;
    const uint64_t off = static_cast<uint64_t>(blockNumber - 1u) * 128ull;
    if (off + 128ull > static_cast<uint64_t>(snap->edidLen)) return false;
    if (*lenInOut < 128ull) return false;
    memcpy(out, snap->edid + off, 128u);
    *lenInOut = 128ull;
    return true;
}

// ---- GarnetStatistics IOReport channels and monotonic busy accumulators ----

constexpr uint64_t kIoRepChVramUsed      = 0x69ull;
constexpr uint64_t kIoRepChSysUsed       = 0x6aull;

constexpr uint64_t kIoRepChGpuBusy       = 0xfa0ull;
constexpr uint64_t kIoRepChGpuTotal      = 0xfa1ull;
constexpr uint64_t kIoRepCh3dBusy        = 0xfa2ull;
constexpr uint64_t kIoRepCh3dTotal       = 0xfa3ull;
constexpr uint64_t kIoRepChVideoBusy     = 0xfa6ull;
constexpr uint64_t kIoRepChVideoTotal    = 0xfa7ull;
constexpr uint64_t kIoRepChComputeBusy   = 0xfa8ull;
constexpr uint64_t kIoRepChComputeTotal  = 0xfa9ull;
constexpr uint64_t kIoRepChDmaBusy       = 0xfaaull;
constexpr uint64_t kIoRepChDmaTotal      = 0xfabull;

constexpr uint32_t kIoRepOpDisable       = 0x00u;
constexpr uint32_t kIoRepOpEnable        = 0x01u;
constexpr uint32_t kIoRepActionMask      = 0x03u;
constexpr uint32_t kMaxConfigureChannels = 256u;

enum StatsEngineIdx : uint32_t {
    kStatsEngOverall = 0u,
    kStatsEng3d      = 1u,
    kStatsEngCompute = 2u,
    kStatsEngVideo   = 3u,
    kStatsEngDma     = 4u,
    kStatsEngCount   = 5u,
};

struct StatsChannelPair {
    uint64_t    busyId;
    const char *busyName;
    uint64_t    totalId;
    const char *totalName;
};

inline constexpr StatsChannelPair kStatsChannelPairs[kStatsEngCount] = {
    { kIoRepChGpuBusy,     "Overall GPU Busy", kIoRepChGpuTotal,     "Overall GPU total time" },
    { kIoRepCh3dBusy,      "3d Busy",          kIoRepCh3dTotal,      "3d total time"          },
    { kIoRepChComputeBusy, "Compute Busy",     kIoRepChComputeTotal, "Compute total time"     },
    { kIoRepChVideoBusy,   "Video Busy",       kIoRepChVideoTotal,   "Video total time"       },
    { kIoRepChDmaBusy,     "DMA Busy",         kIoRepChDmaTotal,     "DMA total time"         },
};

struct StatsReportState {
    uint32_t channelsReady;
    uint32_t enabledMask;
    uint64_t lastUptimeNs;
    uint64_t accumBusyNs[kStatsEngCount];
};

struct StatsChannelSample {
    bool     hasVramUsed;
    bool     hasSysUsed;
    uint32_t emitMask;
    uint64_t vramUsedBytes;
    uint64_t sysUsedBytes;
    uint64_t totalTimeNs;
    uint64_t busyNs[kStatsEngCount];
};

inline void stats_report_state_init(StatsReportState *st) {
    if (!st) return;
    __atomic_store_n(&st->channelsReady, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->enabledMask, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&st->lastUptimeNs, 0ull, __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < kStatsEngCount; ++i) {
        __atomic_store_n(&st->accumBusyNs[i], 0ull, __ATOMIC_RELAXED);
    }
}

inline uint32_t stats_channel_bit(uint64_t channelId) {
    for (uint32_t i = 0u; i < kStatsEngCount; ++i) {
        if (channelId == kStatsChannelPairs[i].busyId) return 1u << (2u * i);
        if (channelId == kStatsChannelPairs[i].totalId) return 1u << (2u * i + 1u);
    }
    return 0u;
}

inline void stats_configure_channel(StatsReportState *st, uint32_t action, uint64_t channelId) {
    if (!st) return;
    const uint32_t op = action & kIoRepActionMask;
    if (op != kIoRepOpEnable && op != kIoRepOpDisable) return;
    const uint32_t bit = stats_channel_bit(channelId);
    if (bit == 0u) return;
    if (op == kIoRepOpEnable) {
        (void)__atomic_fetch_or(&st->enabledMask, bit, __ATOMIC_ACQ_REL);
    } else {
        (void)__atomic_fetch_and(&st->enabledMask, ~bit, __ATOMIC_ACQ_REL);
    }
}

inline void stats_configure_channel_list(StatsReportState *st, uint32_t action,
                                         const uint64_t *ids, uint32_t count) {
    if (!st || !ids) return;
    const uint32_t op = action & kIoRepActionMask;
    if (op != kIoRepOpEnable && op != kIoRepOpDisable) return;
    const uint32_t n = (count > kMaxConfigureChannels) ? kMaxConfigureChannels : count;
    for (uint32_t i = 0u; i < n; ++i) {
        stats_configure_channel(st, action, ids[i]);
    }
}

inline uint32_t stats_clamp_pct(uint32_t pct) {
    return (pct > 100u) ? 100u : pct;
}

// 64-bit exact (dt * pct) / 100 without 128-bit division (__udivti3).
inline uint64_t stats_mul_div100_u64(uint64_t dt, uint32_t pct) {
    const uint64_t p = static_cast<uint64_t>(stats_clamp_pct(pct));
    return (dt / 100ull) * p + ((dt % 100ull) * p) / 100ull;
}

inline uint64_t stats_sat_add_u64(uint64_t a, uint64_t b) {
    return (a > (~0ull - b)) ? ~0ull : (a + b);
}

inline void stats_sample_step(StatsReportState *st, uint64_t nowNs,
                              const GarnetTelemetryV2 *v2,
                              const GarnetTelemetryV3 *v3,
                              StatsChannelSample *out) {
    if (!out) return;
    *out = StatsChannelSample {};
    out->totalTimeNs = nowNs;

    if (v2) {
        if (v2->valid_mask & GARNET_TELEM2_VRAM_USED) {
            out->hasVramUsed = true;
            out->vramUsedBytes = v2->vram_used_bytes;
        }
        if (v2->valid_mask & GARNET_TELEM2_SYS_USED) {
            out->hasSysUsed = true;
            out->sysUsedBytes = v2->sys_used_bytes;
        }
    }

    if (!st) return;
    out->emitMask = __atomic_load_n(&st->enabledMask, __ATOMIC_ACQUIRE);

    uint64_t dt = 0ull;
    uint64_t prev = __atomic_load_n(&st->lastUptimeNs, __ATOMIC_RELAXED);
    for (;;) {
        if (nowNs <= prev) {
            dt = 0ull;
            break;
        }
        dt = (prev == 0ull) ? 0ull : (nowNs - prev);
        if (__atomic_compare_exchange_n(&st->lastUptimeNs, &prev, nowNs,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            break;
        }
    }

    uint32_t overallPct = 0u;
    uint32_t gfxPct = 0u;
    if (v2) {
        const bool hasDev = (v2->valid_mask & GARNET_TELEM2_DEVICE_UTIL) != 0u;
        const bool hasGpu = (v2->valid_mask & GARNET_TELEM2_GPU_ACTIVITY) != 0u;
        if (hasDev) overallPct = stats_clamp_pct(v2->device_util_pct);
        else if (hasGpu) overallPct = stats_clamp_pct(v2->gpu_activity_pct);

        gfxPct = hasGpu ? stats_clamp_pct(v2->gpu_activity_pct) : overallPct;
    }
    const uint32_t vcnPct = (v3 && (v3->valid_mask & GARNET_TELEM3_VCN_ACTIVITY))
        ? stats_clamp_pct(v3->vcn_activity_pct) : 0u;

    const uint32_t engPct[kStatsEngCount] = {
        overallPct, // kStatsEngOverall
        gfxPct,     // kStatsEng3d
        gfxPct,     // kStatsEngCompute
        vcnPct,     // kStatsEngVideo
        0u,         // kStatsEngDma
    };

    for (uint32_t i = 0u; i < kStatsEngCount; ++i) {
        const uint64_t inc = stats_mul_div100_u64(dt, engPct[i]);
        if (inc != 0ull) {
            uint64_t cur = __atomic_load_n(&st->accumBusyNs[i], __ATOMIC_RELAXED);
            for (;;) {
                const uint64_t next = stats_sat_add_u64(cur, inc);
                if (__atomic_compare_exchange_n(&st->accumBusyNs[i], &cur, next,
                                                false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    out->busyNs[i] = next;
                    break;
                }
            }
        } else {
            out->busyNs[i] = __atomic_load_n(&st->accumBusyNs[i], __ATOMIC_RELAXED);
        }
    }
}

using StatsAddChannelCallback = void (*)(void *self, const char *name, uint64_t chId);
using StatsSetChannelCallback = void (*)(void *self, uint64_t chId, uint64_t value);

inline void stats_register_all_channels(StatsReportState *st, void *self,
                                        StatsAddChannelCallback addFn) {
    if (!st || !self || !addFn) return;
    for (uint32_t i = 0u; i < kStatsEngCount; ++i) {
        const StatsChannelPair &p = kStatsChannelPairs[i];
        addFn(self, p.busyName, p.busyId);
        addFn(self, p.totalName, p.totalId);
    }
    __atomic_store_n(&st->channelsReady, 1u, __ATOMIC_RELEASE);
}

inline void stats_emit_sample(const StatsChannelSample *sample, void *self,
                              StatsSetChannelCallback setFn) {
    if (!sample || !self || !setFn) return;
    if (sample->hasVramUsed) {
        setFn(self, kIoRepChVramUsed, sample->vramUsedBytes);
    }
    if (sample->hasSysUsed) {
        setFn(self, kIoRepChSysUsed, sample->sysUsedBytes);
    }
    for (uint32_t i = 0u; i < kStatsEngCount; ++i) {
        const StatsChannelPair &p = kStatsChannelPairs[i];
        if (sample->emitMask & (1u << (2u * i))) {
            setFn(self, p.busyId, sample->busyNs[i]);
        }
        if (sample->emitMask & (1u << (2u * i + 1u))) {
            setFn(self, p.totalId, sample->totalTimeNs);
        }
    }
}

// ---- ABI 8 pure helpers: purgeable mapping, alloc info, triage, VRR, lifecycle ----

// Apple IOAccelMemory::setPurgeable enum values:
//   1 = KeepCurrent, 2 = NonVolatile, 3 = Volatile, 4 = Empty.
constexpr uint32_t kApplePurgeKeepCurrent = 1u;
constexpr uint32_t kApplePurgeNonVolatile = 2u;
constexpr uint32_t kApplePurgeVolatile    = 3u;
constexpr uint32_t kApplePurgeEmpty       = 4u;

constexpr bool apple_to_garnet_purge_state(uint32_t appleState, uint32_t &outGarnetState) {
    switch (appleState) {
    case kApplePurgeKeepCurrent: outGarnetState = GARNET_PURGE_KEEP_CURRENT; return true;
    case kApplePurgeNonVolatile: outGarnetState = GARNET_PURGE_NONVOLATILE;  return true;
    case kApplePurgeVolatile:    outGarnetState = GARNET_PURGE_VOLATILE;     return true;
    case kApplePurgeEmpty:       outGarnetState = GARNET_PURGE_EMPTY;        return true;
    default:                     outGarnetState = GARNET_PURGE_NONVOLATILE;  return false;
    }
}

constexpr uint32_t garnet_to_apple_purge_state(uint32_t garnetState) {
    switch (garnetState) {
    case GARNET_PURGE_NONVOLATILE:  return kApplePurgeNonVolatile;
    case GARNET_PURGE_VOLATILE:     return kApplePurgeVolatile;
    case GARNET_PURGE_EMPTY:        return kApplePurgeEmpty;
    case GARNET_PURGE_KEEP_CURRENT: return kApplePurgeKeepCurrent;
    default:                        return kApplePurgeNonVolatile;
    }
}

// IOAccelVidMemory offset of owning IOAccelResource2* (verified against IOAccelVidMemory::init).
constexpr uint32_t kVidMemResourceOffset = 0x38u;
// IOAccelDisplayPipe offsets of VRR timestamp buffer (+0x2b8) and async client port (+0x2c0).
constexpr uint32_t kDisplayPipeVrrBufOffset    = 0x2b8u;
constexpr uint32_t kDisplayPipeVrrClientOffset = 0x2c0u;

// 40-byte wire struct matching IOAccelDisplayPipe::reportVRRStampInfo (5 x uint64_t).
struct VrrStampWire {
    uint64_t lastVblNs;
    uint64_t vblPeriodNs;
    uint64_t minPeriodNs;
    uint64_t maxPeriodNs;
    uint64_t vblCount;
};
static_assert(sizeof(VrrStampWire) == 40u, "VrrStampWire must be 40 bytes");

inline bool pack_vrr_stamp_wire(const GarnetVrrStampSnapshot *snap,
                                uint64_t prevReportedNs,
                                VrrStampWire *out) {
    if (!snap || !out) return false;
    if (snap->version != GARNET_VRR_STAMP_VERSION) return false;
    if ((snap->flags & GARNET_VRR_FLAG_ACTIVE) == 0u) return false;
    if (snap->last_vbl_ns == 0ull || snap->last_vbl_ns == prevReportedNs) return false;
    out->lastVblNs   = snap->last_vbl_ns;
    out->vblPeriodNs = static_cast<uint64_t>(snap->vbl_period_us) * 1000ull;
    out->minPeriodNs = (snap->max_hz != 0u) ? (1000000000ull / static_cast<uint64_t>(snap->max_hz)) : 0ull;
    out->maxPeriodNs = (snap->min_hz != 0u) ? (1000000000ull / static_cast<uint64_t>(snap->min_hz)) : 0ull;
    out->vblCount    = snap->vbl_count;
    return true;
}

using DeclareAllocMemoryFn = void (*)(void *allocInfo, uint64_t bytes, int32_t pid, const char *desc);

inline uint32_t emit_driver_allocations(const GarnetAllocEntry *entries,
                                        uint32_t count,
                                        const GarnetAllocSummary *summary,
                                        void *allocInfo,
                                        DeclareAllocMemoryFn declareFn) {
    if (!allocInfo || !declareFn) return 0u;
    uint32_t emitted = 0u;
    if (entries) {
        for (uint32_t i = 0u; i < count; ++i) {
            const GarnetAllocEntry &e = entries[i];
            if (e.pid <= 0) continue;
            if (e.vram_bytes != 0ull) {
                declareFn(allocInfo, e.vram_bytes, e.pid, "Garnet VRAM");
                ++emitted;
            }
            if (e.gtt_bytes != 0ull) {
                declareFn(allocInfo, e.gtt_bytes, e.pid, "Garnet GTT");
                ++emitted;
            }
        }
    }
    if (summary) {
        if (summary->driver_vram_bytes != 0ull) {
            declareFn(allocInfo, summary->driver_vram_bytes, 0, "Garnet Driver VRAM");
            ++emitted;
        }
        if (summary->driver_gtt_bytes != 0ull) {
            declareFn(allocInfo, summary->driver_gtt_bytes, 0, "Garnet Driver GTT");
            ++emitted;
        }
    }
    return emitted;
}

// Append a null-terminated diagnostic line to IOAccelDisplayPipe::triage(char **buf, uint64_t *rem).
inline bool triage_append_line(char **bufPtr, uint64_t *remPtr, const char *text) {
    if (!bufPtr || !*bufPtr || !remPtr || *remPtr <= 1ull || !text || text[0] == '\0') {
        return false;
    }
    char *dst = *bufPtr;
    uint64_t rem = *remPtr;
    auto push = [&](const char *s) -> bool {
        while (*s != '\0') {
            if (rem <= 1ull) {
                *dst = '\0';
                *bufPtr = dst;
                *remPtr = rem;
                return false;
            }
            *dst++ = *s++;
            --rem;
        }
        return true;
    };
    const bool ok = push("\ngarnet: ") && push(text) && push("\n");
    *dst = '\0';
    *bufPtr = dst;
    *remPtr = rem;
    return ok;
}

inline const char *restart_ring_name(uint32_t ringKind) {
    switch (ringKind) {
    case GARNET_RESTART_RING_GFX:   return "GFX";
    case GARNET_RESTART_RING_KCQ:   return "KCQ";
    case GARNET_RESTART_RING_LATCH: return "LATCH";
    default:                        return "UNKNOWN";
    }
}

// Pure software-only accelerator sleep/wake state coordination (never blocks or touches HW).
struct AccelLifecycleState {
    volatile uint32_t suspended  { 0u };
    volatile uint64_t sleepEpoch { 0ull };
    volatile uint64_t wakeEpoch  { 0ull };
};

inline uint64_t accel_on_will_sleep(AccelLifecycleState *st) {
    if (!st) return 0ull;
    __atomic_store_n(&st->suspended, 1u, __ATOMIC_RELEASE);
    return __atomic_add_fetch(&st->sleepEpoch, 1ull, __ATOMIC_ACQ_REL);
}

inline uint64_t accel_on_did_wake(AccelLifecycleState *st) {
    if (!st) return 0ull;
    __atomic_store_n(&st->suspended, 0u, __ATOMIC_RELEASE);
    return __atomic_add_fetch(&st->wakeEpoch, 1ull, __ATOMIC_ACQ_REL);
}

// Pure software-only DisplayMachine mode-change epoch tracking (never takes fFbLock/leases).
struct DisplayMachineLifecycleState {
    volatile uint32_t inModeChange { 0u };
    volatile uint64_t modeEpoch    { 0ull };
};

inline uint64_t dm_on_mode_will_change(DisplayMachineLifecycleState *st) {
    if (!st) return 0ull;
    __atomic_store_n(&st->inModeChange, 1u, __ATOMIC_RELEASE);
    return __atomic_add_fetch(&st->modeEpoch, 1ull, __ATOMIC_ACQ_REL);
}

inline uint64_t dm_on_mode_did_change(DisplayMachineLifecycleState *st) {
    if (!st) return 0ull;
    __atomic_store_n(&st->inModeChange, 0u, __ATOMIC_RELEASE);
    return __atomic_add_fetch(&st->modeEpoch, 1ull, __ATOMIC_ACQ_REL);
}

} // namespace garnetaccel
