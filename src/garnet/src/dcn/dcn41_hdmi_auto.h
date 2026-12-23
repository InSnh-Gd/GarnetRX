// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdmi_auto.h: Automatic AtomBIOS-routed secondary DP/HDMI display
// bringup, HPD hotplug, and S3 lifecycle declarations.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "GarnetDisplayOps.h"
#include "agdc_types.h"
#include "dcn41_hdmi_auto_pure.h"

class GarnetDriver;

namespace rdna4modeset {
struct HdrMeta;
}

namespace rdna4dcn {

struct SecondarySlotLinkInfo {
	bool                     isDp { false };
	bool                     isHdmiMode { false };
	uint8_t                  linkBpc { 8u };
	bool                     hdrActive { false };
	uint8_t                  dig { 0u };
	uint8_t                  link { 0u };
	uint8_t                  hpd { 0u };
	uint8_t                  ddcLine { 0u };
	uint8_t                  auxLine { 0u };
	uint8_t                  trainedLinkRate { 0u };
	bool                     odmCombined { false };
	uint32_t                 partnerPipe { 0xFFFFFFFFu };
	uint32_t                 maxDispClkKhz { 0u };
	uint32_t                 maxDppClkKhz { 0u };
	rdna4aux::DpcdCaps       dpcd {};
	rdna4hdmiauto::HdmiSinkCaps hdmiCaps {};
	rdna4hdmiauto::ScdcProbe scdc {};
	const uint8_t           *fullEdid { nullptr };
	size_t                   fullEdidLen { 0u };
};

void autoPreparePersistentSlots(GarnetDriver *owner);
void autoBringupSecondary(GarnetDriver *owner);
void autoSecondaryOnHpd(GarnetDriver *owner, uint32_t hpd, bool senseHigh, bool isShortPulse);
void autoSecondarySuspendForS3(GarnetDriver *owner);
void autoSecondaryPrepareShutdown(GarnetDriver *owner, bool mmioOk);
void autoSecondaryResumeFromS3(GarnetDriver *owner);
void autoSecondaryOnPrimaryDpmsUnblank(GarnetDriver *owner);
bool autoSecondaryIsActive();
bool autoSecondaryScanoutLit();
bool autoSecondaryBeforePlaneUnblank(GarnetDriver *owner, uint32_t displayIndex);
void autoSecondaryOnPlanePowerDone(GarnetDriver *owner, uint32_t displayIndex,
                                   bool powerOn, bool flipsRetired, bool hwOk);
uint32_t autoSecondaryOwnedHpdMask();
void autoSecondaryOwnedResourceMasks(uint32_t *hpdMask,
                                     uint32_t *digMask,
                                     uint32_t *linkMask,
                                     uint32_t *otgMask);
void autoSecondaryResetStop();
void autoSecondaryShutdown();
bool querySecondaryAgdcPortState(uint32_t displayIndex, rdna4_agdc_port_state *out);
bool secondary_link_encoder_flags(uint32_t displayIndex, bool *outIsHpo, bool *outIsFrl);
bool querySecondarySlotLinkInfo(uint32_t displayIndex, SecondarySlotLinkInfo *out);
bool secondaryCanUseDualDsc(uint32_t displayIndex);
bool autoSecondarySwitchMode(GarnetDriver *owner,
                             uint32_t displayIndex,
                             const rdna4edidmodes::DetailedTiming &target,
                             int32_t depth,
                             bool wantHdr10,
                             uint8_t linkBpcCap,
                             const uint8_t *edid,
                             size_t edidLen,
                             uint8_t *outLinkBpc,
                             bool *outHdrActive,
                             GarnetDispSnap *outSnap,
                             uint32_t *outHTotal,
                             uint32_t *outVTotal,
                             const rdna4modeset::HdrMeta *hdrMetaOverride = nullptr);
bool autoSecondarySyncHdrMeta(GarnetDriver *owner,
                              uint32_t displayIndex,
                              bool wantHdr10,
                              const rdna4modeset::HdrMeta &hdrMeta,
                              bool *outHdrActive);
bool autoSecondaryApplyHdrRefWhite(GarnetDriver *owner,
                                   uint32_t displayIndex,
                                   uint32_t effNits,
                                   uint32_t peakNits);

} // namespace rdna4dcn
