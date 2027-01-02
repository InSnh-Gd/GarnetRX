// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_display_pipe.h: Unified GarnetDisplayPipe flip, VBL sampling, and dynamic
// BPP DML 2.1 planning declarations for DCN 4.01.
#pragma once

#include <stdint.h>

#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"

namespace rdna4dcn {

bool vblSampleForOtg(uint32_t otg,
                     uint64_t fallbackPixClkHz,
                     uint64_t *periodNsOut,
                     uint64_t *delayNsOut,
                     uint64_t *nowAbsOut);
void vblInvalidateOtg(uint32_t otg);

struct DispPipeHwInfo {
    bool     ready           { false };
    bool     transitionBusy  { false };
    bool     hdr10Active     { false };
    bool     fp16DmlReady    { false };
    bool     tiledDmlReady   { false };
    bool     tiledAllowed    { false };
    bool     dccDmlReady     { false };
    bool     dccAllowed      { false };
    bool     vblArmed        { false };
    uint8_t  dmlSlotMask     { 0u };
    uint32_t otg             { 0u };
    uint32_t nHubps          { 0u };
    uint32_t hubps[4]        {};
    uint32_t width           { 0u };
    uint32_t height          { 0u };
    uint32_t pitchPx         { 0u };
    uint32_t fmt             { 0u };
    uint32_t fallbackFmt     { 0u };
    uint32_t sw              { 0u };
    bool     dcc             { false };
    uint64_t scanoutLo       { 0ull };
    uint64_t scanoutHi       { 0ull };
    uint64_t fallbackMc      { 0ull };
    uint64_t fallbackBytes   { 0ull };
    uint32_t fallbackPitchPx { 0u };
    uint64_t currentMc       { 0ull };
};

struct PipeSurfaceDmlSnap {
    bool                     valid      { false };
    uint8_t                  bpp        { 4u };
    uint8_t                  swizzle    { 0u };
    bool                     dcc        { false };
    uint32_t                 hubpCount  { 0u };
    rdna4dml::PipeHubpRegs   hubpRegs[2] {};
    rdna4det::HubpTtuTiming  ttu[2]     {};
    rdna4dml::PipeMcacheRegs mcache[2]  {};
};

bool dispTiledScanoutEnabled();
bool dispDccScanoutEnabled();
// Per-OTG serialization for OTG_MASTER_UPDATE_LOCK between concurrent flips and HW cursor updates.
// Always acquired outside disp_pipe_lock() and gamma controller locks.
bool dispOtgUpdateLock(uint32_t otg);
void dispOtgUpdateUnlock(uint32_t otg);
struct ScopedOtgUpdateLock {
    uint32_t otg;
    bool     locked;
    explicit ScopedOtgUpdateLock(uint32_t o, bool acquire = true)
        : otg(o), locked(acquire && o < 4u && dispOtgUpdateLock(o)) {}
    void release() {
        if (locked) {
            dispOtgUpdateUnlock(otg);
            locked = false;
        }
    }
    ~ScopedOtgUpdateLock() { release(); }
    ScopedOtgUpdateLock(const ScopedOtgUpdateLock &) = delete;
    ScopedOtgUpdateLock &operator=(const ScopedOtgUpdateLock &) = delete;
};
bool dispQueryPipeHw(uint32_t dispIdx, DispPipeHwInfo *out);
bool dispProgramFlip(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                     uint32_t nHubps, uint64_t targetMc, bool isPrimary,
                     uint32_t pitchPx = 0u, bool isRestore = false,
                     uint32_t targetCnvcFmt = 0u, bool swapRb = false,
                     bool hdr10Fp16 = false, uint32_t targetSwizzle = 0u,
                     bool targetDcc = false, uint32_t targetVmid = 0u);
bool dispPollFlipStatusMulti(const uint32_t *hubps, uint32_t nHubps, uint64_t expectedMc,
                             bool *outLatched, uint64_t *outEarliestMc,
                             uint64_t *outEarliestMcs = nullptr, uint32_t *outEarliestCount = nullptr);
bool dispPollFlipStatus(uint32_t hubp, uint64_t expectedMc,
                        bool *outLatched, uint64_t *outEarliestMc);
bool dispProgramVmidFlip(uint32_t otg, const uint32_t *hubps, uint32_t nHubps,
                         uint64_t targetAddr, uint32_t vmid);
bool dispReadHubpUnderflow(uint32_t hubp, uint32_t *outSticky, bool clearSticky = false);

struct DispHubpVmSaved {
    bool     valid      { false };
    uint32_t sysAperLow { 0u };
    uint32_t sysAperHi  { 0u };
    uint32_t l1TlbCntl  { 0u };
    uint32_t vmpgConfig { 0u };
};

void dispSetVmSystemAperture(uint64_t sysLowAddr, uint64_t sysHighAddr);
bool dispProgramDcnVmContext15(uint64_t rootWalkerPa, uint64_t startPfn, uint64_t endPfn,
                               uint32_t depth, uint32_t blockSizeMinus9, bool enable);
bool dispProgramHubpVmRegs(const uint32_t *hubps, uint32_t nHubps,
                           uint64_t sysLowAddr, uint64_t sysHighAddr,
                           bool programVmpg, uint8_t bigkFragSize,
                           DispHubpVmSaved *savedOut = nullptr);
bool dispRestoreHubpVmRegs(const uint32_t *hubps, uint32_t nHubps,
                           const DispHubpVmSaved *saved);
bool dispReadDcnVmFault(uint32_t *outStatus, uint64_t *outAddr, bool clearStatus = false);
void dispSetVramFlipOwned(bool owned);
bool dispSampleOtgFrameCount(uint32_t otg, uint32_t *frameCountOut);
bool dispSamplePrimaryFrameCount(uint32_t *frameCountOut);

// Dynamic 4-BPP <-> 8-BPP, SW_LINEAR <-> SW_64KB_2D, and GFX12 Inline DCC DML 2.1 planner.
// Must be called strictly outside flipLock, DisplayPipe pipe lock, fFbLock, and display leases.
bool     dispEnsurePipeBppDml(uint32_t dispIdx, uint8_t targetBpp, uint32_t pitchPixels,
                              uint8_t targetSwizzle = 0u, bool targetDcc = false);
uint8_t  dispQueryPipeBppDml(uint32_t dispIdx);
uint8_t  dispQueryPipeSwizzleDml(uint32_t dispIdx);
bool     dispQueryPipeDccDml(uint32_t dispIdx);
uint8_t  dispQueryPipeDmlSlotMask(uint32_t dispIdx);
bool     dispPipeBppDmlPending();
bool     dispFetchPipeSurfaceDml(uint32_t dispIdx, uint8_t bpp, uint8_t swizzle,
                                 PipeSurfaceDmlSnap *out, bool dcc = false);
void     dispResetPipeBppDml(uint32_t dispIdx);

} // namespace rdna4dcn
