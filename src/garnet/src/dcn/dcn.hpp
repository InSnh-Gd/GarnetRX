// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#ifndef GARNET_DCN_HPP
#define GARNET_DCN_HPP

#include <stdint.h>
#include "dp_binding.h"

class GarnetDriver;
struct dcn41_dmub_cmd;

namespace amdgpu {
struct BringupContext;
}

namespace rdna4dal {
struct ClockSnapshot;
}

namespace rdna4dp {
struct AuxReader;
struct Bandwidth;
struct Snapshot;
struct Timing;
}

namespace rdna4dcn {

// Initialization, per-GPU teardown, and read-only raster attachment.
void attach(GarnetDriver *drv);
void detach(GarnetDriver *drv);
uint32_t bind(GarnetDriver *drv);
bool dcn_has_lit_otg_or_hpd(GarnetDriver *drv,
                            bool *anyLitOtgOut = nullptr,
                            uint32_t *hpdSenseMaskOut = nullptr);
bool ihEntry(uint32_t clientId, uint32_t srcId, uint32_t srcData0);
bool ihEntryForGpu(uint32_t gpuIdx, uint32_t clientId, uint32_t srcId, uint32_t srcData0);

uint32_t liveRaster(uint32_t *hActiveOut,
                    uint32_t *vActiveOut,
                    uint32_t *hTotalOut,
                    uint32_t *vTotalOut,
                    uint32_t *hFrontOut,
                    uint32_t *hSyncOut,
                    uint32_t *vFrontOut,
                    uint32_t *vSyncOut,
                    uint64_t *pixelClkHzOut);

// DisplayPort topology snapshot and link bandwidth preflight.
uint32_t dpBoundSnapshot(uint32_t dpInst,
                         uint32_t digInst,
                         uint32_t otgInst,
                         rdna4_bound_snapshot *snapOut,
                         uint64_t deadlineUs);
uint32_t dpConnectorSnapshot(uint32_t connectorIdx,
                             rdna4_dpcd_snapshot *snapOut,
                             uint64_t deadlineUs);
uint32_t dpSnapshot(uint32_t observedOtg,
                    rdna4dp::Snapshot *snapOut,
                    const rdna4dp::AuxReader *auxReader = nullptr);
uint32_t dpPreflight(uint32_t observedOtg,
                     const rdna4dp::Timing *modeTiming,
                     rdna4dp::Snapshot *srcSnapOut,
                     rdna4dp::Bandwidth *bwOut,
                     const rdna4dp::AuxReader *auxReader = nullptr);

// Diagnostic control verbs (allowlist-enforced).
uint32_t state(uint64_t verbArg, uint64_t *replyOut, unsigned replyCap);

// Primary framebuffer VBLANK and HPD interrupt controls.
struct HealedHpdEvent {
    uint8_t pin { 0u };
    bool    isShortPulse { false };
    bool    senseHigh { false };
};

struct HealedHpdBatch {
    HealedHpdEvent events[4] {};
    uint32_t       count { 0u };
    uint32_t       vblOtgMask { 0u };
};

bool primaryVblIrqSet(GarnetDriver *drv, uint32_t pipeIdx, bool enable);
bool secondaryVblIrqSet(GarnetDriver *drv, uint32_t pipeIdx, bool enable);
void primaryVblRecoverAckIfNeeded(uint32_t pipeIdx);
void primaryVblShutdown();
bool vupdateHealNeeded();
uint32_t healLatchedVupdateBeforeRelease(HealedHpdBatch *hpdOut = nullptr);
void dispatchHealedHpdEvents(const HealedHpdBatch &batch);

bool primaryHpdIrqSet(GarnetDriver *drv, uint32_t hpdPin, bool enable);
void primaryHpdRecoverAck(uint32_t hpdPin);
void primaryHpdRecoverAckAll();
void primaryHpdShutdown();
void s3ResetHwIrqCache(GarnetDriver *drv);

// DAL DMUB firmware handoff, FAMS2 routing, and clock snapshot bridge.
void handoffDalDmub(GarnetDriver *drv);
void dmubHandoffSuspend();
void dmubHandoffPrepareS3Resume();
void dmubHandoffShutdown();
bool dcn_dal_dmub_active();
bool dcn_dal_dmub_faulted();
uint8_t dcn_dal_dmub_fams2_ver();
void dcn_dal_dmub_note_fams2_armed(bool isArmed);
void dcn_fams2_set_flip_route(bool isActive, uint32_t primaryPipe, uint32_t phantomPipe);
uint32_t dcn_fams2_flip_route();
bool dcn_dal_clock_snapshot(rdna4dal::ClockSnapshot *snapOut);
bool dcn_dal_refresh_clock_snapshot(GarnetDriver *drv, rdna4dal::ClockSnapshot *snapOut);
int dcn_dal_dmub_submit_batch(const struct dcn41_dmub_cmd *cmdList,
                              uint32_t cmdCount,
                              uint32_t waitUs,
                              struct dcn41_dmub_cmd *replyOut = nullptr);

// VRR pacing, plane format inspection, display transition fences, and VBL sampling.
void vrrPacingConfigure(uint32_t otg,
                        uint32_t minHz,
                        uint32_t maxHz,
                        uint32_t vTotalMin,
                        uint32_t vTotalMax,
                        uint32_t nominalVTotal,
                        uint64_t pixelClockHz,
                        uint64_t hTotal);
void vrrPacingDisable();
void vrrPacingDisableForOtg(uint32_t otg);
void vrrPacingObserveVbl(uint32_t otg, uint64_t nowNs);
uint32_t planeFormatForOtg(uint32_t otg);
uint32_t primaryPlaneFormat();
void displayTransitionBegin();
void displayTransitionEnd();
bool displayTransitionBusy();

struct ScopedDisplayTransition {
    bool active { false };
    ScopedDisplayTransition() {
        displayTransitionBegin();
        active = true;
    }
    void release() {
        if (active) {
            displayTransitionEnd();
            active = false;
        }
    }
    ~ScopedDisplayTransition() { release(); }
    ScopedDisplayTransition(const ScopedDisplayTransition &) = delete;
    ScopedDisplayTransition &operator=(const ScopedDisplayTransition &) = delete;
};

bool vblSample(uint64_t *periodNsOut, uint64_t *delayNsOut, uint64_t *nowAbsOut);

// Read-only telemetry and DMUB command verbs.
uint32_t ddcRead(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubRing(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);
uint32_t scdcRead(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dispCensus(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);
uint32_t region4Read(uint64_t arg, uint64_t *out, unsigned outCount);

bool dmubCmdLatchedOn();
uint32_t dmubSend(uint64_t arg, uint64_t *out, unsigned outCount);
uint32_t dmubMode(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);
uint32_t dmubCtx(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap);

// Allowlist-audited hardware helpers for primary framebuffer and multi-display bringup.
uint32_t readSeg(uint32_t segIdx, uint32_t dwordOff);
bool writeSegAllowlisted(uint32_t segIdx, uint32_t dwordOff, uint32_t value, const char *auditTag);
bool writeAzaliaSeg2(uint32_t seg2Off, uint32_t value);
bool dmubSubmitRaw(GarnetDriver *drv, const uint32_t cmdWords[16]);
bool ddcEdidReadBlocks(GarnetDriver *drv, uint32_t lineIdx, uint8_t *edidBuf,
                       size_t maxBlocks, size_t *outLen, bool *outSegNack = nullptr);
bool ddcEdidRead(GarnetDriver *drv, uint32_t lineIdx, uint8_t edidBuf[256]);
bool scdcProbeLine(GarnetDriver *drv, uint32_t lineIdx, uint8_t *sinkVerOut);

bool multiDisplayLatchedOn();
bool dualDisplayLatchedOn();
void autoPreparePersistentSlots(GarnetDriver *drv);
void autoBringupSecondary(GarnetDriver *drv);
void autoSecondaryOnHpd(GarnetDriver *drv, uint32_t hpdPin, bool senseActive, bool isShortPulse);
void autoSecondarySuspendForS3(GarnetDriver *drv);
void autoSecondaryPrepareShutdown(GarnetDriver *drv, bool mmioOk);
void autoSecondaryResumeFromS3(GarnetDriver *drv);
void autoSecondaryOnPrimaryDpmsUnblank(GarnetDriver *drv);
bool autoSecondaryIsActive();
bool autoSecondaryScanoutLit();
uint32_t autoSecondaryOwnedHpdMask();
void autoSecondaryOwnedResourceMasks(uint32_t *hpdMask,
                                     uint32_t *digMask,
                                     uint32_t *linkMask,
                                     uint32_t *otgMask);
void autoSecondaryShutdown();

} // namespace rdna4dcn

#endif // GARNET_DCN_HPP
