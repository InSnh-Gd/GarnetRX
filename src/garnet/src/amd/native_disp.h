// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp.h: Kernel display-pipe runtime declarations, display transaction
// lease interface, and GarnetMetalOps hook entry points.

#pragma once

#include <stddef.h>
#include <stdint.h>

class IOService;

namespace rdna4displaytxn {
bool begin(uint32_t kind, uint64_t expectedFbEntryID, uint64_t *token);
bool begin_fast(bool ackPriority, uint64_t *token, uint64_t expectedFbEntryID = 0u);
void end(uint64_t token);
bool held(void);
bool held_for(uint64_t expectedFbEntryID);
bool covers(uint32_t kind, uint64_t expectedFbEntryID);
void exclusive_wait(bool enter);
} // namespace rdna4displaytxn

// Display latch (default ON unless garnet-metal-disp=0).
bool     rdna4disp_latched_on(void);
void     rdna4disp_latch_boot_args(void);
uint32_t rdna4disp_fact_bits(void);
uint32_t garnetmetal_factory_mask_now(void);

// GarnetMetalOps runtime display-pipe and resource hooks.
int      rdna4disp_hook(void *ctx, uint32_t cls, uint32_t slot, void *self,
                        const uint64_t *args, uint32_t nargs, uint64_t *ret);
void    *rdna4disp_pci_device(void *ctx);
void     rdna4disp_on_trace(uint32_t event, uint64_t a, uint64_t b);
int      rdna4disp_res62(void *self, const uint64_t *args, uint32_t nargs, uint64_t *ret);

// Lifecycle, pre-register birth-arming, and auto-disarm hooks.
uint32_t rdna4disp_birth_arm(IOService *accel, uint64_t out[13],
                             uint32_t *failStep = nullptr, uint32_t *outPipes = nullptr);
void     rdna4disp_on_ws_client_closed(bool closingIsWsSession);
void     rdna4disp_on_hung_latched(void);
void     rdna4disp_on_mode_change(void);
void     rdna4disp_on_dm_mode_change(bool willChange, uint64_t epoch);
void     rdna4disp_note_swap_copy(void *srcRes, void *dstRes);
size_t   rdna4disp_format_triage(void *pipe, char *outText, size_t outCap);
void     rdna4disp_on_primary_modeset(bool restoreHw = true);
void     rdna4disp_on_secondary_dpms_off(uint32_t displayIndex);
void     rdna4disp_on_secondary_teardown(uint32_t displayIndex, bool drainedOk);
void     rdna4disp_on_unlink(void);
void     rdna4disp_shutdown(void);

// State queries, VBL wakeup, scanout-retire wait, and pipe refresh helpers.
bool     rdna4disp_refresh_pipes(void);
void     rdna4disp_refresh_pipes_async(void);
bool     rdna4disp_pipe_adopted(void);
bool     rdna4disp_is_armed(void);
bool     rdna4disp_ws_rearm_pending(void);
void     rdna4disp_notify_vbl(uint32_t otg);
bool     rdna4disp_bo_wait_scanout_retire(const void *boToken, uint64_t timeoutNs);

struct Rdna4DispFlipCounters {
    uint64_t vramFlips;
    uint64_t vramSameBo;
    uint64_t vramHeldBusy;
    uint64_t txnWaits;
    uint64_t txnTimeouts;
    uint64_t boRetired;
    uint64_t boQuarantined;
    uint64_t scanoutWriteWaits;
    uint64_t scanoutWriteTimeouts;
    uint64_t scanoutWriteHazard;
};
void     rdna4disp_flip_counters(Rdna4DispFlipCounters *out);
