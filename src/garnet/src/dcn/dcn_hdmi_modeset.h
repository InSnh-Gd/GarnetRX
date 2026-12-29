// dcn_hdmi_modeset.h: Kernel interface for DCN 4.01 HDMI 2.0 TMDS & HDMI 2.1 FRL
// runtime refresh-rate switching, SCDC scrambling/FRL training, CTA-861 AVI/HDR10
// InfoFrame updates, and rollback.
#pragma once

#include <stdint.h>

#include "dcn_hdmi_modeset_pure.h"

class GarnetDriver;

namespace rdna4dcn {

// Default-ON boot-arg latch for HDMI 2.1 FRL modeset (garnet-hdmi-frl=0 disables FRL).
bool hdmiFrlLatchedOn();

// Default-ON boot-arg latch for HDMI TMDS YCbCr 4:2:0 (garnet-hdmi-y420=0 disables Y420).
bool hdmiY420LatchedOn();

// Probe VESA DP++ dual-mode adapter at I2C slave 0x40 (offsets 0x00..0x20) on `lineIdx`.
// On Type-2 adapters with TMDS_OEN disabled (0x20 bit 0 == 1), enables TMDS output buffer
// with readback verification. Returns true when a passive DP++ adapter is detected (or
// assumed as legacy Type-1 fallback when `isDpFallback` is true and 0x40 NACKed).
bool probeDpDualModeLine(GarnetDriver *drv, uint32_t lineIdx, bool isDpFallback,
                         rdna4dppp::DpDualModeCaps *out);

// Default-ON boot-arg latch for HDMI 2.1 HF-VSIF ALLM signaling (garnet-hdmi-allm=0 disables).
bool hdmiAllmEnabled();

// True only when the runtime HPO HDMI 2.1 FRL PHY backend is wired and ready to train links.
bool hdmiFrlPhyReady();

// True when the output on `dig` may use FRL now: FRL is on and no other display holds the ASIC's
// only FRL encoder. Takes no lock, so callers may hold framebuffer or display-nub locks.
bool hdmiFrlAllowedFor(uint32_t dig);

// Opt-in diagnostic HDMI DSC BPP override from garnet-hdmi-force-dsc=1 / garnet-hdmi-dsc-bpp=<bpp_x16>.
// Returns 0 for normal automatic selection, kHdmiDscForceAutoBpp for auto ladder, or validated bpp*16.
uint16_t hdmiDscForcedBppX16();

// Plan an HDMI 2.0 TMDS or HDMI 2.1 FRL mode using pure-integer bandwidth checks.
// `dig` is the output's DIG; it gets no FRL plan while another display holds the FRL encoder.
rdna4hdmi::HdmiModePlan planHdmiRuntimeMode(uint32_t dig,
                                            const rdna4edidmodes::DetailedTiming &target,
                                            const rdna4hdmiauto::HdmiSinkCaps &caps,
                                            const rdna4hdmiauto::ScdcProbe &scdc,
                                            uint8_t bpc,
                                            bool hdr10,
                                            uint16_t dscBppX16 = 0u,
                                            bool allowSdrBpcFallback = false,
                                            bool allowDualDsc = false,
                                            uint32_t singlePipeMaxClkKhz = 0u);

// Pre-flight DISPCLK/DPPCLK floors for a planned HDMI mode switch BEFORE shrinking
// primary DET or tearing down a live secondary plane.
bool preflightHdmiSwitchClocks(GarnetDriver *owner,
                               uint32_t otg,
                               const rdna4hdmi::HdmiModePlan &plan,
                               const rdna4hdmi::HdmiPriorLink &prior,
                               bool coldStart = false);

// Execute a runtime HDMI refresh-rate / transport switch (or cold-start secondary bringup
// when coldStart=true) on bound DCN 4.01 hardware, with automatic rollback on failure.
rdna4hdmi::HdmiSwitchResult switchHdmiRefreshRate(GarnetDriver *owner,
                                                  const rdna4hdmi::HdmiRoute &route,
                                                  const rdna4edidmodes::DetailedTiming &target,
                                                  const rdna4hdmi::HdmiModePlan &plan,
                                                  const rdna4hdmi::HdmiPriorLink &prior,
                                                  const rdna4hdmi::AviInfoParams &avi,
                                                  const rdna4modeset::HdrMeta *hdrMeta = nullptr,
                                                  bool coldStart = false);

// Return the sink of a secondary FRL head, whose link is already off, to TMDS.
void clearHdmiSinkFrlForShutdown(GarnetDriver *owner, uint32_t ddcLine);

// Cleanly exit primary HDMI 2.1 HPO FRL and clear sink SCDC Config_1 / TMDS_Config on
// S5 shutdown/warm restart so BIOS/OpenCore UEFI GOP does not hit a black screen.
bool quiesceHdmiFrlForShutdown(GarnetDriver *owner,
                               const rdna4hdmi::HdmiRoute &route,
                               bool odmCombined = false,
                               uint32_t partnerPipe = rdna4modeset::kNoPartnerPipe);

} // namespace rdna4dcn
