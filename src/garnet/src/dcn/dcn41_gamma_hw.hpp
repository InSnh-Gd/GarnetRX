// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// dcn41_gamma_hw.hpp: Narrow C++17 hardware facade for DCN 4.1 MPCC_OGAM
// (1D PWL LUT) and CM_POST_CSC (3x4 S3.13 color matrix) programming.
//
// Design invariants:
// - Fixed-point integer arithmetic only.
// - Programs inactive RAM bank (RAMA vs RAMB) and flips MPCC_OGAM_SELECT /
//   CM_POST_CSC_MODE atomically on hardware VUpdate (zero tearing, zero busy-wait).
// - Zero fbLock acquisition; uses its own dedicated lock when in kernel.
// - Strict HDR10 PQ lock guard: refuses SDR OGAM/CSC writes while HDR10 is active.
// - Works under both AuxKC and GARNET_BOOTKC_LATEBIND=1 BootKC builds (zero SysKC imports).

#ifndef GARNET_DCN41_GAMMA_HW_HPP
#define GARNET_DCN41_GAMMA_HW_HPP

#include <stdbool.h>
#include <stdint.h>

#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include "dcn41_gamma_pure.h"

#ifdef KERNEL
struct _IOLock;
typedef struct _IOLock IOLock;
#endif

namespace garnet {
namespace dcn {

struct GammaMmioOps {
    uint32_t (*read32)(void *ctx, uint32_t segIdx, uint32_t regOff);
    bool (*write32)(void *ctx, uint32_t segIdx, uint32_t regOff, uint32_t val);
    void *ctx;
};

class DisplayGammaController {
public:
    DisplayGammaController() = default;

    // Bind explicit MMIO callbacks (used by unit tests or custom hardware adapters).
    // Passing nullptr for read32/write32 restores the default DCN 4.1 kernel MMIO backend.
    void setMmioOps(const GammaMmioOps &ops);

    // Program MPCC_OGAM from macOS IOFramebuffer::setGammaTable arguments.
    // syncToVbl is honored natively via DCN double-buffered RAMA/RAMB VUpdate latching.
    dcn41_gamma_status_t applyGammaTable(uint32_t pipe,
                                         uint32_t channelCount,
                                         uint32_t dataCount,
                                         uint32_t dataWidth,
                                         const void *data,
                                         bool syncToVbl = true);

    // Program MPCC_OGAM from macOS IOFramebuffer::setCLUTWithEntries (256 x 16-bit RGB).
    dcn41_gamma_status_t applyClut(uint32_t pipe,
                                   const dcn41_clut_entry_t *entries,
                                   uint32_t entryCount);

    // Program CM_POST_CSC 3x4 color matrix (Q16.16 signed input -> S3.13 hardware).
    dcn41_gamma_status_t applyPostCsc(uint32_t pipe,
                                      const dcn41_csc_matrix_q16_t *matrix);

    // Toggle HDR10 PQ lock guard for a pipe.
    // Entering HDR10 forces CM_POST_CSC to BYPASS and applies either MPCC_OGAM BYPASS
    // (at 203 nits) or the configured PQ-domain SDR reference-white scale LUT while
    // preserving the SDR snapshot; leaving HDR10 restores the SDR LUT/CSC if valid.
    dcn41_gamma_status_t setHdr10Active(uint32_t pipe, bool hdr10Active);

    // Update HDR10 SDR reference white (80..1000 nits; 0/203 = BYPASS) and panel peak
    // ceiling across lead + optional 2:1 ODM partner pipes. Programs hardware immediately
    // only while HDR10 is active on each pipe; leaves SDR gamma untouched.
    dcn41_gamma_status_t setHdr10RefWhiteForPipes(const uint32_t *pipes,
                                                  uint32_t pipeCount,
                                                  uint32_t refWhiteNits,
                                                  uint32_t peakNits = 0u,
                                                  bool applyHwNow = true);

    // Toggle fixed HDR10 linear-FP16 pipeline (CM_HDR_MULT refWhite scale +
    // CM_POST_CSC Rec.2020 gamut + MPCC_OGAM ST.2084 PQ OETF) across one or more pipes
    // (including 2:1 ODM partner pipes). Requires HDR10 active on the primary pipe;
    // disabling restores CM_HDR_MULT=1.0 and PQ scale/BYPASS (for wire-format PQ 'l10r') or SDR state.
    dcn41_gamma_status_t setHdr10Fp16Mode(const uint32_t *pipes,
                                          uint32_t pipeCount,
                                          bool enable,
                                          dcn41_hdr_gamut_t gamut = DCN41_HDR_GAMUT_P3_TO_BT2020);
    dcn41_gamma_status_t setHdr10Fp16Active(uint32_t pipe,
                                            bool enable,
                                            dcn41_hdr_gamut_t gamut = DCN41_HDR_GAMUT_P3_TO_BT2020);

    // HPD reconnect: force MPCC_OGAM/CM_POST_CSC to BYPASS, then re-apply the last
    // non-black SDR LUT/CSC when available. HDR10 lock is preserved and an all-zero
    // fade-to-black table is never replayed.
    dcn41_gamma_status_t resetForHpdReconnect(uint32_t pipe);

    // S3 suspend / resume lifecycle: quiesce blocks MMIO without discarding snapshots;
    // restorePipeAfterResume replays the last valid non-black SDR LUT/CSC and otherwise
    // leaves the pipe in BYPASS.
    void quiesceForS3(uint32_t pipe);
    void quiesceAllForS3();
    dcn41_gamma_status_t restorePipeAfterResume(uint32_t pipe);

    // 2:1 ODM multi-pipe mirroring helpers (apply to lead + partner pipe symmetrically,
    // and reset a retired partner pipe cleanly back to BYPASS when leaving 2:1 ODM).
    dcn41_gamma_status_t applyGammaTableForPipes(const uint32_t *pipes,
                                                 uint32_t pipeCount,
                                                 uint32_t channelCount,
                                                 uint32_t dataCount,
                                                 uint32_t dataWidth,
                                                 const void *data,
                                                 bool syncToVbl = true);
    dcn41_gamma_status_t applyClutForPipes(const uint32_t *pipes,
                                           uint32_t pipeCount,
                                           const dcn41_clut_entry_t *entries,
                                           uint32_t entryCount);
    // Validate and stage a deferred SDR LUT/CLUT snapshot across pipes without MMIO
    // (used during HDR10 or WSAA Defer so the latest ColorSync/Night Shift curve replays on exit).
    dcn41_gamma_status_t stageDeferredSdrGammaForPipes(const uint32_t *pipes,
                                                       uint32_t pipeCount,
                                                       uint32_t channelCount,
                                                       uint32_t dataCount,
                                                       uint32_t dataWidth,
                                                       const void *data);
    dcn41_gamma_status_t stageDeferredSdrClutForPipes(const uint32_t *pipes,
                                                      uint32_t pipeCount,
                                                      const dcn41_clut_entry_t *entries,
                                                      uint32_t entryCount);
    dcn41_gamma_status_t setHdr10ActiveForPipes(const uint32_t *pipes,
                                                uint32_t pipeCount,
                                                bool hdr10Active);
    dcn41_gamma_status_t syncTransitionForPipes(const uint32_t *pipes,
                                                uint32_t pipeCount,
                                                bool reconnect);
    dcn41_gamma_status_t releaseOdmPartner(uint32_t partnerPipe);

    // Read a snapshot of pipe state (metadata + counters + active bank).
    bool getPipeState(uint32_t pipe, dcn41_gamma_pipe_state_t *outState) const;
    // Lightweight zero-stack HDR10 state query for kernel flip paths.
    bool getHdr10Flags(uint32_t pipe, bool *outHdr10Active, bool *outHdr10Fp16Active) const;

private:
    void lock() const;
    void unlock() const;

    bool hasMmioLocked() const;
    uint32_t rd32Locked(uint32_t segIdx, uint32_t regOff) const;
    bool wr32Locked(uint32_t segIdx, uint32_t regOff, uint32_t val) const;

    dcn41_gamma_status_t programOgamLocked(uint32_t pipe, const dcn41_gamma_pwl_t &pwl);
    dcn41_gamma_status_t programCscLocked(uint32_t pipe, const dcn41_csc_encoded_t &csc);
    dcn41_gamma_status_t programHdrMultLocked(uint32_t pipe, uint32_t multE6m12, bool clearCmBypass);
    dcn41_gamma_status_t programHdr10PqScaleLocked(uint32_t pipe);
    dcn41_gamma_status_t programHdr10Fp16Locked(uint32_t pipe, dcn41_hdr_gamut_t gamut);
    dcn41_gamma_status_t forceBypassLocked(uint32_t pipe);

    GammaMmioOps fMmio { nullptr, nullptr, nullptr };
    dcn41_gamma_pipe_state_t fPipes[DCN41_GAMMA_MAX_PIPES] {};
    dcn41_gamma_pwl_t fScratchPwl {};
    dcn41_csc_encoded_t fScratchCsc {};
#ifdef KERNEL
    mutable IOLock *fLock { nullptr };
#endif
};

// Shared process/kext-wide singleton (trivially zero-initialized, zero static destructors).
DisplayGammaController &sharedDisplayGammaController();

}  // namespace dcn
}  // namespace garnet

#endif  // GARNET_DCN41_GAMMA_HW_HPP
