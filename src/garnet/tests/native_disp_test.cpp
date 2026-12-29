// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Behavioral host tests for the IOAccelDisplayPipe runtime pure helpers and
// template flows (native_disp_pure.h, native_disp_flow.h): adopt/arm birth
// sequence, slots 267/277/278/279 dispatch, resource slot 62 (0xC0),
// PCI admission, VBL stamping, MdCache lifecycle, mode-change exemption,
// reload tolerance, hang quarantine, and withdraw cleanup.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "GarnetMetalOps.h"
#include "amd/native_disp_flow.h"
#include "amd/native_disp_pure.h"

namespace {

using namespace rdna4disp;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

struct FakeKmem {
    struct Region {
        uint64_t base;
        std::vector<uint8_t> data;
    };
    std::vector<Region> regions;

    uint64_t alloc(uint64_t base, size_t len) {
        regions.push_back(Region{ base, std::vector<uint8_t>(len, 0u) });
        return base;
    }

    uint8_t *locate(uint64_t addr, size_t n) {
        for (auto &r : regions) {
            if (addr >= r.base && addr + n <= r.base + r.data.size()) {
                return r.data.data() + (addr - r.base);
            }
        }
        return nullptr;
    }

    template <typename T>
    bool rd(uint64_t a, T *o) {
        uint8_t *p = locate(a, sizeof(T));
        if (!p || !o) return false;
        std::memcpy(o, p, sizeof(T));
        return true;
    }

    template <typename T>
    bool wr(uint64_t a, T v) {
        uint8_t *p = locate(a, sizeof(T));
        if (!p) return false;
        std::memcpy(p, &v, sizeof(T));
        return true;
    }
};

struct MockEnv {
    FakeKmem mem {};
    bool latchOn = true;
    uint32_t factBits = 0u;
    bool isArmed = false;
    bool isHung = false;
    bool transitionBusy = false;
    uint32_t primaryPlaneFmt = kPlaneFmtARGB8888;
    bool syncFlipRelease = true;
    bool dispFlipOwned = false;
    bool hasAccel = true;
    bool adoptBusy = false;
    bool requestProbeOk = true;
    bool publishCapsOk = true;
    bool probeInstallsPipe = true;
    bool probeNullPipe = false;
    bool vblEnabled = true;
    bool vblSampleOk = true;
    uint64_t vblPeriodNs = 16666667ull;
    uint64_t vblDelayNs = 1000000ull;
    uint64_t nowNs = 1000000000ull;
    uint64_t nowAbs = 1000000000ull;
    int32_t callerPid = 214;

    uint64_t accelAddr  = 0xFFFFFF8000100000ull;
    uint64_t dmAddr     = 0xFFFFFF8000110000ull;
    uint64_t emAddr     = 0xFFFFFF8000120000ull;
    uint64_t pipeAddr   = 0xFFFFFF8000130000ull;
    uint64_t pipe2Addr  = 0xFFFFFF8000138000ull;
    uint64_t fbAddr     = 0xFFFFFF8000140000ull;
    uint64_t fb2Addr    = 0xFFFFFF8000148000ull;
    uint64_t txnAddr    = 0xFFFFFF8000150000ull;
    uint64_t txn2Addr   = 0xFFFFFF8000154000ull;
    uint64_t planesAddr = 0xFFFFFF8000158000ull;
    uint64_t surfAddr   = 0xFFFFFF8000160000ull;
    uint64_t resAddr    = 0xFFFFFF8000170000ull;
    uint64_t dcAddr     = 0xFFFFFF8000178000ull;
    uint64_t smAddr     = 0xFFFFFF8000180000ull;
    uint64_t mdAddr     = 0xFFFFFF8000190000ull;
    uint64_t srcAddr    = 0xFFFFFF8000200000ull;

    uint64_t pipes[kMaxPipes] {};
    uint32_t nPipes = 0u;
    PipeFbMap pipeMap {};
    PipeFbMap probedMap {};
    bool secondaryPublished = false;
    bool probeInstallsSecondPipe = false;
    bool probeDupFb = false;
    bool probeStaleLinks = false;
    uint32_t staleLinksRetriesLeft = 0u;
    uint32_t hangOnRetryCount = 0u;
    uint32_t adoptRetryWaits = 0u;
    uint32_t adoptRetryNotes = 0u;
    uint32_t lastAdoptRetryCount = 0u;
    uint32_t lastAdoptRetryVerdict = 0u;
    uint64_t vblPeriodNs2 = 8333333ull; // 120 Hz secondary pipe
    uint64_t vblDelayNs2 = 500000ull;
    uint8_t standinBuf[kMaxPipes][kObjSize] {};
    uint8_t scratchBuf[kScratchBytes] {};
    uint8_t consoleBuf[64 * 8 * 4] {};
    uint8_t secBuf[64 * 8 * 4] {};
    uint32_t consoleW = 64u, consoleH = 8u, consoleStride = 64u * 4u;
    uint64_t consoleWrites = 0ull;
    uint64_t secWrites = 0ull;

    CrashGuard guardSt {};
    WsRearmState wsRearmSt {};
    ReloadWin reloadSt {};
    ModeChangeWin mcSt {};
    Ival ivlSt {};
    MdCache mdcSt {};

    std::unordered_map<uint64_t, const char *> classNames;
    uint32_t mdPrepareCount = 0u;
    uint32_t mdUnprepareCount = 0u;
    uint32_t requestProbeCalls = 0u;
    uint32_t publishCapsCalls = 0u;
    uint32_t armWrites = 0u;
    uint32_t disarms = 0u;
    uint32_t softDisarms = 0u;
    uint32_t clearPipesActiveCalls = 0u;
    uint32_t resetWsaaDeferCalls = 0u;
    uint32_t accelUnavailCalls = 0u;
    uint32_t wsRearmNotes = 0u;
    uint32_t autoDisarms = 0u;
    uint32_t lastAutoCause = 0u;
    const char *publishedAutoCause = nullptr;
    uint32_t vblWroteCount = 0u;
    uint32_t lastPerfReason = 0u;
    uint32_t nullPipeNotes = 0u;
    uint32_t forgotPipes = 0u;
    uint32_t modeChangeExempts = 0u;
    uint32_t reloadEvents = 0u;
    Res62Plan lastRes62Plan {};
    bool capsPublished = false;
    bool adopted = false;

    // Mock zero-copy VRAM flip state
    PipeFlipTable flipTable {};
    std::unordered_map<uint64_t, ScanoutBoFlow> boByRes;
    std::unordered_map<uint64_t, int32_t> boRefs;
    std::unordered_map<uint64_t, uint32_t> boLeakCount;
    uint32_t boPrepareCalls = 0u;
    uint32_t boPageoffCalls = 0u;
    uint32_t boReleaseCalls = 0u;
    bool prepareProducerBusy = false;
    bool boGpuDirty = false;
    DispPipeHwFlow hwByDisp[4] {};
    bool pollFlipOk = true;
    bool hwFlipLatched[4] = { true, true, true, true };
    uint64_t hwEarliestMc[4] {};
    uint64_t hwLastMc[4] {};
    uint32_t hwLastPitchPx[4] {};
    uint32_t hwLastCnvcFmt[4] {};
    bool     hwLastSwapRb[4] {};
    bool     hwLastHdr10Fp16[4] {};
    uint32_t hwLastSwizzle[4] {};
    bool     hwLastDcc[4] {};
    uint32_t hwLastVmid[4] {};
    uint32_t dmlBppCalls = 0u;
    uint8_t  dmlBppByDisp[4] = { 4u, 4u, 4u, 4u };
    uint8_t  dmlSwByDisp[4]  = { 0u, 0u, 0u, 0u };
    bool     dmlDccByDisp[4] = { false, false, false, false };
    uint8_t  dmlSlotMaskByDisp[4] = { 0u, 0u, 0u, 0u };
    bool     dmlTrackSlotMask = false;
    bool     dmlShouldFail8Bpp = false;
    bool     dmlShouldFailTiled = false;
    bool     dmlShouldFailDcc = false;
    bool     dmlAsyncDeferTiled = false;
    bool     tiledAllowed = true;
    bool     dccAllowed = true;
    bool     vmMapShouldFail = false;
    uint32_t vmMapCalls = 0u;
    uint32_t vmUnmapCalls = 0u;
    std::unordered_map<uint64_t, int32_t> vmRefs;
    std::unordered_map<uint64_t, uint32_t> vmLeakCount;
    uint64_t nextVmVa = 0x0000001000000000ull;
    std::unordered_map<uint64_t, uint64_t> vmVaByBo;
    uint32_t programFlipCalls = 0u;
    bool programFlipShouldFail = false;
    uint32_t restoreFallbackCalls = 0u;
    uint32_t deferredRestoreCalls = 0u;
    uint32_t deferredFlipBatchCalls = 0u;
    std::vector<ReleaseItem> deferredRels;

    void setupDefaultObjects() {
        mem.alloc(accelAddr,  kAccelSize);
        mem.alloc(dmAddr,     0x200u);
        mem.alloc(emAddr,     kEmSize);
        mem.alloc(pipeAddr,   kPipeSize);
        mem.alloc(pipe2Addr,  kPipeSize);
        mem.alloc(fbAddr,     0x100u);
        mem.alloc(fb2Addr,    0x100u);
        mem.alloc(txnAddr,    kTxnSize);
        mem.alloc(txn2Addr,   kTxnSize);
        mem.alloc(planesAddr, 0x100u);
        mem.alloc(surfAddr,   0x400u);
        mem.alloc(resAddr,    0x200u);
        mem.alloc(dcAddr,     0x100u);
        mem.alloc(smAddr,     0x200u);
        mem.alloc(mdAddr,     0x100u);
        mem.alloc(srcAddr,    sizeof(consoleBuf));

        // Accelerator positive-control config fields.
        mem.wr<uint64_t>(accelAddr + kAccelDm, dmAddr);
        mem.wr<uint64_t>(accelAddr + kAccelEm, emAddr);
        mem.wr<uint32_t>(accelAddr + kAccelCfgF0, 0x480000u);
        mem.wr<uint32_t>(accelAddr + kAccelCfgF4, 8u);
        mem.wr<uint8_t>(accelAddr + kAccelPipeGate, 0u);
        mem.wr<uint32_t>(dmAddr + kDmCount, 0u);
        mem.wr<uint64_t>(dmAddr + kDmPipes, 0ull);

        // Transaction -> plane0 IOSurface + IOAccelResource2 -> IOAccelSysMemory -> IOMemoryDescriptor.
        mem.wr<uint32_t>(txnAddr + kTxnStatus, 0u);
        mem.wr<uint64_t>(txnAddr + kTxnDirty, kDirtyPlane0);
        mem.wr<uint64_t>(txnAddr + kTxnPlanes, planesAddr);
        mem.wr<uint32_t>(txn2Addr + kTxnStatus, 0u);
        mem.wr<uint64_t>(txn2Addr + kTxnDirty, kDirtyPlane0);
        mem.wr<uint64_t>(txn2Addr + kTxnPlanes, planesAddr);
        mem.wr<uint64_t>(planesAddr + kPlaneSurf, surfAddr);
        mem.wr<uint64_t>(planesAddr + kPlaneRes, resAddr);

        // BGRA8 64x8 surface matching console geometry.
        mem.wr<uint64_t>(surfAddr + kSurfW, consoleW);
        mem.wr<uint64_t>(surfAddr + kSurfH, consoleH);
        mem.wr<uint64_t>(surfAddr + kSurfBpr, consoleStride);
        mem.wr<uint16_t>(surfAddr + kSurfBpe, 4u);
        mem.wr<uint8_t>(surfAddr + kSurfElemW, 1u);
        mem.wr<uint64_t>(surfAddr + kSurfBase, 0ull);
        mem.wr<uint32_t>(surfAddr + kSurfFmt, kFmtBGRA);
        mem.wr<uint32_t>(surfAddr + kSurfPlanes, 0u);

        mem.wr<uint16_t>(resAddr + kResW, static_cast<uint16_t>(consoleW));
        mem.wr<uint16_t>(resAddr + kResH, static_cast<uint16_t>(consoleH));
        mem.wr<uint64_t>(resAddr + kResBpr, consoleStride);
        mem.wr<uint64_t>(resAddr + kResSysMem, smAddr);
        mem.wr<uint64_t>(resAddr + kResDc, dcAddr);
        mem.wr<uint8_t>(resAddr + kResShortcutFlag, 0u);
        mem.wr<uint64_t>(dcAddr + kDcSurf, surfAddr);

        mem.wr<uint8_t>(smAddr + kSmFlags, 0u);
        mem.wr<uint64_t>(smAddr + kSmLen, sizeof(consoleBuf));
        mem.wr<uint64_t>(smAddr + kSmMd, mdAddr);

        classNames[txnAddr]   = kTxnClass;
        classNames[txn2Addr]  = kTxnClass;
        classNames[pipeAddr]  = "GarnetDisplayPipe";
        classNames[pipe2Addr] = "GarnetDisplayPipe";
        classNames[emAddr]    = "GarnetEventMachine";

        uint8_t *src = mem.locate(srcAddr, sizeof(consoleBuf));
        for (size_t i = 0u; i < sizeof(consoleBuf); ++i) {
            src[i] = static_cast<uint8_t>((i * 13u + 7u) & 0xFFu);
        }

        hwByDisp[0] = DispPipeHwFlow{};
        hwByDisp[0].ready           = true;
        hwByDisp[0].vblArmed        = true;
        hwByDisp[0].dispIdx         = 0u;
        hwByDisp[0].otg             = 0u;
        hwByDisp[0].nHubps          = 1u;
        hwByDisp[0].hubps[0]        = 0u;
        hwByDisp[0].width           = consoleW;
        hwByDisp[0].height          = consoleH;
        hwByDisp[0].pitchPx         = consoleW;
        hwByDisp[0].fallbackPitchPx = consoleW;
        hwByDisp[0].fmt             = kPlaneFmtARGB8888;
        hwByDisp[0].fallbackFmt     = kPlaneFmtARGB8888;
        hwByDisp[0].scanoutLo       = 0x0000010000000000ull;
        hwByDisp[0].scanoutHi       = 0x0000050000000000ull;
        hwByDisp[0].fallbackMc      = 0x0000010000200000ull;
        hwByDisp[0].fallbackBytes   = sizeof(consoleBuf);

        hwByDisp[1] = DispPipeHwFlow{};
        hwByDisp[1].ready           = true;
        hwByDisp[1].vblArmed        = true;
        hwByDisp[1].dispIdx         = 1u;
        hwByDisp[1].otg             = 1u;
        hwByDisp[1].nHubps          = 1u;
        hwByDisp[1].hubps[0]        = 1u;
        hwByDisp[1].width           = consoleW;
        hwByDisp[1].height          = consoleH;
        hwByDisp[1].pitchPx         = consoleW;
        hwByDisp[1].fallbackPitchPx = consoleW;
        hwByDisp[1].fmt             = kPlaneFmtARGB8888;
        hwByDisp[1].fallbackFmt     = kPlaneFmtARGB8888;
        hwByDisp[1].scanoutLo       = 0x0000010000000000ull;
        hwByDisp[1].scanoutHi       = 0x0000050000000000ull;
        hwByDisp[1].fallbackMc      = 0x0000010000400000ull;
        hwByDisp[1].fallbackBytes   = sizeof(secBuf);

        hwByDisp[2] = DispPipeHwFlow{};
        hwByDisp[2].ready           = true;
        hwByDisp[2].vblArmed        = true;
        hwByDisp[2].dispIdx         = 2u;
        hwByDisp[2].otg             = 2u;
        hwByDisp[2].nHubps          = 1u;
        hwByDisp[2].hubps[0]        = 2u;
        hwByDisp[2].width           = consoleW;
        hwByDisp[2].height          = consoleH;
        hwByDisp[2].pitchPx         = consoleW;
        hwByDisp[2].fallbackPitchPx = 128u;
        hwByDisp[2].fmt             = kPlaneFmtARGB8888;
        hwByDisp[2].fallbackFmt     = kPlaneFmtARGB8888;
        hwByDisp[2].scanoutLo       = 0x0000010000000000ull;
        hwByDisp[2].scanoutHi       = 0x0000050000000000ull;
        hwByDisp[2].fallbackMc      = 0x0000010000600000ull;
        hwByDisp[2].fallbackBytes   = sizeof(secBuf);
    }

    uint64_t now_ns() { return nowNs; }
    bool rd8(uint64_t a, uint8_t *o)   { return mem.rd(a, o); }
    bool rd16(uint64_t a, uint16_t *o) { return mem.rd(a, o); }
    bool rd32(uint64_t a, uint32_t *o) { return mem.rd(a, o); }
    bool rd64(uint64_t a, uint64_t *o) { return mem.rd(a, o); }
    bool wr8(uint64_t a, uint8_t v)    { return mem.wr(a, v); }
    bool wr64(uint64_t a, uint64_t v)  { return mem.wr(a, v); }

    bool latch_on() { return latchOn; }
    uint32_t facts() { return factBits; }
    void facts_add(uint32_t bits) { factBits |= (bits & kNeedFacts); }
    bool known_pipe(uint64_t p) { return pipe_table_find(pipes, nPipes, p) >= 0; }
    bool armed() { return isArmed; }
    bool hung() { return isHung; }
    int32_t caller_pid() { return callerPid; }

    CrashGuard &guard() { return guardSt; }
    WsRearmState &ws_rearm() { return wsRearmSt; }
    ReloadWin &rw() { return reloadSt; }
    ModeChangeWin &mc() { return mcSt; }
    Ival &ivl() { return ivlSt; }
    MdCache &mdc() { return mdcSt; }

    void note_autodisarm(uint32_t cause) {
        autoDisarms++;
        lastAutoCause = cause;
        publishedAutoCause = auto_cause_name(cause);
    }
    void clear_autodisarm() {
        lastAutoCause = 0u;
        publishedAutoCause = auto_cause_name(kAdNone);
    }
    void note_ws_rearm(uint32_t) { wsRearmNotes++; }
    void disarm_soft() {
        isArmed = false;
        softDisarms++;
    }
    void clear_pipes_active() {
        clearPipesActiveCalls++;
        for (uint32_t i = 0u; i < nPipes && i < kMaxPipes; ++i) {
            if (kptr_ok(pipes[i])) (void)wr8(pipes[i] + kPipeActive, 0u);
        }
    }
    void notify_accel_unavailable() { accelUnavailCalls++; }
    void note_reload(uint32_t) { reloadEvents++; }
    void note_mode_change_exempt() { modeChangeExempts++; }
    bool vbl_on() { return vblEnabled; }

    bool class_is(uint64_t obj, const char *name) {
        auto it = classNames.find(obj);
        return it != classNames.end() && std::strcmp(it->second, name) == 0;
    }

    bool class_derives(uint64_t obj, const char *name) {
        return class_is(obj, name);
    }

    bool vbl_sample(uint64_t pipe, VblSample *s) {
        if (!vblSampleOk || !s) return false;
        const uint32_t dispIdx = pipe_map_disp_index(pipeMap, pipe);
        s->nowAbs   = nowAbs;
        s->periodNs = (dispIdx == 0u) ? vblPeriodNs : vblPeriodNs2;
        s->delayNs  = (dispIdx == 0u) ? vblDelayNs  : vblDelayNs2;
        s->numer    = 1u;
        s->denom    = 1u;
        return true;
    }

    void note_vbl(uint32_t reason, const VblPlan &, uint64_t, uint64_t) {
        if (reason == kVblWrote) vblWroteCount++;
    }

    bool transition_busy(uint64_t pipe) {
        return pipe_map_disp_index(pipeMap, pipe) == 0u ? transitionBusy : false;
    }
    uint32_t plane_format(uint64_t pipe) {
        return pipe_map_disp_index(pipeMap, pipe) == 0u ? primaryPlaneFmt : kPlaneFmtARGB8888;
    }
    uint64_t submittedSurface = 0u, submittedResource = 0u;
    bool note_display_source(uint64_t pipe, uint64_t surf, uint64_t res, uint64_t md) {
        if (pipe == pipeAddr) {
            submittedSurface = surf;
            submittedResource = res;
        }
        return sharedBacking && md == mdAddr;
    }
    bool sharedBacking = false, mdPreparedWritable = false, mdCompletedWritable = false;
    void note_null_pipe() { nullPipeNotes++; }
    void note_withdraw(bool) {}

    void forget_pipes() {
        isArmed = false;
        adopted = false;
        capsPublished = false;
        nPipes = 0u;
        pipeMap = PipeFbMap {};
        for (uint32_t i = 0u; i < kMaxPipes; ++i) pipes[i] = 0ull;
        forgotPipes++;
    }

    void reset_primary_wsaa_defer() {
        resetWsaaDeferCalls++;
    }

    bool console(uint64_t pipe, ConsoleInfo *c) {
        (void)pipe;
        c->width  = consoleW;
        c->height = consoleH;
        c->stride = consoleStride;
        c->bytes  = sizeof(consoleBuf);
        return true;
    }

    void note_source(const SourceLog &) {}

    uint32_t scratch_acquire(uint8_t **buf, uint32_t *cap) {
        *buf = scratchBuf;
        *cap = kScratchBytes;
        return 0u;
    }

    void scratch_release() {}

    bool src_read(uint64_t, uint64_t off, uint8_t *dst, uint64_t n) {
        uint8_t *p = mem.locate(srcAddr + off, static_cast<size_t>(n));
        if (!p) return false;
        std::memcpy(dst, p, static_cast<size_t>(n));
        return true;
    }

    bool console_write(uint64_t pipe, uint64_t off, const uint8_t *src, uint64_t n) {
        if (pipe_map_disp_index(pipeMap, pipe) != 0u) {
            if (off + n > sizeof(secBuf)) return false;
            std::memcpy(secBuf + off, src, static_cast<size_t>(n));
            secWrites++;
            return true;
        }
        if (off + n > sizeof(consoleBuf)) return false;
        std::memcpy(consoleBuf + off, src, static_cast<size_t>(n));
        consoleWrites++;
        return true;
    }

    void note_perform(uint32_t reason, uint64_t, uint64_t) {
        lastPerfReason = reason;
    }

    bool sync_flip_release() { return syncFlipRelease; }
    int flip_slot(uint64_t pipe) { return pipe_table_find(pipes, nPipes, pipe); }
    PipeFlipTable &flips() { return flipTable; }
    void flip_lock() {}
    void flip_unlock() {}
    bool restoreFallbackShouldFail = false;
    bool waitFallbackShouldFail = false;
    uint32_t waitFallbackCalls = 0u;
    uint32_t waitFallbackCallsAtDefer = 0u;
    bool waitPendingFlipShouldLatch = false;
    uint32_t waitPendingFlipCalls = 0u;
    uint64_t waitPendingFlipLastMc = 0ull;
    uint64_t consoleWritesAtRestore = 0ull;

    bool vram_flip_active(uint64_t pipe) {
        const int idx = flip_slot(pipe);
        return idx >= 0 && flipTable.s[idx].vramActive;
    }

    bool prepare_scanout_bo(uint64_t res, uint64_t surf, bool *outProducerBusy) {
        (void)surf;
        if (outProducerBusy) *outProducerBusy = false;
        auto it = boByRes.find(res);
        if (it == boByRes.end()) return false;
        boPrepareCalls++;
        if (prepareProducerBusy) {
            if (outProducerBusy) *outProducerBusy = true;
            it->second.producerReady = false;
            return false;
        }
        it->second.vramValid = true;
        it->second.producerReady = true;
        it->second.syncedSeed = it->second.liveSeed;
        return true;
    }

    bool pageoff_scanout_bo(uint64_t res, uint64_t surf, uint64_t md) {
        (void)surf;
        if (md == 0ull) return false;
        auto it = boByRes.find(res);
        if (it == boByRes.end() || !it->second.vramValid || !boGpuDirty) return false;
        boPageoffCalls++;
        boGpuDirty = false;
        return true;
    }

    bool lookup_scanout_bo(uint64_t res, uint64_t surf, ScanoutBoFlow *out) {
        (void)surf;
        if (!out) return false;
        auto it = boByRes.find(res);
        if (it == boByRes.end()) return false;
        *out = it->second;
        boRefs[out->boToken]++;
        return true;
    }

    bool map_display_vm_bo(uint64_t boToken, uint64_t gpuMc, uint64_t sizeBytes,
                           bool enableDcc, uint64_t *outGpuVa) {
        (void)gpuMc;
        (void)sizeBytes;
        (void)enableDcc;
        if (!outGpuVa) return false;
        *outGpuVa = 0ull;
        if (vmMapShouldFail || boToken == 0ull) return false;
        vmMapCalls++;
        vmRefs[boToken]++;
        auto it = vmVaByBo.find(boToken);
        if (it == vmVaByBo.end()) {
            const uint64_t va = nextVmVa;
            nextVmVa += (128ull << 20);
            vmVaByBo[boToken] = va;
            *outGpuVa = va;
        } else {
            *outGpuVa = it->second;
        }
        return true;
    }

    void unmap_display_vm_bo(uint64_t boToken, bool leak) {
        vmUnmapCalls++;
        vmRefs[boToken]--;
        if (leak) vmLeakCount[boToken]++;
    }

    void release_scanout_bo(uint64_t boToken, bool leak) {
        boReleaseCalls++;
        boRefs[boToken]--;
        if (leak) boLeakCount[boToken]++;
    }

    bool flipTransitionBusyOnHwQuery = false;
    bool flipTransitionBusyOnProgramFlip = false;

    bool pipe_hw_info(uint64_t pipe, DispPipeHwFlow *out) {
        if (!out) return false;
        const uint32_t dispIdx = pipe_map_disp_index(pipeMap, pipe);
        if (dispIdx >= 4u) return false;
        if (dispIdx == 0u && flipTransitionBusyOnHwQuery) {
            flipTransitionBusyOnHwQuery = false;
            transitionBusy = true;
        }
        *out = hwByDisp[dispIdx];
        out->fp16DmlReady = (dmlBppByDisp[dispIdx] == 8u);
        if (dmlTrackSlotMask) {
            out->dmlSlotMask   = dmlSlotMaskByDisp[dispIdx];
            out->tiledDmlReady = (out->dmlSlotMask &
                                  (rdna4dcn::pipe_dml_slot_bit(4u, 3u, false) |
                                   rdna4dcn::pipe_dml_slot_bit(8u, 3u, false))) != 0u;
            out->dccDmlReady   = (out->dmlSlotMask &
                                  (rdna4dcn::pipe_dml_slot_bit(4u, 3u, true) |
                                   rdna4dcn::pipe_dml_slot_bit(8u, 3u, true))) != 0u;
        } else {
            out->tiledDmlReady = (dmlSwByDisp[dispIdx] == 3u);
            out->dccDmlReady   = dmlDccByDisp[dispIdx];
        }
        out->tiledAllowed = tiledAllowed;
        out->dccAllowed = dccAllowed;
        if (dispIdx == 0u) {
            out->transitionBusy = transitionBusy;
            out->fmt            = primaryPlaneFmt;
        }
        return out->ready;
    }

    bool pipe_vbl_armed(uint64_t pipe) {
        const uint32_t dispIdx = pipe_map_disp_index(pipeMap, pipe);
        if (dispIdx >= 4u) return false;
        return hwByDisp[dispIdx].vblArmed;
    }

    bool ensure_pipe_surface_dml(uint64_t pipe, uint8_t targetBpp, uint32_t pitchPx,
                                 uint8_t targetSwizzle = 0u, bool targetDcc = false) {
        (void)pitchPx;
        const uint32_t dispIdx = pipe_map_disp_index(pipeMap, pipe);
        if (dispIdx >= 4u || (targetBpp != 4u && targetBpp != 8u) ||
            (targetSwizzle != 0u && targetSwizzle != 3u) ||
            (targetDcc && targetSwizzle != 3u)) {
            return false;
        }
        dmlBppCalls++;
        if (targetBpp == 8u && dmlShouldFail8Bpp) return false;
        if (targetSwizzle == 3u && !targetDcc && dmlShouldFailTiled) return false;
        if (targetDcc && dmlShouldFailDcc) return false;
        auto recordSlot = [&]() {
            if (!dmlTrackSlotMask) return;
            dmlSlotMaskByDisp[dispIdx] |= rdna4dcn::pipe_dml_slot_bit(targetBpp, targetSwizzle, targetDcc);
            if (targetSwizzle == 3u || targetBpp == 8u) {
                dmlSlotMaskByDisp[dispIdx] |= rdna4dcn::pipe_dml_slot_bit(4u, 0u, false);
            }
            if (targetBpp == 8u && targetSwizzle == 3u) {
                dmlSlotMaskByDisp[dispIdx] |= rdna4dcn::pipe_dml_slot_bit(4u, targetSwizzle, targetDcc);
            }
        };
        if (targetSwizzle == 3u && dmlAsyncDeferTiled) {
            // Simulate async worker: frame 1 returns false, worker finishes for frame 2.
            dmlAsyncDeferTiled = false;
            dmlBppByDisp[dispIdx] = targetBpp;
            dmlSwByDisp[dispIdx] = targetSwizzle;
            dmlDccByDisp[dispIdx] = targetDcc;
            recordSlot();
            return false;
        }
        dmlBppByDisp[dispIdx] = targetBpp;
        dmlSwByDisp[dispIdx] = targetSwizzle;
        dmlDccByDisp[dispIdx] = targetDcc;
        recordSlot();
        return true;
    }

    bool program_flip(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                      uint32_t nHubps, uint64_t mc, bool isPrimary, uint32_t pitchPx,
                      uint32_t targetCnvcFmt, bool swapRb, bool hdr10Fp16,
                      uint32_t targetSwizzle = 0u, bool targetDcc = false,
                      uint32_t targetVmid = 0u) {
        (void)otg;
        if (programFlipShouldFail || !hubps || nHubps == 0u) return false;
        if (isPrimary && flipTransitionBusyOnProgramFlip) {
            flipTransitionBusyOnProgramFlip = false;
            transitionBusy = true;
            return false;
        }
        if (isPrimary && transitionBusy) return false;
        if (isPrimary && dispIdx == 0u) dispFlipOwned = true;
        programFlipCalls++;
        for (uint32_t i = 0u; i < nHubps; ++i) {
            if (hubps[i] < 4u) {
                hwLastMc[hubps[i]] = mc;
                if (pitchPx != 0u) hwLastPitchPx[hubps[i]] = pitchPx;
                if (targetCnvcFmt != 0u) {
                    hwLastCnvcFmt[hubps[i]] = targetCnvcFmt;
                    if (dispIdx == 0u) primaryPlaneFmt = targetCnvcFmt;
                    else if (dispIdx < 4u) hwByDisp[dispIdx].fmt = targetCnvcFmt;
                }
                hwLastSwapRb[hubps[i]] = swapRb;
                hwLastHdr10Fp16[hubps[i]] = hdr10Fp16;
                hwLastSwizzle[hubps[i]] = targetSwizzle;
                hwLastDcc[hubps[i]] = targetDcc;
                hwLastVmid[hubps[i]] = targetVmid;
                if (dispIdx < 4u) {
                    hwByDisp[dispIdx].sw = targetSwizzle;
                    hwByDisp[dispIdx].dcc = targetDcc;
                }
            }
        }
        return true;
    }

    uint32_t restoreFallbackLastNHubps = 0u;
    uint32_t waitFallbackLastNHubps = 0u;
    uint32_t waitPendingFlipLastNHubps = 0u;
    uint32_t deferredRestoreLastNHubps = 0u;

    bool poll_flip_status_multi(const uint32_t *hubps, uint32_t nHubps, uint64_t expectedMc,
                                bool *outLatched, uint64_t *outEarliestMc,
                                uint64_t *outEarliestMcs = nullptr,
                                uint32_t *outEarliestCount = nullptr) {
        if (outLatched) *outLatched = false;
        if (outEarliestMc) *outEarliestMc = 0ull;
        if (outEarliestCount) *outEarliestCount = 0u;
        if (!pollFlipOk || !hubps || nHubps == 0u) return false;
        bool allLatched = true;
        uint64_t repEarliest = 0ull;
        uint32_t recorded = 0u;
        for (uint32_t i = 0u; i < nHubps; ++i) {
            const uint32_t h = hubps[i];
            if (h >= 4u) return false;
            const bool l = hwFlipLatched[h];
            const uint64_t e = hwEarliestMc[h] != 0ull ? hwEarliestMc[h] : expectedMc;
            if (outEarliestMcs && recorded < kMaxSlotHubps) {
                outEarliestMcs[recorded] = e;
            }
            ++recorded;
            if (!l) allLatched = false;
            if (i == 0u || (expectedMc != 0ull && e != expectedMc)) {
                repEarliest = e;
            }
        }
        if (outLatched) *outLatched = allLatched;
        if (outEarliestMc) *outEarliestMc = repEarliest;
        if (outEarliestCount) *outEarliestCount = (recorded <= kMaxSlotHubps) ? recorded : kMaxSlotHubps;
        return true;
    }

    bool poll_flip_status(uint32_t hubp, uint64_t expectedMc,
                          bool *outLatched, uint64_t *outEarliestMc) {
        return poll_flip_status_multi(&hubp, 1u, expectedMc, outLatched, outEarliestMc);
    }

    bool sampleFrameOk = false;
    uint32_t otgFrameCount[4] { 1u, 1u, 1u, 1u };
    uint32_t flipWaiterNotifies = 0u;
    bool sample_otg_frame_count(uint32_t otg, uint32_t *outFrameCount) {
        if (!sampleFrameOk || otg >= 4u || !outFrameCount) return false;
        *outFrameCount = otgFrameCount[otg];
        return true;
    }
    void notify_flip_waiters() { ++flipWaiterNotifies; }

    void set_disp_flip_owned(bool owned) { dispFlipOwned = owned; }

    bool restore_pipe_fallback(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                               uint32_t nHubps, uint64_t fallbackMc, uint32_t fallbackPitchPx,
                               uint32_t fallbackFmt) {
        (void)otg;
        restoreFallbackCalls++;
        restoreFallbackLastNHubps = nHubps;
        consoleWritesAtRestore = consoleWrites;
        // Mirrors dispProgramFlip(..., isRestore=true): clears dispFlipOwned under lock
        // and succeeds even while transitionBusy == true (modeset/DPMS caller IS the transition).
        if (dispIdx == 0u) dispFlipOwned = false;
        if (restoreFallbackShouldFail || !hubps || nHubps == 0u) return false;
        for (uint32_t i = 0u; i < nHubps; ++i) {
            const uint32_t hubp = hubps[i];
            if (hubp < 4u) {
                hwLastMc[hubp] = fallbackMc;
                if (fallbackPitchPx != 0u) hwLastPitchPx[hubp] = fallbackPitchPx;
                const uint32_t effFmt = fallbackFmt ? fallbackFmt
                                                    : (dispIdx < 4u ? hwByDisp[dispIdx].fallbackFmt : 0u);
                if (effFmt != 0u) {
                    hwLastCnvcFmt[hubp] = effFmt;
                    if (dispIdx == 0u) primaryPlaneFmt = effFmt;
                    else if (dispIdx < 4u) hwByDisp[dispIdx].fmt = effFmt;
                }
                hwLastSwapRb[hubp] = false;
                hwLastHdr10Fp16[hubp] = false;
                hwLastSwizzle[hubp] = 0u;
                hwLastDcc[hubp] = false;
                hwLastVmid[hubp] = 0u;
                if (dispIdx < 4u) {
                    hwByDisp[dispIdx].sw = 0u;
                    hwByDisp[dispIdx].dcc = false;
                }
            }
        }
        return true;
    }

    bool wait_fallback_latched(const uint32_t *hubps, uint32_t nHubps, uint64_t fallbackMc) {
        (void)hubps;
        (void)fallbackMc;
        waitFallbackCalls++;
        waitFallbackLastNHubps = nHubps;
        return !waitFallbackShouldFail;
    }

    bool wait_pending_flip_latched(uint64_t pipe, const uint32_t *hubps, uint32_t nHubps,
                                   uint32_t otg, uint64_t expectedMc) {
        (void)pipe;
        waitPendingFlipCalls++;
        waitPendingFlipLastMc = expectedMc;
        waitPendingFlipLastNHubps = nHubps;
        if (!waitPendingFlipShouldLatch || !hubps || nHubps == 0u) return false;
        for (uint32_t i = 0u; i < nHubps; ++i) {
            if (hubps[i] < 4u) {
                hwFlipLatched[hubps[i]] = true;
                hwEarliestMc[hubps[i]] = expectedMc;
            }
        }
        if (otg < 4u) {
            otgFrameCount[otg] += 1u;
        }
        return true;
    }

    void defer_restore_fallback(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                                uint32_t nHubps, uint64_t fallbackMc, uint32_t fallbackPitchPx,
                                uint32_t fallbackFmt) {
        (void)dispIdx;
        (void)otg;
        (void)hubps;
        (void)fallbackMc;
        (void)fallbackPitchPx;
        (void)fallbackFmt;
        deferredRestoreCalls++;
        deferredRestoreLastNHubps = nHubps;
    }

    void defer_flip_batch(const ReleaseBatch &rel, bool leakAll) {
        deferredFlipBatchCalls++;
        waitFallbackCallsAtDefer = waitFallbackCalls;
        for (uint32_t i = 0u; i < rel.count; ++i) {
            const bool lk = leakAll || rel.items[i].leak;
            deferredRels.push_back(ReleaseItem{ rel.items[i].boToken, lk, rel.items[i].vmMapped });
            if (rel.items[i].vmMapped) unmap_display_vm_bo(rel.items[i].boToken, lk);
            release_scanout_bo(rel.items[i].boToken, lk);
        }
    }

    bool md_prepare(uint64_t a, bool writable) {
        if (a != mdAddr) return false;
        mdPrepareCount++;
        mdPreparedWritable = writable;
        return true;
    }

    void md_unprepare(uint64_t, bool writable) { mdUnprepareCount++; mdCompletedWritable = writable; }
    void note_md(uint32_t, uint64_t, uint64_t) {}

    uint8_t *standin(uint64_t pipe) {
        const int idx = pipe_table_find(pipes, nPipes, pipe);
        return idx >= 0 ? standinBuf[idx] : nullptr;
    }

    void note_init_fb(uint64_t, uint64_t) {}

    bool adopt_begin() {
        if (adoptBusy) return false;
        adoptBusy = true;
        return true;
    }

    void adopt_end(uint32_t) { adoptBusy = false; }

    bool find_accel() { return hasAccel; }
    uint64_t accel_addr() { return hasAccel ? accelAddr : 0ull; }

    bool accel_layout_ok() {
        uint32_t f0 = 0u, f4 = 0u;
        uint8_t gate = 0xffu;
        return rd32(accelAddr + kAccelCfgF0, &f0) &&
               rd32(accelAddr + kAccelCfgF4, &f4) &&
               rd8(accelAddr + kAccelPipeGate, &gate) &&
               rdna4disp::accel_layout_ok(f0, f4, gate);
    }

    PipeProbe probe_pipe() {
        PipeProbe p {};
        probedMap = PipeFbMap {};
        p.accelOk = hasAccel;
        uint64_t dm = 0ull;
        if (!rd64(accelAddr + kAccelDm, &dm) || !kptr_ok(dm)) return p;
        p.dmReadable = rd32(dm + kDmCount, &p.count);
        p.maxPipes = secondaryPublished ? 2u : 1u;
        if (!p.dmReadable || p.count == 0u) return p;

        bool allHave = true, allClass = true, allTraced = true;
        bool allAcc = true, allDm = true, allFb = true;
        const uint32_t inspect = (p.count > kMaxPipes) ? kMaxPipes : p.count;
        for (uint32_t i = 0u; i < inspect; ++i) {
            uint64_t pp = 0ull, backAcc = 0ull, backDm = 0ull, backFb = 0ull;
            if (!rd64(dm + kDmPipes + static_cast<uint64_t>(i) * 8ull, &pp)) {
                allHave = false;
                continue;
            }
            if (pp == 0ull) {
                p.nullPipe = true;
                allHave = false;
                continue;
            }
            if (!kptr_ok(pp)) {
                allHave = false;
                continue;
            }
            const bool cOk = class_is(pp, "GarnetDisplayPipe");
            const bool trOk = known_pipe(pp);
            const bool linksOk = rd64(pp + kPipeAccel, &backAcc) &&
                                 rd64(pp + kPipeDm, &backDm) &&
                                 rd64(pp + kPipeFb, &backFb);
            const bool aOk = linksOk && backAcc == accelAddr;
            const bool dOk = linksOk && backDm == dm;
            uint32_t dispIdx = 0u;
            bool fOk = false;
            if (linksOk && backFb != 0ull) {
                if (pipe_map_has_fb(probedMap, backFb)) p.dupFb = true;
                if (backFb == fbAddr) {
                    fOk = true;
                    dispIdx = 0u;
                } else if (secondaryPublished && backFb == fb2Addr) {
                    fOk = true;
                    dispIdx = 1u;
                }
            }
            allClass  = allClass  && cOk;
            allTraced = allTraced && trOk;
            allAcc    = allAcc    && aOk;
            allDm     = allDm     && dOk;
            allFb     = allFb     && fOk;
            if (cOk && trOk && aOk && dOk && fOk &&
                pipe_map_insert(probedMap, pp, backFb, dispIdx, dispIdx)) {
                ++p.verifiedCount;
            }
        }
        p.havePipe  = allHave;
        p.classOurs = allHave && allClass;
        p.traced    = allHave && allTraced;
        p.backAccel = allHave && allAcc;
        p.backDm    = allHave && allDm;
        p.backFb    = allHave && allFb;
        p.fbOurs    = allHave && allFb;
        return p;
    }

    bool request_probe() {
        requestProbeCalls++;
        if (!requestProbeOk) return false;
        // kNeedFacts MUST be set before requestProbe(1)!
        if (!facts_ok(factBits)) return false;
        if (probeNullPipe) {
            mem.wr<uint32_t>(dmAddr + kDmCount, 1u);
            mem.wr<uint64_t>(dmAddr + kDmPipes, 0ull);
            return true;
        }
        if (probeInstallsPipe) {
            pipes[0] = pipeAddr;
            nPipes = 1u;
            mem.wr<uint32_t>(dmAddr + kDmCount, 1u);
            mem.wr<uint64_t>(dmAddr + kDmPipes, pipeAddr);
            mem.wr<uint64_t>(pipeAddr + kPipeAccel, accelAddr);
            mem.wr<uint64_t>(pipeAddr + kPipeDm, dmAddr);
            mem.wr<uint64_t>(pipeAddr + kPipeFb,
                             (probeStaleLinks && !probeInstallsSecondPipe) ? 0ull : fbAddr);
            if (probeInstallsSecondPipe) {
                pipes[1] = pipe2Addr;
                nPipes = 2u;
                mem.wr<uint32_t>(dmAddr + kDmCount, 2u);
                mem.wr<uint64_t>(dmAddr + kDmPipes + 8ull, pipe2Addr);
                mem.wr<uint64_t>(pipe2Addr + kPipeAccel, accelAddr);
                mem.wr<uint64_t>(pipe2Addr + kPipeDm, dmAddr);
                const uint64_t fb2 = probeDupFb ? fbAddr : fb2Addr;
                mem.wr<uint64_t>(pipe2Addr + kPipeFb, probeStaleLinks ? 0ull : fb2);
            }
        }
        return true;
    }

    bool adopt_retry_wait() {
        if (isHung) return false;
        adoptRetryWaits++;
        nowNs += static_cast<uint64_t>(kAdoptMismatchRetrySliceMs) * 1000000ull;
        if (hangOnRetryCount != 0u && adoptRetryWaits >= hangOnRetryCount) {
            isHung = true;
            return false;
        }
        if (probeStaleLinks && staleLinksRetriesLeft > 0u) {
            --staleLinksRetriesLeft;
            if (staleLinksRetriesLeft == 0u) {
                mem.wr<uint64_t>(pipeAddr + kPipeFb, fbAddr);
                if (probeInstallsSecondPipe) {
                    mem.wr<uint64_t>(pipe2Addr + kPipeFb, probeDupFb ? fbAddr : fb2Addr);
                }
            }
        }
        return true;
    }

    void note_adopt_retry(uint32_t retries, uint32_t verdict, const PipeProbe &) {
        adoptRetryNotes++;
        lastAdoptRetryCount = retries;
        lastAdoptRetryVerdict = verdict;
    }

    bool publish_caps() {
        publishCapsCalls++;
        if (!publishCapsOk) return false;
        capsPublished = true;
        return true;
    }

    void record_adopted(const PipeProbe &) {
        pipeMap = probedMap;
        adopted = true;
    }

    bool arm_write(uint8_t v) {
        if (!wr8(accelAddr + kAccelPipeGate, v)) return false;
        uint8_t back = 0xffu;
        if (!rd8(accelAddr + kAccelPipeGate, &back) || back != v) return false;
        isArmed = (v != 0u);
        armWrites++;
        return true;
    }

    void disarm() {
        isArmed = false;
        (void)wr8(accelAddr + kAccelPipeGate, 0u);
        disarms++;
    }

    void note_res62(const Res62Plan &p, bool, bool, bool, bool) {
        lastRes62Plan = p;
    }
};

void test_pure_helpers(Suite &s) {
    const OpsShape on = ops_shape(true);
    const OpsShape off = ops_shape(false);
    s.check(on.abi == GARNET_METAL_ABI && on.size == GARNET_METAL_OPS_V8 && on.dispFlags == GARNET_DISP_F_ON,
            "ops_shape(true) enables GARNET_DISP_F_ON");
    s.check(off.abi == GARNET_METAL_ABI && off.dispFlags == 0u,
            "ops_shape(false) clears dispFlags");

    s.check((kNeedFacts & GARNET_FACT_MEMORYMAP) != 0u && kNeedFacts == 0xFu,
            "kNeedFacts includes GARNET_FACT_MEMORYMAP (0xF)");
    s.check(fact_mask(false, 0x7Fu, kNeedFacts) == 0x7Fu, "fact_mask ignores disp bits when latch off");
    s.check(facts_ok(fact_mask(true, 0u, kNeedFacts)), "fact_mask ORs kNeedFacts when latch on");
    s.check(pci_admit(true, kNeedFacts) && !pci_admit(false, kNeedFacts) && !pci_admit(true, 0u),
            "pci_admit requires latch + kNeedFacts");
    const uint32_t fl = disp_flags(true, true, true, true, true, true, kAdHung);
    s.check((fl & (kFlagOn | kFlagAdopted | kFlagArmed | kFlagCaps | kFlagShortcut | kFlagBar0Wc | kFlagAutoDisarmed)) != 0u &&
            ((fl >> kFlagCauseShift) & 0xFFu) == kAdHung, "disp_flags encodes all bits and auto-disarm cause");

    // Bounds check edge cases (including wide 5K+ HiDPI recovery rows > kScratchBytes).
    const BoundsIn good { 64u, 8u, 256u, 2048u, 64u, 8u, 256u, 2048u };
    const BoundsIn wide5k { 5120u, 2880u, 5120u * 4u, 5120ull * 2880ull * 4ull,
                            5120u, 2880u, 5120u * 4u, 5120ull * 2880ull * 4ull };
    const BoundsIn shortSrc { 64u, 8u, 256u, 512u, 64u, 8u, 256u, 2048u };
    const BoundsIn badGeom { 32u, 8u, 128u, 2048u, 64u, 8u, 256u, 2048u };
    s.check(bounds_check(good) == kBOk, "bounds_check accepts matching BGRA8 surface");
    s.check(bounds_check(wide5k) == kBOk, "bounds_check accepts 5K HiDPI row wider than 16 KiB scratch via chunked recovery");
    s.check(bounds_check(shortSrc) == kBSrc, "bounds_check rejects short SysMemory");
    s.check(bounds_check(badGeom) == kBGeom, "bounds_check rejects mismatched width");

    // Res62 planner + shortcut bit-4 fail-closed guard.
    const Res62Plan okP = res62_plan(Res62In{ true, 4096u, true, 256u, true, false, true });
    s.check(okP.handled && okP.allocSize == 4096u && okP.bytesPerRow == 256u && okP.shortcut && !okP.shortcutRefused,
            "res62_plan allows shortcut when bit 4 clear");
    const Res62Plan b4P = res62_plan(Res62In{ true, 4096u, true, 256u, true, true, true });
    s.check(b4P.handled && !b4P.shortcut && b4P.shortcutRefused,
            "res62_plan refuses shortcut when SysMemory+0xc bit 4 set");

    // VBL math & stamp plan: actual_host_time (t) is the last completed VBL (<= nowAbs)
    // and next is the upcoming VBL (t + periodAbs > nowAbs).
    const uint64_t p60 = vbl_period_ns(2000u, 5000u, 600000000ull);
    s.check(p60 == 16666666ull, "vbl_period_ns computes 60 Hz period");
    s.check(vbl_period_ns(2000u, 5000u, 1000ull) == 0ull, "vbl_period_ns rejects out-of-range period");
    const VblPlan vp = vbl_plan(1000000000ull, 1000000ull, 16666667ull, 1u, 1u);
    s.check(vp.ok && vp.t == 1000000000ull + 1000000ull - 16666667ull &&
            vp.t <= 1000000000ull && vp.next == 1001000000ull &&
            vp.next == vp.t + 16666667ull && vp.periodAbs == 16666667ull,
            "vbl_plan computes completed t <= nowAbs and upcoming next == t + periodAbs");
    const VblPlan vpZero = vbl_plan(1000000000ull, 0ull, 16666667ull, 1u, 1u);
    s.check(vpZero.ok && vpZero.t == 1000000000ull && vpZero.next == 1000000000ull + 16666667ull,
            "vbl_plan at exact VBL boundary (delay=0) reports t == nowAbs and next == nowAbs + period");
    const VblPlan vpFull = vbl_plan(1000000000ull, 16666667ull, 16666667ull, 1u, 1u);
    s.check(vpFull.ok && vpFull.t == 1000000000ull && vpFull.next == 1000000000ull + 16666667ull,
            "vbl_plan with delay == period reports t == nowAbs and next == nowAbs + period");
    s.check(!vbl_plan(1000000000ull, 16666668ull, 16666667ull, 1u, 1u).ok,
            "vbl_plan rejects delayNs > periodNs");
    s.check(!vbl_plan(5000000ull, 1000000ull, 16666667ull, 1u, 1u).ok,
            "vbl_plan rejects uint64 underflow when nowAbs + delay < period");
    const VblPlan vpScaled = vbl_plan(1000000000ull, 2000000ull, 16000000ull, 2u, 1u);
    s.check(vpScaled.ok && vpScaled.periodAbs == 8000000ull &&
            vpScaled.t == 993000000ull && vpScaled.t <= 1000000000ull &&
            vpScaled.next == 1001000000ull && vpScaled.next - vpScaled.t == vpScaled.periodAbs,
            "vbl_plan handles non-1:1 timebase scaling cleanly");
}

void test_adopt_arm_and_hooks(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();

    // 1. Adopt flow: sets kNeedFacts BEFORE requestProbe(1), publishes caps, records pipe.
    const uint32_t stAdopt = adopt_flow(env);
    s.check(stAdopt == kOk, "adopt_flow succeeds");
    s.check(facts_ok(env.factBits), "adopt_flow enables RESOURCE|SYSMEMORY|VIDMEMORY");
    s.check(env.requestProbeCalls == 1u && env.publishCapsCalls == 1u && env.capsPublished && env.adopted,
            "adopt_flow calls requestProbe(1) and publishes IOAccelDisplayPipeCapabilities");

    // 2. Arm flow: sets accel+0xccf = 1 and verifies readback.
    const uint32_t stArm = arm_flow(env, 1ull);
    uint8_t gateByte = 0u;
    s.check(stArm == kOk && env.isArmed && env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 1u,
            "arm_flow enables +0xccf gate byte");

    // 3. pci_admit_flow.
    s.check(pci_admit_flow(env), "pci_admit_flow admits when latch and kNeedFacts active");

    // 4. Slot 267 (initFramebufferResource): returns stand-in and writes pipe+0x298 = 1.
    uint64_t ret = 0ull;
    const uint64_t args267[2] = { 0ull, env.resAddr };
    const int h267 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    uint8_t activeByte = 0u;
    s.check(h267 == 1 && ret == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(env.standinBuf[0])),
            "slot 267 returns stand-in object");
    s.check(env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 1u,
            "slot 267 sets pipe+0x298 active byte");
    s.check(standin_check(env.standinBuf[0]) == 0u, "slot 267 fills stand-in flags");

    // 5. Slot 279 (submitTransaction): returns kWillPerform and prepares MD into MdCache.
    const uint64_t args279[1] = { env.txnAddr };
    const int h279 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    s.check(h279 == 1 && ret == kWillPerform && env.mdPrepareCount == 1u && env.mdcSt.prepared == 1u,
            "slot 279 returns kWillPerform and prepares MD into MdCache");
    // Second submit hits MdCache without re-preparing.
    const int h279Hit = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    s.check(h279Hit == 1 && env.mdPrepareCount == 1u && env.mdcSt.hits == 1u,
            "slot 279 reuses prepared MD on cache hit");

    // 6. Slot 277 (performTransaction): blits all 8 rows to console and stamps VBL on txn.
    const uint64_t args277[1] = { env.txnAddr };
    const int h277 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args277, 1u, &ret);
    uint64_t vblT = 0ull, vblNext = 0ull;
    s.check(h277 == 1 && ret == 0ull && env.lastPerfReason == kPfCopied && env.consoleWrites == 8u,
            "slot 277 copies all 8 rows to console");
    s.check(env.vblWroteCount == 1u &&
            env.rd64(env.txnAddr + kTxnVblTime, &vblT) &&
            vblT == env.nowAbs + env.vblDelayNs - env.vblPeriodNs && vblT <= env.nowAbs &&
            env.rd64(env.txnAddr + kTxnVblNext, &vblNext) &&
            vblNext == env.nowAbs + env.vblDelayNs && vblNext == vblT + env.vblPeriodNs,
            "slot 277 writes completed VBL timestamp <= nowAbs and upcoming next into transaction");
    const uint8_t *src = env.mem.locate(env.srcAddr, sizeof(env.consoleBuf));
    s.check(std::memcmp(env.consoleBuf, src, sizeof(env.consoleBuf)) == 0,
            "slot 277 copied exact pixel bytes to console");

    // 7. Slot 278 (isTransactionComplete): returns 1.
    const uint64_t args278[1] = { env.txnAddr };
    const int h278 = hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, args278, 1u, &ret);
    s.check(h278 == 1 && ret == 1ull, "slot 278 returns complete=1");

    // 8. MdCache read-only vs shared-backing bidirectional wire discipline.
    mdc_teardown(env);
    s.check(!env.mdCompletedWritable, "ordinary DisplayPipe cache completes its read-only wire");
    env.sharedBacking = true;
    s.check(submit_prepare(env, env.pipeAddr, env.txnAddr) == kMdFilled && env.mdPreparedWritable,
            "tracked shared backing is wired bidirectionally before DisplayPipe reads it");
    mdc_teardown(env);
    s.check(env.mdCompletedWritable, "tracked shared backing completes its original writable wire");
    (void)submit_prepare(env, env.pipeAddr, env.txnAddr);

    // 9. Resource slot 62 (0xC0 display IOSurface): writes allocSize & bpr, honors bit-4 guard.
    const uint64_t out0Addr = 0xFFFFFF8000250000ull;
    const uint64_t out1Addr = 0xFFFFFF8000250008ull;
    env.mem.alloc(out0Addr, 0x100u);
    const uint64_t args62[2] = { out0Addr, out1Addr };
    const int h62 = res62_flow(env, env.resAddr, args62, 2u, &ret, true);
    uint64_t o0 = 0ull, o1 = 0ull;
    uint8_t scFlag = 0u;
    s.check(h62 == 1 && ret == 0ull && env.rd64(out0Addr, &o0) && env.rd64(out1Addr, &o1) &&
            o0 == sizeof(env.consoleBuf) && o1 == env.consoleStride,
            "res62_flow writes allocSize and bytesPerRow");
    s.check(env.rd8(env.resAddr + kResShortcutFlag, &scFlag) && (scFlag & kResShortcutBit) != 0u,
            "res62_flow sets prepared shortcut when bit 4 clear");
    env.mem.wr<uint8_t>(env.resAddr + kResShortcutFlag, 0u);
    env.mem.wr<uint8_t>(env.smAddr + kSmFlags, kSmBit4);
    s.check(res62_flow(env, env.resAddr, args62, 2u, &ret, true) == 1 && env.lastRes62Plan.shortcutRefused &&
            env.rd8(env.resAddr + kResShortcutFlag, &scFlag) && (scFlag & kResShortcutBit) == 0u,
            "res62_flow refuses shortcut when SysMemory+0xc bit 4 set");

    // 10. Mode-change one-shot exemption prevents slot-267 K3 crash-loop disarm.
    guard_reset(env.guardSt);
    mode_change_arm_flow(env);
    env.nowNs += 100000000ull;
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    s.check(env.isArmed && env.modeChangeExempts == 1u && env.guardSt.n == 0u,
            "mode_change exemption prevents slot 267 from incrementing crash guard");

    // 11. Reload window tolerates WindowServer close without consuming re-arm budget;
    // outside reload window, bounded re-arm handles 2 respawns and 3rd close auto-disarms.
    reload_open_flow(env);
    s.check(!ws_client_closed_flow(env, true) && env.isArmed && env.wsRearmSt.count == 0u,
            "reload window tolerates WS client close without consuming re-arm budget");
    env.nowNs += kReloadWindowNs + 1000ull;
    s.check(!ws_client_closed_flow(env, false) && env.isArmed && env.wsRearmSt.count == 0u,
            "non-WS client close does not disarm or consume re-arm budget");
    // Exhaust bounded re-arm budget (2 respawns), then verify 3rd close auto-disarms + notifies FB.
    for (uint32_t r = 0u; r < kWsRearmBudget; ++r) {
        s.check(!ws_client_closed_flow(env, true) && !env.isArmed && ws_rearm_pending(env.wsRearmSt) &&
                env.wsRearmSt.count == r + 1u && env.accelUnavailCalls == 0u,
                "WS close within budget enters re-arm pending without auto-disarm");
        env.callerPid = 300 + static_cast<int32_t>(r);
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                env.isArmed && !ws_rearm_pending(env.wsRearmSt),
                "respawned WS slot 267 cleanly re-arms DisplayPipe");
    }
    s.check(ws_client_closed_flow(env, true) && !env.isArmed && env.lastAutoCause == kAdWsClose &&
            env.accelUnavailCalls == 1u &&
            std::strcmp(env.publishedAutoCause, auto_cause_name(kAdWsClose)) == 0,
            "WS close after budget exhaustion auto-disarms and triggers accel-unavailable fallback");

    // 12. Re-arm, prepare MD, then hung_latched_flow disarms and leaks MD instead of unpreparing.
    s.check(arm_flow(env, 1ull) == kOk && env.isArmed, "re-arm succeeds before hang");
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    const uint32_t unprepBefore = env.mdUnprepareCount;
    env.isHung = true;
    s.check(hung_latched_flow(env) && !env.isArmed && env.lastAutoCause == kAdHung &&
            env.mdUnprepareCount == unprepBefore && env.mdcSt.leaked >= 1u,
            "hung_latched_flow disarms and leaks MdCache under HUNG");

    // 13. Withdraw cleanup disarms, releases MdCache, and forgets pipes when not hung.
    env.isHung = false;
    s.check(arm_flow(env, 1ull) == kOk, "re-arm succeeds after clearing mock hang");
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret);
    const uint32_t unprepPreWithdraw = env.mdUnprepareCount;
    withdraw_flow(env);
    s.check(!env.isArmed && env.nPipes == 0u && env.mdUnprepareCount == unprepPreWithdraw + 1u,
            "withdraw_flow disarms, clears pipes, and releases MdCache");
}

void test_adopt_null_pipe_refusal(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();
    env.probeNullPipe = true;
    const uint32_t st = adopt_flow(env);
    s.check(st == kNullPipe && env.nullPipeNotes == 1u && !env.adopted,
            "adopt_flow fails closed with kNullPipe when family stores NULL pipe");
}

void test_multipipe_adopt_present_and_vbl(Suite &s) {
    // 1. Single-display refuses 2 pipes when no secondary nub is published (zero regression).
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = false;
        env.probeInstallsSecondPipe = true;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted,
                "single-display (maxPipes=1) refuses 2 pipes with kPipeMismatch");
    }

    // 2. Duplicate FB across two pipes is rejected fail-closed even when secondary nub is published.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.probeDupFb = true;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted,
                "duplicate FB across pipes rejected with kPipeMismatch");
    }

    // 3. Boot single-pipe -> publish secondary nub -> refresh_pipes_flow -> independent presents & VBLs.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "initial primary pipe adopt + arm succeeds");
        s.check(env.pipeMap.count == 1u && pipe_map_disp_index(env.pipeMap, env.pipeAddr) == 0u,
                "primary pipe mapped to dispIndex 0");

        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        s.check(refresh_pipes_flow(env) == kOk, "refresh_pipes_flow adopts newly attached secondary pipe");
        s.check(env.pipeMap.count == 2u &&
                pipe_map_disp_index(env.pipeMap, env.pipeAddr) == 0u &&
                pipe_map_disp_index(env.pipeMap, env.pipe2Addr) == 1u,
                "pipeMap routes pipe0 -> dispIndex 0 and pipe1 -> dispIndex 1");

        // Slot 267 on secondary pipe returns distinct stand-in buffer.
        uint64_t ret = 0ull;
        const uint64_t args267[2] = { 0ull, env.resAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipe2Addr, args267, 2u, &ret) == 1 &&
                ret == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(env.standinBuf[1])),
                "slot 267 on secondary pipe returns dedicated stand-in slot");

        // Secondary pipe1 presents cleanly into secondary buffer without touching primary console.
        const uint64_t args279Pri[1] = { env.txnAddr };
        const uint64_t args279Sec[1] = { env.txn2Addr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipe2Addr, args279Sec, 1u, &ret) == 1 &&
                ret == kWillPerform && env.mdPrepareCount == 1u,
                "secondary pipe1 submits and prepares MD");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, args279Sec, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.secWrites == 8u && env.consoleWrites == 0u,
                "secondary pipe1 copies 8 rows into secondary buffer without touching primary console");

        // Verify per-pipe VBL periods: pipe1 got 120 Hz (vblPeriodNs2), pipe0 gets 60 Hz (vblPeriodNs).
        uint64_t t2 = 0ull, next2 = 0ull;
        s.check(env.rd64(env.txn2Addr + kTxnVblTime, &t2) &&
                t2 == env.nowAbs + env.vblDelayNs2 - env.vblPeriodNs2 && t2 <= env.nowAbs &&
                env.rd64(env.txn2Addr + kTxnVblNext, &next2) &&
                next2 == env.nowAbs + env.vblDelayNs2 && next2 == t2 + env.vblPeriodNs2,
                "secondary pipe1 stamps its own completed 120 Hz VBL timing");

        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279Pri, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279Pri, 1u, &ret) == 1 &&
                env.consoleWrites == 8u,
                "primary pipe0 presents cleanly into console buffer");
        uint64_t t1 = 0ull, next1 = 0ull;
        s.check(env.rd64(env.txnAddr + kTxnVblTime, &t1) &&
                t1 == env.nowAbs + env.vblDelayNs - env.vblPeriodNs && t1 <= env.nowAbs &&
                env.rd64(env.txnAddr + kTxnVblNext, &next1) &&
                next1 == env.nowAbs + env.vblDelayNs && next1 == t1 + env.vblPeriodNs,
                "primary pipe0 stamps its own completed 60 Hz VBL timing");
    }
}

void test_crash_guard_same_pid_vs_restart_loop(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();
    s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk && env.isArmed,
            "adopt and arm before crash-guard check");

    uint64_t ret = 0ull;
    const uint64_t args267[2] = { 0ull, env.resAddr };

    // Six rapid slot-267 calls within 3 ms from the same live WindowServer PID
    // (virtual framebuffer probing at cold boot) must stay armed at n == 1.
    env.callerPid = 214;
    for (int i = 0; i < 6; ++i) {
        env.nowNs += 500000ull; // +0.5 ms
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1,
                "same-PID slot 267 handled");
    }
    s.check(env.isArmed && env.guardSt.n == 1u && env.autoDisarms == 0u,
            "same-PID slot 267 burst does not trip CrashGuard");

    // Two subsequent respawned WindowServer PIDs within kGuardWindowNs DO trip kAdGuard.
    env.callerPid = 290;
    env.nowNs += 2000000000ull; // +2 s
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    s.check(env.isArmed && env.guardSt.n == 2u,
            "second distinct WindowServer PID advances CrashGuard to 2");

    env.callerPid = 340;
    env.nowNs += 2000000000ull; // +2 s
    (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret);
    uint8_t gateAfterGuard = 0xffu;
    s.check(!env.isArmed && env.guardSt.n == 3u && env.lastAutoCause == kAdGuard &&
            env.rd8(env.accelAddr + kAccelPipeGate, &gateAfterGuard) && gateAfterGuard == 0u &&
            env.accelUnavailCalls == 1u &&
            env.publishedAutoCause != nullptr &&
            std::strcmp(env.publishedAutoCause, auto_cause_name(kAdGuard)) == 0,
            "third distinct WindowServer PID within window trips kAdGuard auto-disarm and notifies FB");
}

void test_bounded_ws_rearm_and_fallback(Suite &s) {
    // 1. Pure re-arm budget policy checks.
    static_assert(kWsRearmBudget == 2u, "WS respawn re-arm budget must be 2");
    s.check(ws_close_can_rearm(0u, false) && ws_close_can_rearm(1u, false) &&
            !ws_close_can_rearm(2u, false) && !ws_close_can_rearm(0u, true),
            "ws_close_can_rearm enforces budget=2 and refuses hung GPU");
    s.check(std::strcmp(auto_cause_name(kAdNone), "none") == 0,
            "auto_cause_name(kAdNone) returns canonical \"none\"");

    // 2. Full 2-respawn recovery + 3rd-crash permanent auto-disarm with scanout release,
    // pipe+kPipeActive clearing, MdCache teardown, guard reset, and Garnet,AutoDisarmCause sync.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk &&
                env.publishedAutoCause != nullptr &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "initial birth-arm publishes Garnet,AutoDisarmCause = none");

        uint64_t ret = 0ull;
        const uint64_t args267[2] = { 0ull, env.resAddr };
        const uint64_t args279[1] = { env.txnAddr };
        env.callerPid = 200;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1,
                "initial WS #0 registers pipe and prepares MD");

        // Crash #1 (budget 0 -> 1): soft-disarms, keeps +0xccf=1, clears pipe+kPipeActive/guard/MdCache.
        const uint32_t unprepBefore = env.mdUnprepareCount;
        s.check(!ws_client_closed_flow(env, true), "WS crash #1 consumes bounded re-arm instead of auto-disarm");
        auto permDisarm = [&]() {
            return !env.isHung && env.adopted && !env.isArmed && !ws_rearm_pending(env.wsRearmSt);
        };
        uint8_t gateByte = 0u, activeByte = 1u;
        s.check(!env.isArmed && ws_rearm_pending(env.wsRearmSt) && env.wsRearmSt.count == 1u &&
                !permDisarm() &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 1u &&
                env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 0u &&
                env.resetWsaaDeferCalls == 1u &&
                env.mdUnprepareCount == unprepBefore + 1u &&
                env.guardSt.n == 0u && env.guardSt.lastPid == 0 &&
                env.accelUnavailCalls == 0u &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "WS crash #1 cleanly resets pipe/guard/MD/WSAA defer without triggering permanent disarm");

        // Stray performTransaction during pending window is cleanly skipped.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfDisarmed,
                "late performTransaction while re-arm pending returns kPfDisarmed");

        // Respawn #1 calls slot 267 -> re-arms DisplayPipe and restores normal presentation.
        env.callerPid = 301;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                env.rd8(env.pipeAddr + kPipeActive, &activeByte) && activeByte == 1u &&
                env.guardSt.n == 1u && env.guardSt.lastPid == 301 &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "respawn #1 slot 267 re-arms DisplayPipe and keeps Garnet,AutoDisarmCause = none");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied,
                "respawn #1 presents frames normally after re-arm");

        // Crash #2 (budget 1 -> 2) + Respawn #2 re-arms cleanly.
        s.check(!ws_client_closed_flow(env, true) && env.wsRearmSt.count == 2u &&
                env.resetWsaaDeferCalls == 2u &&
                env.accelUnavailCalls == 0u,
                "WS crash #2 consumes 2nd re-arm slot and resets primary WSAA defer");
        env.callerPid = 401;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 267u, env.pipeAddr, args267, 2u, &ret) == 1 &&
                env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "respawn #2 slot 267 re-arms DisplayPipe");

        // Crash #3 (count == 2 >= budget): permanent auto-disarm + +0xccf=0 + onAccelUnavailable().
        s.check(ws_client_closed_flow(env, true) && !env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                permDisarm() &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 0u &&
                env.lastAutoCause == kAdWsClose && env.accelUnavailCalls == 1u &&
                std::strcmp(env.publishedAutoCause, auto_cause_name(kAdWsClose)) == 0,
                "WS crash #3 exhausts budget, latches permanent disarm, disarms +0xccf, and invokes onAccelUnavailable");

        // Monotonicity: ws_rearm_count never resets on explicit arm_flow(1).
        s.check(arm_flow(env, 1ull) == kOk && env.wsRearmSt.count == 2u &&
                std::strcmp(env.publishedAutoCause, "none") == 0,
                "ws_rearm_count stays monotonic across manual arm_flow(1)");
    }

    // 3. Consecutive WS crashes BEFORE slot 267 still consume budget and auto-disarm on 3rd crash.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk, "setup crash-while-pending");
        s.check(!ws_client_closed_flow(env, true) && ws_rearm_pending(env.wsRearmSt) && env.wsRearmSt.count == 1u,
                "crash #1 enters pending");
        s.check(!ws_client_closed_flow(env, true) && ws_rearm_pending(env.wsRearmSt) && env.wsRearmSt.count == 2u,
                "crash #2 while still pending consumes 2nd re-arm slot");
        uint8_t gateByte = 0xffu;
        s.check(ws_client_closed_flow(env, true) && !ws_rearm_pending(env.wsRearmSt) &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 0u &&
                env.lastAutoCause == kAdWsClose && env.accelUnavailCalls == 1u,
                "crash #3 while pending auto-disarms +0xccf=0 and notifies FB");
    }

    // 4. HUNG latch while ws_rearm_pending immediately disarms +0xccf=0 and invokes onAccelUnavailable.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk, "setup hung-while-pending");
        s.check(!ws_client_closed_flow(env, true) && ws_rearm_pending(env.wsRearmSt),
                "crash #1 enters pending before HUNG");
        env.isHung = true;
        uint8_t gateByte = 0xffu;
        s.check(hung_latched_flow(env) && !env.isArmed && !ws_rearm_pending(env.wsRearmSt) &&
                env.rd8(env.accelAddr + kAccelPipeGate, &gateByte) && gateByte == 0u &&
                env.lastAutoCause == kAdHung && env.accelUnavailCalls == 1u &&
                std::strcmp(env.publishedAutoCause, auto_cause_name(kAdHung)) == 0,
                "hung_latched_flow disarms pending re-arm, publishes kAdHung, and invokes onAccelUnavailable");
        // Subsequent hung_latched_flow call is idempotent (no duplicate fallback).
        s.check(!hung_latched_flow(env) && env.accelUnavailCalls == 1u,
                "duplicate hung_latched_flow is idempotent");
    }
}

void test_format_conversion_and_transition_guard(Suite &s) {
    // 1. Exact pure integer BGRA8 <-> ARGB2101010 ('l10r') conversions.
    s.check(bgra8_to_l10r(0x00000000u) == 0x00000000u, "bgra8_to_l10r transparent black");
    s.check(bgra8_to_l10r(0xFF000000u) == 0xC0000000u,
            "bgra8_to_l10r opaque black maps to pure 10-bit black (0 red)");
    s.check(bgra8_to_l10r(0xFFFF0000u) == 0xFFF00000u, "bgra8_to_l10r pure red");
    s.check(bgra8_to_l10r(0xFF00FF00u) == 0xC00FFC00u, "bgra8_to_l10r pure green");
    s.check(bgra8_to_l10r(0xFF0000FFu) == 0xC00003FFu, "bgra8_to_l10r pure blue");
    s.check(bgra8_to_l10r(0xFFFFFFFFu) == 0xFFFFFFFFu, "bgra8_to_l10r pure white");
    s.check(bgra8_to_l10r(0xFF804020u) == ((3u << 30) | (0x202u << 20) | (0x101u << 10) | 0x080u),
            "bgra8_to_l10r bit-replicates mid-range RGB");

    s.check(l10r_to_bgra8(0x00000000u) == 0x00000000u, "l10r_to_bgra8 transparent black");
    s.check(l10r_to_bgra8(0xC0000000u) == 0xFF000000u, "l10r_to_bgra8 opaque black");
    s.check(l10r_to_bgra8(0xFFF00000u) == 0xFFFF0000u, "l10r_to_bgra8 pure red");
    s.check(l10r_to_bgra8(0xC00FFC00u) == 0xFF00FF00u, "l10r_to_bgra8 pure green");
    s.check(l10r_to_bgra8(0xC00003FFu) == 0xFF0000FFu, "l10r_to_bgra8 pure blue");
    s.check(l10r_to_bgra8(0xFFFFFFFFu) == 0xFFFFFFFFu, "l10r_to_bgra8 pure white");

    // 2. Format admission matrix (including pure-integer 'RGhA' and 'w30r' XR10 fallback).
    s.check(copy_op_for_formats(kFmtBGRA, kPlaneFmtARGB8888) == kCopyRaw &&
            copy_op_for_formats(kFmtL10R, kPlaneFmtARGB2101010) == kCopyRaw &&
            copy_op_for_formats(kFmtBGRA, kPlaneFmtARGB2101010) == kCopyBgraToL10r &&
            copy_op_for_formats(kFmtL10R, kPlaneFmtARGB8888) == kCopyL10rToBgra &&
            copy_op_for_formats(kFmtW30R, kPlaneFmtARGB8888) == kCopyW30rToBgra &&
            copy_op_for_formats(kFmtW30R, kPlaneFmtARGB2101010) == kCopyW30rToL10r &&
            copy_op_for_formats(kFmtRGhA, kPlaneFmtARGB8888) == kCopyRghaToBgra &&
            copy_op_for_formats(kFmtRGhA, kPlaneFmtARGB2101010) == kCopyRghaToL10r,
            "copy_op_for_formats routes BGRA, l10r, w30r (XR10), and RGhA onto 8-bit and 10-bit planes");
    s.check(copy_op_for_formats(kFmtBGRA, 0u) == kCopyReject &&
            copy_op_for_formats(kFmtBGRA, 14u) == kCopyReject &&
            copy_op_for_formats(0x34323076u /* '420v' */, kPlaneFmtARGB2101010) == kCopyReject,
            "copy_op_for_formats fails closed on unknown plane or surface formats");
    s.check(source_admitted(0ull, 1u, kFmtRGhA, 8u, kPlaneFmtARGB8888) &&
            source_admitted(0ull, 1u, kFmtRGhA, 8u, kPlaneFmtARGB2101010) &&
            source_admitted(0ull, 1u, kFmtW30R, 4u, kPlaneFmtARGB8888) &&
            source_admitted(0ull, 1u, kFmtW30R, 4u, kPlaneFmtARGB2101010) &&
            !source_admitted(0ull, 1u, kFmtW30R, 8u, kPlaneFmtARGB2101010) &&
            !source_admitted(0ull, 1u, kFmtRGhA, 4u, kPlaneFmtARGB2101010) &&
            !source_admitted(0ull, 1u, kFmtBGRA, 8u, kPlaneFmtARGB8888),
            "source_admitted enforces exact bpe=8 for RGhA and bpe=4 for BGRA/l10r/w30r");
    // Pure integer XR10 ('w30r') decode: <384 clamps to 0, 384 -> 0, 894 -> peak, >894 clamps to peak.
    {
        const uint32_t w30rNeg   = (0u << 20) | (200u << 10) | 384u;     // (-0.75, -0.36, 0.0) -> black
        const uint32_t w30rWhite = (894u << 20) | (894u << 10) | 894u;   // (1.0, 1.0, 1.0) -> SDR white
        const uint32_t w30rEdr   = (1023u << 20) | (639u << 10) | 384u;  // (1.25, 0.5, 0.0) -> (max, mid, 0)
        s.check(w30r_to_bgra8(w30rNeg) == 0xFF000000u &&
                w30r_to_bgra8(w30rWhite) == 0xFFFFFFFFu &&
                w30r_to_bgra8(w30rEdr) == 0xFFFF8000u,
                "w30r_to_bgra8 decodes XR10 bias=384 scale=510 accurately in pure integer");
        s.check(w30r_to_l10r(w30rNeg) == 0xC0000000u &&
                w30r_to_l10r(w30rWhite) == 0xFFFFFFFFu &&
                w30r_to_l10r(w30rEdr) == ((0x3u << 30) | (1023u << 20) | (512u << 10) | 0u),
                "w30r_to_l10r decodes XR10 bias=384 scale=510 accurately in pure integer");
    }
    // Pure integer FP16 decoder edge cases (0.0, 0.5, 1.0, >1.0, negative, NaN, +Inf).
    s.check(fp16_to_unorm16(0x0000u) == 0u &&
            fp16_to_unorm16(0x8000u) == 0u &&
            fp16_to_unorm16(0xBC00u) == 0u &&
            fp16_to_unorm16(0x7E00u) == 0u &&
            fp16_to_unorm16(0x3800u) == 32768u &&
            fp16_to_unorm16(0x3C00u) == 65535u &&
            fp16_to_unorm16(0x4000u) == 65535u &&
            fp16_to_unorm16(0x7C00u) == 65535u,
            "fp16_to_unorm16 handles 0, -0, neg, NaN, 0.5, 1.0, 2.0, +Inf in pure integer");
    s.check(rgha_to_bgra8(0x3C00u, 0x0000u, 0x3800u, 0x3C00u) == 0xFFFF0080u &&
            rgha_to_l10r(0x3C00u, 0x0000u, 0x3C00u, 0x3C00u) == 0xFFF003FFu,
            "rgha_to_bgra8 and rgha_to_l10r pack exact channels");

    MockEnv env;
    env.setupDefaultObjects();
    s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
            "adopt and arm for format/transition tests");
    uint64_t ret = 0ull;
    const uint64_t args279[1] = { env.txnAddr };
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1,
            "submitTransaction prepares MD");

    auto fillPixels = [&](const uint32_t *pattern, size_t nPat) {
        uint8_t *src = env.mem.locate(env.srcAddr, sizeof(env.consoleBuf));
        const size_t totalPx = sizeof(env.consoleBuf) / 4u;
        for (size_t i = 0u; i < totalPx; ++i) {
            const uint32_t v = pattern[i % nPat];
            std::memcpy(src + i * 4u, &v, 4u);
        }
    };
    auto readConsolePx = [&](size_t idx) -> uint32_t {
        uint32_t v = 0u;
        std::memcpy(&v, env.consoleBuf + idx * 4u, 4u);
        return v;
    };

    // 3. BGRA8 source onto live 10-bit plane (fmt=10) converts in-place (0xFF000000 -> 0xC0000000).
    const uint32_t bgraPat[5] = { 0xFF000000u, 0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu };
    const uint32_t l10rPat[5] = { 0xC0000000u, 0xFFF00000u, 0xC00FFC00u, 0xC00003FFu, 0xFFFFFFFFu };
    fillPixels(bgraPat, 5u);
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtBGRA);
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied && env.consoleWrites == 8u,
            "BGRA8 onto fmt=10 plane succeeds via in-place conversion");
    bool convOk = true;
    for (size_t i = 0u; i < sizeof(env.consoleBuf) / 4u; ++i) {
        if (readConsolePx(i) != l10rPat[i % 5u]) { convOk = false; break; }
    }
    s.check(convOk, "BGRA8 -> ARGB2101010 wrote exact 10-bit black/R/G/B/white pixels");

    // 4. 'l10r' source onto live 10-bit plane (fmt=10) performs direct raw copy.
    fillPixels(l10rPat, 5u);
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtL10R);
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied,
            "l10r onto fmt=10 plane succeeds via raw copy");
    s.check(std::memcmp(env.consoleBuf, env.mem.locate(env.srcAddr, sizeof(env.consoleBuf)),
                        sizeof(env.consoleBuf)) == 0,
            "l10r raw copy preserves exact 10-bit bytes");

    // 5. 'l10r' source onto live 8-bit plane (fmt=8) converts 10->8 in-place.
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied,
            "l10r onto fmt=8 plane succeeds via 10->8 conversion");
    bool downOk = true;
    for (size_t i = 0u; i < sizeof(env.consoleBuf) / 4u; ++i) {
        if (readConsolePx(i) != bgraPat[i % 5u]) { downOk = false; break; }
    }
    s.check(downOk, "l10r -> BGRA8 wrote exact 8-bit black/R/G/B/white pixels");

    // 6. Active modeset/depth transition skips console_write (kPfTransition) while still stamping VBL.
    const uint64_t writesBefore = env.consoleWrites;
    const uint32_t vblsBefore = env.vblWroteCount;
    env.transitionBusy = true;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfTransition && env.consoleWrites == writesBefore &&
            env.vblWroteCount == vblsBefore + 1u,
            "transition_busy skips console writes while still stamping VBL");
    env.transitionBusy = false;

    // 7. Unknown plane format and unsupported source FourCC fail closed with kPfFormat.
    env.primaryPlaneFmt = 0u;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfFormat && env.consoleWrites == writesBefore,
            "unknown live plane format fails closed with kPfFormat");
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, 0x34323076u); // '420v' planar YCbCr
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfFormat && env.consoleWrites == writesBefore,
            "unsupported source format ('420v') fails closed with kPfFormat");
    // 'RGhA' with wrong bpe=4 fails closed with kPfFormat.
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfFormat && env.consoleWrites == writesBefore,
            "RGhA with mismatched bpe=4 fails closed with kPfFormat");

    // 8. Pure-integer 'RGhA' (bpe=8) fallback converts cleanly onto both 10-bit and 8-bit planes.
    const uint64_t rghaSrcAddr = 0xFFFFFF8000300000ull;
    const uint64_t rghaBpr = static_cast<uint64_t>(env.consoleW) * 8ull;
    const uint64_t rghaBytes = rghaBpr * static_cast<uint64_t>(env.consoleH);
    env.mem.alloc(rghaSrcAddr, rghaBytes);
    uint8_t *rghaSrc = env.mem.locate(rghaSrcAddr, rghaBytes);
    const uint16_t rghaPx[4] = { 0x3C00u, 0x0000u, 0x3C00u, 0x3C00u }; // R=1, G=0, B=1, A=1
    const size_t totalRghaPx = static_cast<size_t>(env.consoleW) * static_cast<size_t>(env.consoleH);
    for (size_t i = 0u; i < totalRghaPx; ++i) {
        std::memcpy(rghaSrc + i * 8u, rghaPx, 8u);
    }
    env.srcAddr = rghaSrcAddr;
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
    env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
    env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied && readConsolePx(0u) == 0xFFF003FFu &&
            readConsolePx(totalRghaPx - 1u) == 0xFFF003FFu,
            "RGhA (bpe=8) onto fmt=10 plane converts cleanly in pure integer");
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied && readConsolePx(0u) == 0xFFFF00FFu &&
            readConsolePx(totalRghaPx - 1u) == 0xFFFF00FFu,
            "RGhA (bpe=8) onto fmt=8 plane converts cleanly in pure integer");
}

void test_adopt_mismatch_retry(Suite &s) {
    s.check(adopt_status_retryable(kPipeMismatch) &&
            !adopt_status_retryable(kNullPipe) &&
            !adopt_status_retryable(kPipeNotOurs) &&
            !adopt_status_retryable(kNoPipe) &&
            !adopt_status_retryable(kOk),
            "adopt_status_retryable selects only transient kPipeMismatch");

    // 1. Transient kPipeMismatch heals after 3 retries -> adopt_flow succeeds.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 3u;
        const uint32_t st = adopt_flow(env);
        s.check(st == kOk && env.adopted && env.capsPublished &&
                env.adoptRetryWaits == 3u && env.adoptRetryNotes == 1u &&
                env.lastAdoptRetryCount == 3u && env.lastAdoptRetryVerdict == kOk,
                "adopt_flow recovers from transient kPipeMismatch after 3 bounded retries");
    }

    // 2. Transient kPipeMismatch on secondary pipe during refresh_pipes_flow heals on retry 2.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && env.adoptRetryWaits == 0u,
                "initial adopt succeeds without retry when links are already ready");
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 2u;
        const uint32_t st = refresh_pipes_flow(env);
        s.check(st == kOk && env.pipeMap.count == 2u &&
                env.adoptRetryWaits == 2u && env.lastAdoptRetryVerdict == kOk,
                "refresh_pipes_flow recovers from transient secondary kPipeMismatch after 2 retries");
    }

    // 3. Permanent kPipeMismatch stays bounded by kAdoptMismatchMaxRetries / 1000 ms and fails closed.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 0u; // never heals
        const uint64_t tStart = env.nowNs;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted && !env.capsPublished &&
                env.adoptRetryWaits == kAdoptMismatchMaxRetries &&
                env.lastAdoptRetryCount == kAdoptMismatchMaxRetries &&
                env.lastAdoptRetryVerdict == kPipeMismatch &&
                (env.nowNs - tStart) == static_cast<uint64_t>(kAdoptMismatchRetryMaxMs) * 1000000ull,
                "permanent kPipeMismatch exhausts bounded 1000 ms retry window and fails closed");
    }

    // 4. Hang latched during retry aborts immediately instead of spinning to 1000 ms.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeStaleLinks = true;
        env.staleLinksRetriesLeft = 0u;
        env.hangOnRetryCount = 2u;
        const uint32_t st = adopt_flow(env);
        s.check(st == kPipeMismatch && !env.adopted && env.adoptRetryWaits == 2u &&
                env.lastAdoptRetryCount == 1u && env.lastAdoptRetryVerdict == kPipeMismatch,
                "GPU hang mid-retry aborts adopt_flow retry loop immediately");
    }

    // 5. Non-retryable kNullPipe fails immediately with zero retry waits.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.probeNullPipe = true;
        const uint32_t st = adopt_flow(env);
        s.check(st == kNullPipe && env.adoptRetryWaits == 0u && env.adoptRetryNotes == 0u,
                "kNullPipe fails immediately without entering kPipeMismatch retry loop");
    }
}

void test_rgha_fallback_multidisplay_and_edge_values(Suite &s) {
    // 1. Direct pure-integer FP16 edge clamping: highlights >1.0, +Inf, negatives, -Inf, NaN, subnormals, mid-gray.
    s.check(fp16_to_unorm16(0x0000u) == 0u &&       // +0.0
            fp16_to_unorm16(0x8000u) == 0u &&       // -0.0
            fp16_to_unorm16(0xB800u) == 0u &&       // -0.5 -> clamp 0
            fp16_to_unorm16(0xC000u) == 0u &&       // -2.0 -> clamp 0
            fp16_to_unorm16(0xFC00u) == 0u &&       // -Inf -> clamp 0
            fp16_to_unorm16(0x7E00u) == 0u &&       // qNaN -> clamp 0
            fp16_to_unorm16(0x0001u) == 0u &&       // min subnormal -> 0
            fp16_to_unorm16(0x03FFu) == 0u &&       // max subnormal -> 0
            fp16_to_unorm16(0x3400u) == 16384u &&   // 0.25
            fp16_to_unorm16(0x3800u) == 32768u &&   // 0.50
            fp16_to_unorm16(0x3C00u) == 65535u &&   // 1.0
            fp16_to_unorm16(0x4000u) == 65535u &&   // 2.0 (EDR highlight) -> clamp max
            fp16_to_unorm16(0x4400u) == 65535u &&   // 4.0 (EDR highlight) -> clamp max
            fp16_to_unorm16(0x7C00u) == 65535u,     // +Inf -> clamp max
            "fp16_to_unorm16 handles EDR >1.0, +Inf, negatives, NaN, subnormals, and mid-gray");

    // Verify exact pixel conversions for mixed edge values on both 8-bpc BGRA8 and 10-bpc ARGB2101010.
    // Pixel A: R=2.0 (clamp max), G=0.5 (128/512), B=-0.5 (clamp 0), A=1.0 (255/3)
    s.check(rgha_to_bgra8(0x4000u, 0x3800u, 0xB800u, 0x3C00u) == 0xFFFF8000u &&
            rgha_to_l10r(0x4000u, 0x3800u, 0xB800u, 0x3C00u) == ((3u << 30) | (1023u << 20) | (512u << 10) | 0u),
            "rgha_to_{bgra8,l10r} clamps >1.0 highlights and negatives cleanly");
    // Pixel B: R=NaN (0), G=subnormal (0), B=0.25 (64/256), A=+Inf (255/3)
    s.check(rgha_to_bgra8(0x7E00u, 0x03FFu, 0x3400u, 0x7C00u) == 0xFF000040u &&
            rgha_to_l10r(0x7E00u, 0x03FFu, 0x3400u, 0x7C00u) == ((3u << 30) | (0u << 20) | (0u << 10) | 256u),
            "rgha_to_{bgra8,l10r} clamps NaN and subnormals to 0 and preserves 0.25");

    // 2. End-to-end disp:perform 'RGhA' simulation with non-trivial padded row pitch across:
    //    primary 8-bpc SDR -> primary 10-bpc -> secondary 8-bpc display -> primary 8-bpc fallback.
    MockEnv env;
    env.secondaryPublished = true;
    env.probeInstallsSecondPipe = true;
    env.setupDefaultObjects();
    s.check(adopt_flow(env) == kOk && env.pipeMap.count == 2u && arm_flow(env, 1ull) == kOk,
            "dual-display RGhA fallback simulation adopts and arms primary and secondary pipes");

    const uint64_t rghaSrcAddr = 0xFFFFFF8000380000ull;
    const uint64_t padBytes = 64ull; // non-trivial padded row pitch
    const uint64_t rghaBpr = static_cast<uint64_t>(env.consoleW) * 8ull + padBytes;
    const uint64_t rghaBytes = rghaBpr * static_cast<uint64_t>(env.consoleH);
    env.mem.alloc(rghaSrcAddr, rghaBytes);
    uint8_t *rghaSrc = env.mem.locate(rghaSrcAddr, rghaBytes);
    std::memset(rghaSrc, 0xAA, static_cast<size_t>(rghaBytes)); // poison padding bytes

    const uint16_t pxHighlight[4] = { 0x4000u, 0x3800u, 0xB800u, 0x3C00u }; // R=2.0, G=0.5, B=-0.5, A=1.0
    const uint16_t pxNanSub[4]    = { 0x7E00u, 0x03FFu, 0x3400u, 0x7C00u }; // R=NaN, G=sub, B=0.25, A=+Inf
    for (uint32_t y = 0u; y < env.consoleH; ++y) {
        uint8_t *row = rghaSrc + static_cast<uint64_t>(y) * rghaBpr;
        for (uint32_t x = 0u; x < env.consoleW; ++x) {
            const uint16_t *px = ((x + y) & 1u) == 0u ? pxHighlight : pxNanSub;
            std::memcpy(row + static_cast<size_t>(x) * 8u, px, 8u);
        }
    }

    env.srcAddr = rghaSrcAddr;
    env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
    env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
    env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
    env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);

    auto readBufPx = [](const uint8_t *buf, uint32_t stride, uint32_t x, uint32_t y) -> uint32_t {
        uint32_t px = 0u;
        std::memcpy(&px, buf + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u, 4u);
        return px;
    };

    const uint64_t args279[1] = { env.txnAddr };
    uint64_t ret = 0ull;

    // Submit once (slot 279) so the MD is prepared in MdCache before perform (slot 277).
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, args279, 1u, &ret) == 1,
            "submit prepares RGhA MD in MdCache for perform fallback");

    // 2a. Primary 8-bpc SDR (ARGB8888) with padded RGhA pitch
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == 0xFFFF8000u &&
            readBufPx(env.consoleBuf, env.consoleStride, 1u, 0u) == 0xFF000040u &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, env.consoleH - 1u) == 0xFF000040u &&
            readBufPx(env.consoleBuf, env.consoleStride, env.consoleW - 1u, env.consoleH - 1u) == 0xFFFF8000u,
            "padded RGhA onto primary 8-bpc SDR converts edge pixels cleanly across rows");

    // 2b. Primary 10-bpc (ARGB2101010) with padded RGhA pitch
    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    const uint32_t want10A = (3u << 30) | (1023u << 20) | (512u << 10) | 0u;
    const uint32_t want10B = (3u << 30) | (0u << 20) | (0u << 10) | 256u;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == want10A &&
            readBufPx(env.consoleBuf, env.consoleStride, 1u, 0u) == want10B &&
            readBufPx(env.consoleBuf, env.consoleStride, env.consoleW - 1u, env.consoleH - 1u) == want10A,
            "padded RGhA onto primary 10-bpc converts edge pixels cleanly across rows");

    // 2c. Secondary display (pipe2Addr, 8-bpc) presents RGhA independently
    std::memset(env.secBuf, 0, sizeof(env.secBuf));
    const uint64_t secWritesBefore = env.secWrites;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            env.secWrites > secWritesBefore &&
            readBufPx(env.secBuf, env.consoleStride, 0u, 0u) == 0xFFFF8000u &&
            readBufPx(env.secBuf, env.consoleStride, 1u, 0u) == 0xFF000040u,
            "secondary 8-bpc display converts padded RGhA fallback cleanly");

    // 2d. Primary 8-bpc RGhA fallback resumes cleanly after secondary present
    env.primaryPlaneFmt = kPlaneFmtARGB8888;
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == 0xFFFF8000u,
            "primary 8-bpc RGhA fallback resumes cleanly");

    // 2e. Under AGDC FLAT_ONLY (0x4000), CoreDisplay already writes wire-format BT.2020 ST.2084 PQ
    //     [0..1] values into 'RGhA' (identical to 'l10r'), so HDR10 CPU fallback quantizes directly via
    //     rgha_to_l10r without double-encoding PQ. Keep pure fp16_linear_to_pq10 / rgha_to_l10r_pq
    //     helpers unit-tested for future linear FP16 offloading.
    s.check(fp16_linear_to_pq10(0x0000u) == 0u &&      // 0.0 -> 0
            fp16_linear_to_pq10(0xB800u) == 0u &&      // negative -> 0
            fp16_linear_to_pq10(0x7E00u) == 0u &&      // NaN -> 0
            fp16_linear_to_pq10(0x3800u) == 521u &&    // 0.5 (101.5 nits) -> 521
            fp16_linear_to_pq10(0x3C00u) == 594u &&    // 1.0 (203 nits SDR white) -> 594 (NOT 1023)
            fp16_linear_to_pq10(0x4000u) == 669u &&    // 2.0 (406 nits) -> 669
            fp16_linear_to_pq10(0x4900u) == 848u &&    // 10.0 (2030 nits) -> 848
            fp16_linear_to_pq10(0x5229u) == 1023u &&   // >= 10,000 nits -> 1023
            fp16_linear_to_pq10(0x7C00u) == 1023u,     // +Inf -> 1023
            "fp16_linear_to_pq10 maps 203-nit linear FP16 to ST.2084 PQ without overexposure");

    const uint32_t pqSub = fp16_linear_to_pq10(0x03FFu);
    const uint32_t pqQtr = fp16_linear_to_pq10(0x3400u);
    const uint32_t wantPqA = (3u << 30) | (669u << 20) | (521u << 10) | 0u;
    const uint32_t wantPqB = (3u << 30) | (0u << 20) | (pqSub << 10) | pqQtr;
    s.check(pqSub > 0u && pqSub < 40u && pqQtr > 400u && pqQtr < 480u &&
            rgha_to_l10r_pq(0x4000u, 0x3800u, 0xB800u, 0x3C00u) == wantPqA &&
            rgha_to_l10r_pq(0x7E00u, 0x03FFu, 0x3400u, 0x7C00u) == wantPqB,
            "rgha_to_l10r_pq packs PQ-encoded channels with 2-bit alpha and preserves near-black shadow detail");

    // Parameterized refWhite parity for linear FP16 -> PQ10 fallback (203 bit-identical, 80..1000 monotonic).
    const uint32_t pq80   = fp16_linear_to_pq10(0x3C00u, 80u);
    const uint32_t pq203  = fp16_linear_to_pq10(0x3C00u, 203u);
    const uint32_t pq350  = fp16_linear_to_pq10(0x3C00u, 350u);
    const uint32_t pq1000 = fp16_linear_to_pq10(0x3C00u, 1000u);
    s.check(pq203 == 594u && pq80 >= 490u && pq80 <= 505u &&
            pq350 >= 648u && pq350 <= 660u &&
            pq1000 >= 765u && pq1000 <= 775u &&
            pq80 < pq203 && pq203 < pq350 && pq350 < pq1000 &&
            fp16_linear_to_pq10(0x0000u, 350u) == 0u &&
            fp16_linear_to_pq10(0x7E00u, 350u) == 0u &&
            fp16_linear_to_pq10(0x7C00u, 350u) == 1023u,
            "fp16_linear_to_pq10 supports configurable refWhite (80..1000 nits) with exact 203-nit parity");

    env.primaryPlaneFmt = kPlaneFmtARGB2101010;
    env.hwByDisp[0].hdr10Active = true;
    const uint32_t wantDirectA = rgha_to_l10r(0x4000u, 0x3800u, 0xB800u, 0x3C00u);
    const uint32_t wantDirectB = rgha_to_l10r(0x7E00u, 0x03FFu, 0x3400u, 0x7C00u);
    s.check(copy_op_for_formats(kFmtRGhA, kPlaneFmtARGB2101010, true) == kCopyRghaToL10r,
            "copy_op_for_formats keeps HDR10 RGhA on direct rgha_to_l10r (no double-PQ)");
    std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, args279, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfCopied &&
            readBufPx(env.consoleBuf, env.consoleStride, 0u, 0u) == wantDirectA &&
            readBufPx(env.consoleBuf, env.consoleStride, 1u, 0u) == wantDirectB &&
            readBufPx(env.consoleBuf, env.consoleStride, env.consoleW - 1u, env.consoleH - 1u) == wantDirectA,
            "disp:perform RGhA CPU fallback avoids double-PQ when pipe HDR10 is active");
    env.hwByDisp[0].hdr10Active = false;
}

void test_atomic_pipe_fb_map_fail_closed(Suite &s) {
    // Unmapped / empty PipeFbMap must fail closed to kInvalidDispIndex (never alias Display 0).
    PipeFbMap empty {};
    s.check(pipe_map_disp_index(empty, 0ull) == kInvalidDispIndex &&
            pipe_map_disp_index(empty, 0xFFFFFF8000130000ull) == kInvalidDispIndex,
            "pipe_map_disp_index fails closed to kInvalidDispIndex on empty map");

    AtomicPipeFbMap amap {};
    const uint64_t p0 = 0xFFFFFF8000130000ull;
    const uint64_t p1 = 0xFFFFFF8000131000ull;
    const uint64_t p2 = 0xFFFFFF8000132000ull;
    const uint64_t pUnknown = 0xFFFFFF8000139000ull;

    s.check(amap.lookup(0ull) == kInvalidDispIndex &&
            amap.lookup(p0) == kInvalidDispIndex &&
            amap.lookup(p2) == kInvalidDispIndex,
            "AtomicPipeFbMap empty lookup fails closed to kInvalidDispIndex");

    PipeFbMap m1 {};
    s.check(pipe_map_insert(m1, p0, 0xFFFFFF8000140000ull, 0u, 0u), "insert primary pipe");
    amap.commit(m1);
    s.check(amap.lookup(p0) == 0u &&
            amap.lookup(p1) == kInvalidDispIndex &&
            amap.lookup(p2) == kInvalidDispIndex,
            "AtomicPipeFbMap maps primary and rejects unmapped secondary pipes");

    // Atomic refresh from 1 -> 3 pipes (including offline slot 1 and active slot 2).
    PipeFbMap m3 {};
    s.check(pipe_map_insert(m3, p0, 0xFFFFFF8000140000ull, 0u, 0u) &&
            pipe_map_insert(m3, p1, 0xFFFFFF8000141000ull, 1u, 1u) &&
            pipe_map_insert(m3, p2, 0xFFFFFF8000142000ull, 2u, 2u),
            "insert 3-pipe map");
    amap.commit(m3);
    s.check(amap.lookup(p0) == 0u &&
            amap.lookup(p1) == 1u &&
            amap.lookup(p2) == 2u &&
            amap.lookup(pUnknown) == kInvalidDispIndex,
            "AtomicPipeFbMap preserves exact multi-head dispIndex and fails closed on unknown pipe");

    // Re-commit with updated OTG/FB still preserves exact mapping across double-buffer flips.
    amap.commit(m3);
    s.check(amap.lookup(p0) == 0u && amap.lookup(p1) == 1u && amap.lookup(p2) == 2u,
            "AtomicPipeFbMap repeated commits stay stable across buffer toggles");

    // Clear atomically reverts all lookups to kInvalidDispIndex (never 0u).
    amap.clear();
    s.check(amap.lookup(p0) == kInvalidDispIndex &&
            amap.lookup(p1) == kInvalidDispIndex &&
            amap.lookup(p2) == kInvalidDispIndex,
            "AtomicPipeFbMap clear fails closed to kInvalidDispIndex");
}

VramFlipIn make_valid_vram_flip_in() {
    VramFlipIn in {};
    in.hasBo         = true;
    in.vramValid     = true;
    in.writeGen      = 1ull;
    in.producerReady = true;
    in.seedKnown     = true;
    in.liveSeed      = 7u;
    in.syncedSeed    = 7u;
    in.gpuMc         = 0x0000010120000000ull; // >4 GiB 48-bit VRAM MC
    in.boSize        = 256u * 8u;
    in.vramPitch     = 256u;
    in.boWidth       = 64u;
    in.boHeight      = 8u;
    in.surfW         = 64u;
    in.surfH         = 8u;
    in.surfBpr       = 256u;
    in.surfBpe       = 4u;
    in.surfFmt       = kFmtBGRA;
    in.surfPlanes    = 0u;
    in.surfBase      = 0ull;
    in.pipeReady     = true;
    in.pipeW         = 64u;
    in.pipeH         = 8u;
    in.pipePitchPx   = 64u;
    in.pipeFmt       = kPlaneFmtARGB8888;
    in.pipeSwMode    = 0u;
    in.pipeDcc       = false;
    in.scanoutLo     = 0x0000010000000000ull;
    in.scanoutHi     = 0x0000050000000000ull;
    in.fallbackMc    = 0x0000010000200000ull;
    in.fallbackBytes = 256u * 8u;
    in.pipeVblArmed  = true;
    return in;
}

void test_vram_flip_pure_validation(Suite &s) {
    // 1. disp_flags bit (unified DisplayPipe VRAM flip is unconditional on 0.3.0).
    const uint32_t fl = disp_flags(true, true, true, true, false, true, 0u, true);
    s.check((fl & kFlagVramFlip) != 0u, "disp_flags exposes kFlagVramFlip when enabled");

    // 2. Dynamic linear format resolution for SDR BGRA, 10-bpc l10r/w30r/AB30, and linear FP16 RGhA.
    {
        const VramFlipFmtSpec fBgra = vram_flip_resolve_surface_format(kFmtBGRA, 4u);
        const VramFlipFmtSpec fL10r = vram_flip_resolve_surface_format(kFmtL10R, 4u);
        const VramFlipFmtSpec fW30r = vram_flip_resolve_surface_format(kFmtW30R, 4u);
        const VramFlipFmtSpec fAb30 = vram_flip_resolve_surface_format(kFmtAB30, 4u);
        const VramFlipFmtSpec fRgha = vram_flip_resolve_surface_format(kFmtRGhA, 8u);
        const VramFlipFmtSpec fBad  = vram_flip_resolve_surface_format(kFmtRGhA, 4u);
        s.check(fBgra.cnvcFmt == kPlaneFmtARGB8888 && fBgra.hubpFmt == kPlaneFmtARGB8888 && !fBgra.swapRb && !fBgra.isFp16,
                "BGRA resolves to CNVC=8 HUBP=8 without R/B swap");
        s.check(fL10r.cnvcFmt == kPlaneFmtARGB2101010 && !fL10r.swapRb && !fL10r.isPqEncoded,
                "l10r resolves to CNVC=10 without R/B swap or PQ flag");
        s.check(fW30r.cnvcFmt == 0u && fW30r.hubpFmt == 0u && fW30r.bpe == 0u && !fW30r.isPqEncoded,
                "w30r (Apple XR10) fails closed from direct raw HUBP=10 zero-copy flip");
        s.check(fAb30.cnvcFmt == kPlaneFmtARGB2101010 && fAb30.swapRb && !fAb30.isFp16,
                "AB30 resolves to CNVC=10 with HUBPRET R/B swap");
        s.check(fRgha.cnvcFmt == kPlaneFmtABGR16161616F && fRgha.hubpFmt == kPlaneFmtARGB16161616F &&
                fRgha.bpe == 8u && fRgha.swapRb && fRgha.isFp16,
                "RGhA resolves to CNVC=25 (never 24) + HUBP=24 + HUBPRET R/B swap + 8 BPE");
        s.check(fBad.cnvcFmt == 0u && fBad.bpe == 0u, "RGhA with wrong bpe=4 fails closed");
    }
    s.check(vram_flip_format_bpe(kFmtBGRA, 4u, kPlaneFmtARGB8888) == 4u &&
            vram_flip_format_bpe(kFmtBGRA, 4u, kPlaneFmtARGB2101010) == 4u &&
            vram_flip_format_bpe(kFmtL10R, 4u, kPlaneFmtARGB8888) == 4u &&
            vram_flip_format_bpe(kFmtW30R, 4u, kPlaneFmtARGB2101010) == 0u &&
            vram_flip_format_bpe(kFmtAB30, 4u, kPlaneFmtARGB8888) == 4u &&
            vram_flip_format_bpe(kFmtRGhA, 8u, kPlaneFmtARGB8888) == 8u &&
            vram_flip_format_bpe(kFmtRGhA, 8u, kPlaneFmtABGR16161616F) == 8u &&
            vram_flip_format_bpe(kFmtBGRA, 4u, 0u) == 0u &&
            vram_flip_format_bpe(kFmtRGhA, 4u, kPlaneFmtABGR16161616F) == 0u,
            "vram_flip_format_bpe admits dynamic 4/8-BPE formats on any live pipe and rejects invalid BPE or pipeFmt=0");

    // 3. vram_flip_validate admits valid 48-bit >4 GiB surface, dynamic 4-BPP switches, & HDR10 RGBA16F.
    const VramFlipIn base = make_valid_vram_flip_in();
    s.check(vram_flip_validate(base) == kVfAdmit, "valid 48-bit >4GiB BGRA8 BO admitted");
    {
        VramFlipIn dyn10 = base;
        dyn10.surfFmt = kFmtL10R;
        s.check(vram_flip_validate(dyn10) == kVfAdmit,
                "dynamic l10r flip on ARGB8888 pipe admitted for atomic HUBP/CNVC format switch");
    }
    {
        VramFlipIn hdr = base;
        hdr.surfFmt      = kFmtRGhA;
        hdr.surfBpe      = 8u;
        hdr.pipeFmt      = kPlaneFmtARGB8888;
        hdr.fp16DmlReady = false;
        hdr.surfBpr      = 64u * 8u;
        hdr.vramPitch    = 64u * 8u;
        hdr.boSize       = 512u * 8u;
        s.check(vram_flip_validate(hdr) == kVfFormat,
                "RGhA on 4-BPP pipe without 8-BPP DML readiness rejects with kVfFormat");
        hdr.fp16DmlReady = true;
        s.check(vram_flip_validate(hdr) == kVfAdmit,
                "RGhA on 4-BPP pipe with fp16DmlReady=true admitted for atomic 8-BPP HUBP/CNVC switch");
        hdr.fp16DmlReady = false;
        hdr.pipeFmt      = kPlaneFmtABGR16161616F;
        s.check(vram_flip_validate(hdr) == kVfAdmit,
                "HDR10 RGBA16F ('RGhA') 8-BPE BO admitted when pipe is already in FP16");
    }

    // 4. Fail-closed rejection cases.
    {
        VramFlipIn d = base; d.hasBo = false;
        s.check(vram_flip_validate(d) == kVfNoBo, "missing BO rejects with kVfNoBo");
    }
    {
        VramFlipIn d = base; d.vramValid = false;
        s.check(vram_flip_validate(d) == kVfNotValid, "unvalidated VRAM rejects with kVfNotValid");
    }
    {
        VramFlipIn d = base; d.liveSeed = 8u;
        s.check(vram_flip_validate(d) == kVfSeedStale, "CPU seed mismatch rejects with kVfSeedStale");
    }
    {
        VramFlipIn d = base; d.pipeReady = false;
        s.check(vram_flip_validate(d) == kVfPipeNotReady, "unready pipe rejects with kVfPipeNotReady");
    }
    {
        VramFlipIn d = base; d.pipeDcc = true;
        s.check(vram_flip_validate(d) == kVfTiledOrDcc, "DCC pipe rejects with kVfTiledOrDcc");
    }
    {
        VramFlipIn d = base; d.surfFmt = 0x58585858u;
        s.check(vram_flip_validate(d) == kVfFormat, "unknown surface FourCC rejects with kVfFormat");
    }
    {
        VramFlipIn d = base; d.surfW = 32u;
        s.check(vram_flip_validate(d) == kVfGeom, "geometry mismatch rejects with kVfGeom");
    }
    {
        VramFlipIn d = base; d.vramPitch = 280u;
        s.check(vram_flip_validate(d) == kVfPitch, "non-256B pitch rejects with kVfPitch");
    }
    {
        VramFlipIn d = base; d.vramPitch = 512u; d.boSize = 512ull * 8ull;
        s.check(vram_flip_validate(d) == kVfAdmit,
                "wider 256B-aligned vramPitch != pipePitchPx*bpe is admitted for atomic HUBP pitch update");
    }
    {
        VramFlipIn d = base; d.vramPitch = (kVramFlipMaxPitchPx + 64u) * 4u;
        d.boSize = static_cast<uint64_t>(d.vramPitch) * d.surfH;
        s.check(vram_flip_validate(d) == kVfPitch,
                "vramPitch exceeding 14-bit HUBP pitch ceiling rejects with kVfPitch");
    }
    {
        VramFlipIn d = base; d.vramPitch = 512u; d.boSize = 256ull * 8ull;
        s.check(vram_flip_validate(d) == kVfBounds,
                "wider vramPitch exceeding boSize rejects with kVfBounds");
    }
    {
        VramFlipIn d = base; d.gpuMc += 128ull;
        s.check(vram_flip_validate(d) == kVfAlign, "non-256B MC alignment rejects with kVfAlign");
    }
    {
        VramFlipIn d = base; d.boSize = 1024u;
        s.check(vram_flip_validate(d) == kVfBounds, "undersized BO rejects with kVfBounds");
    }
    {
        VramFlipIn d = base; d.gpuMc = 0x0001010000000000ull; // 49-bit
        s.check(vram_flip_validate(d) == kVfAperture, ">48-bit MC rejects with kVfAperture");
    }
    {
        VramFlipIn d = base; d.gpuMc = 0x0000060000000000ull; // outside scanoutHi
        s.check(vram_flip_validate(d) == kVfAperture, "MC outside scanout window rejects with kVfAperture");
    }
    {
        VramFlipIn d = base; d.gpuMc = d.fallbackMc;
        s.check(vram_flip_validate(d) == kVfConsoleHit, "console-overlapping MC rejects with kVfConsoleHit");
    }
}

void test_vram_flip_primary_and_secondary_flow(Suite &s) {
    // 1. Primary (HDR10 RGhA, pure VRAM BO with sm == 0) + Secondary concurrent VRAM flip.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk && env.pipeMap.count == 2u,
                "dual-pipe adopt & arm succeeds for VRAM flip test");

        // Configure primary HUBP0 for HDR10 RGBA16F and txn1 IOSurface for RGhA without SysMem (sm == 0).
        env.primaryPlaneFmt = kPlaneFmtABGR16161616F;
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, 64ull * 8ull);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, 64ull * 8ull);
        env.mem.wr<uint64_t>(env.resAddr + kResSysMem, 0ull); // Pure VRAM BO!

        constexpr uint64_t kBo1Tok = 0xB001ull;
        constexpr uint64_t kBo2Tok = 0xB002ull;
        constexpr uint64_t kBoSecTok = 0xB011ull;
        constexpr uint64_t kBo1Mc = 0x0000020010000000ull; // >4 GiB
        constexpr uint64_t kBo2Mc = 0x0000020020000000ull;
        constexpr uint64_t kBoSecMc = 0x0000030030000000ull;

        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo1Tok, kBo1Mc, 512ull * 8ull, 512u, 64u, 8u, false, 1ull, true, true, 10u, 9u
        };

        // Submit prepares BO1 (syncs seed & sets vramValid).
        uint64_t ret = 0ull;
        uint64_t subArg[1] = { env.txnAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret) == 1 &&
                ret == kWillPerform && env.boPrepareCalls == 1u &&
                env.boByRes[env.resAddr].vramValid && env.boByRes[env.resAddr].syncedSeed == 10u,
                "submit_prepare syncs pure-VRAM BO even when kResSysMem == 0");

        // First perform flips BO1 on Display 0 without any BAR0 console write.
        env.hwFlipLatched[0] = false;
        env.hwEarliestMc[0] = env.hwByDisp[0].fallbackMc;
        uint64_t perfArg[1] = { env.txnAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.consoleWrites == 0ull &&
                env.dispFlipOwned && env.hwLastMc[0] == kBo1Mc && env.boRefs[kBo1Tok] == 1 &&
                env.vblWroteCount == 1u,
                "primary performTransaction performs zero-copy HDR10 48-bit VRAM flip & retains BO1");

        // isTransactionComplete returns 0 while flip is pending on Display 0, then 1 once latched.
        uint64_t compArg[1] = { env.txnAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg, 1u, &ret) == 1 &&
                ret == 0ull && env.boRefs[kBo1Tok] == 1,
                "isTransactionComplete returns 0 while flip has not yet latched");
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0] = kBo1Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBo1Tok] == 1,
                "isTransactionComplete returns 1 once HUBP latches BO1 and keeps BO1 retained");

        // Same-BO re-flip keeps single refcount.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.boRefs[kBo1Tok] == 1 &&
                env.flipTable.vramSameBo == 1ull,
                "re-flipping same BO maintains single active refcount");

        // Flip to BO2: BO1 moves to retiring ring until BO2 latches!
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo2Tok, kBo2Mc, 512ull * 8ull, 512u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        env.hwFlipLatched[0] = false;
        env.hwEarliestMc[0] = kBo1Mc;
        uint64_t perfArg2[1] = { env.txn2Addr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg2, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.hwLastMc[0] == kBo2Mc &&
                env.boRefs[kBo1Tok] == 1 && env.boRefs[kBo2Tok] == 1,
                "flipping BO2 keeps BO1 retained while HUBP earliest surface is still BO1");

        // Still pending while earliest == kBo1Mc; once earliest == kBo2Mc, BO1 is retired!
        uint64_t compArg2[1] = { env.txn2Addr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg2, 1u, &ret) == 1 &&
                ret == 0ull && env.boRefs[kBo1Tok] == 1,
                "BO1 stays retained while hardware scanout is still on BO1");
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0] = kBo2Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg2, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBo1Tok] == 0 && env.boRefs[kBo2Tok] == 1 &&
                env.boLeakCount[kBo1Tok] == 0u,
                "BO1 refcount retires cleanly (leak=false) once BO2 latches on VBLANK");

        // Secondary Display 1 flips concurrently alongside Primary Display 0!
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 4u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtBGRA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, 64ull * 4ull);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, 64ull * 4ull);
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoSecTok, kBoSecMc, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        env.hwFlipLatched[1] = true;
        env.hwEarliestMc[1] = kBoSecMc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.secWrites == 0ull &&
                env.hwLastMc[1] == kBoSecMc && env.boRefs[kBoSecTok] == 1,
                "secondary Display 1 performs zero-copy VRAM flip on HUBP1 concurrently with Primary");

        // Primary modeset restores/drops only Display 0 without disturbing Display 1!
        flip_teardown_disp_flow(env, 0u, true, false);
        s.check(env.boRefs[kBo2Tok] == 0 && env.boRefs[kBoSecTok] == 1 && !env.dispFlipOwned &&
                env.restoreFallbackCalls == 1u && env.hwLastMc[0] == env.hwByDisp[0].fallbackMc,
                "flip_teardown_disp_flow(0) tears down Display 0 and restores consoleMc without disturbing Display 1");

        // Secondary incomplete-drain teardown leaks BO safely so freed pages aren't reused under live DCN!
        flip_teardown_disp_flow(env, 1u, false, /*leak=*/true);
        s.check(env.boRefs[kBoSecTok] == 0 && env.boLeakCount[kBoSecTok] == 1u,
                "secondary teardown with drained=false leaks BO safely");
    }

    // 2. Bounded timeout, fallback restoration to SysMem BAR0 copy, kill-switch, and hang leak.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "fallback & timeout test adopts & arms cleanly");
        constexpr uint64_t kBoTok = 0xB020ull;
        constexpr uint64_t kBoMc  = 0x0000010500000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoTok, kBoMc, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        uint64_t ret = 0ull;
        uint64_t subArg[1] = { env.txnAddr };
        uint64_t perfArg[1] = { env.txnAddr };
        uint64_t compArg[1] = { env.txnAddr };
        (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret);
        env.hwFlipLatched[0] = false;
        env.hwEarliestMc[0] = env.hwByDisp[0].fallbackMc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped,
                "initial VRAM flip queued with stalled VBLANK");
        // Advance 105 ms past kFlipCompleteTimeoutNs: bounded completion prevents display hang!
        env.nowNs += 105ull * 1000000ull;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg, 1u, &ret) == 1 &&
                ret == 1ull && env.flipTable.txnTimeouts == 1ull && env.boRefs[kBoTok] == 1,
                "isTransactionComplete completes within 100 ms timeout bound when VBLANK pauses");

        // Next frame loses BO -> restores fallbackMc, clears dispFlipOwned, and copies via SysMem BAR0!
        env.boByRes.erase(env.resAddr);
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.consoleWrites == 8ull &&
                !env.dispFlipOwned && env.restoreFallbackCalls == 1u &&
                env.hwLastMc[0] == env.hwByDisp[0].fallbackMc && env.boRefs[kBoTok] == 1,
                "losing BO restores HUBP fallbackMc and falls back cleanly to SysMem BAR0 copy");

        // Advance 260 ms past kFlipRetireTimeoutNs: retired kBoTok releases safely.
        env.nowNs += 260ull * 1000000ull;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBoTok] == 0,
                "retired BO releases after 250 ms bounded retire timeout even without VBLANK poll");

        // Hang disarm with active VRAM BO queues deferred leak=true release asynchronously.
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoTok, kBoMc, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        env.syncFlipRelease = false;
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0] = kBoMc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.boRefs[kBoTok] == 1,
                "re-armed VRAM flip holds kBoTok prior to hang");
        env.isHung = true;
        s.check(hung_latched_flow(env) && env.boRefs[kBoTok] == 0 &&
                env.boLeakCount[kBoTok] == 1u && env.deferredFlipBatchCalls == 1u,
                "hung_latched_flow defers leak=true BO release asynchronously without holding locks");
    }
}

void test_vram_flip_hardening_quarantine_and_authoritative(Suite &s) {
    // 1. Non-authoritative (writeGen==0) and busy producer reject cleanly.
    const VramFlipIn base = make_valid_vram_flip_in();
    {
        VramFlipIn d = base; d.writeGen = 0ull;
        s.check(vram_flip_validate(d) == kVfNotAuthoritative,
                "SysMem-authoritative BO (writeGen==0) rejects with kVfNotAuthoritative");
    }
    {
        VramFlipIn d = base; d.producerReady = false;
        s.check(vram_flip_validate(d) == kVfProducerBusy,
                "in-flight GPU producer rejects with kVfProducerBusy");
    }

    // 2. Retire timeout while HUBP still scans BO quarantines it (zero UAF) and releases once off-screen.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "quarantine test adopts & arms cleanly");
        constexpr uint64_t kBo1Tok = 0xB101ull;
        constexpr uint64_t kBo2Tok = 0xB102ull;
        constexpr uint64_t kBo1Mc  = 0x0000010600000000ull;
        constexpr uint64_t kBo2Mc  = 0x0000010700000000ull;
        uint64_t ret = 0ull;
        uint64_t subArg[1]  = { env.txnAddr };
        uint64_t perfArg[1] = { env.txnAddr };
        uint64_t perfArg2[1] = { env.txn2Addr };
        uint64_t compArg2[1] = { env.txn2Addr };

        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo1Tok, kBo1Mc, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        (void)hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret);
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0]  = kBo1Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.boRefs[kBo1Tok] == 1,
                "BO1 flipped and retained");

        // Flip to BO2 while HUBP earliestMc stays stuck on BO1.
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo2Tok, kBo2Mc, 256ull * 8ull, 256u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        env.hwFlipLatched[0] = false;
        env.hwEarliestMc[0]  = kBo1Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg2, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.boRefs[kBo1Tok] == 1 && env.boRefs[kBo2Tok] == 1,
                "BO2 flipped while BO1 stays retiring");

        // Advance 260 ms past kFlipRetireTimeoutNs while HUBP still reports earliestMc == kBo1Mc:
        // BO1 MUST be quarantined (boRefs == 1, NOT recycled into pool)!
        env.nowNs += 260ull * 1000000ull;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg2, 1u, &ret) == 1 &&
                env.boRefs[kBo1Tok] == 1 && env.flipTable.boQuarantined == 1ull &&
                env.flipTable.s[0].quarantineCount == 1u,
                "retire timeout while HUBP still scans BO1 quarantines BO1 instead of recycling");

        // Once HUBP moves off BO1 to BO2, the next poll releases BO1 cleanly (leak=false).
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0]  = kBo2Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg2, 1u, &ret) == 1 &&
                env.boRefs[kBo1Tok] == 0 && env.boLeakCount[kBo1Tok] == 0u &&
                env.flipTable.s[0].quarantineCount == 0u,
                "quarantined BO1 releases cleanly once HUBP moves to BO2");

        // 3. Fallback copies SysMem to console BEFORE restoring HUBP to fallbackMc.
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo2Tok, kBo2Mc, 256ull * 8ull, 256u, 64u, 8u, true, 0ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.flipTable.staleRejects == 1ull &&
                env.restoreFallbackCalls == 1u && env.consoleWritesAtRestore == 8ull,
                "non-authoritative BO falls back, copies SysMem to console BEFORE restoring HUBP");

        // 4. Deferred primary modeset teardown under fFbLock defers BO release and leaks on restore failure.
        constexpr uint64_t kBo3Tok = 0xB103ull;
        constexpr uint64_t kBo3Mc  = 0x0000010800000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo3Tok, kBo3Mc, 256ull * 8ull, 256u, 64u, 8u, true, 3ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped,
                "re-flipped BO3 before deferred teardown test");
        env.restoreFallbackShouldFail = true;
        const uint32_t defBefore = env.deferredFlipBatchCalls;
        flip_teardown_disp_flow(env, 0u, /*restoreHw=*/true, /*leak=*/false, /*syncRelease=*/false);
        s.check(env.deferredFlipBatchCalls > defBefore && env.boRefs[kBo3Tok] == 0 &&
                env.boLeakCount[kBo3Tok] == 1u,
                "syncRelease=false defers BO release and forces leak=true when HW restore fails");
    }
}

void test_vram_flip_busy_hold_pageoff_and_dynamic_pitch(Suite &s) {
    // 1. Dynamic 256B-aligned pitch programming, kVfProducerBusy frontbuffer hold,
    //    and on-demand fallback pageoff (kill-switch / RGhA format / tiled pipe).
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "dynamic-pitch & busy-hold test adopts & arms cleanly");

        constexpr uint64_t kBo1Tok = 0xB201ull;
        constexpr uint64_t kBo1Mc  = 0x0000020110000000ull;
        constexpr uint64_t kBo2Tok = 0xB202ull;
        constexpr uint64_t kBo2Mc  = 0x0000020120000000ull;
        uint64_t ret = 0ull;
        uint64_t subArg[1]   = { env.txnAddr };
        uint64_t perfArg[1]  = { env.txnAddr };
        uint64_t subArg2[1]  = { env.txn2Addr };
        uint64_t perfArg2[1] = { env.txn2Addr };
        uint64_t compArg2[1] = { env.txn2Addr };

        // First frame: BO1 has vramPitch=512 (pitchPx=128 != console fallbackPitchPx=64).
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo1Tok, kBo1Mc, 512ull * 8ull, 512u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        env.boGpuDirty = true;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret) == 1 &&
                ret == kWillPerform && env.boPrepareCalls == 1u && env.boPageoffCalls == 0u,
                "hot direct VRAM flip submit skips fallback pageoff");
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0]  = kBo1Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.hwLastMc[0] == kBo1Mc &&
                env.hwLastPitchPx[0] == 128u && env.boRefs[kBo1Tok] == 1 && env.consoleWrites == 0ull,
                "wider 256B-aligned BO programs HUBP surface pitchPx=128 atomically");

        // Second frame: GPU producer exceeds 1 vblank (~16 ms) while BO1 is active -> hold BO1!
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo2Tok, kBo2Mc, 512ull * 8ull, 512u, 64u, 8u, true, 2ull, false, true, 1u, 1u
        };
        env.prepareProducerBusy = true;
        env.boGpuDirty = true;
        const uint32_t vblBefore = env.vblWroteCount;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg2, 1u, &ret) == 1 &&
                ret == kWillPerform && env.boPageoffCalls == 0u,
                "producer-busy submit with active VRAM frontbuffer skips fallback pageoff");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg2, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramHeldBusy && env.consoleWrites == 0ull &&
                env.restoreFallbackCalls == 0u && env.dispFlipOwned &&
                env.boRefs[kBo1Tok] == 1 && env.boRefs[kBo2Tok] == 0 &&
                env.hwLastMc[0] == kBo1Mc && env.hwLastPitchPx[0] == 128u &&
                env.flipTable.vramHeldBusy == 1ull && env.vblWroteCount == vblBefore + 1u,
                "kVfProducerBusy with active VRAM flip holds live frontbuffer without console restore or SysMem copy");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipeAddr, compArg2, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBo1Tok] == 1,
                "isTransactionComplete returns 1 immediately for busy-held frame while BO1 stays pinned");

        // True non-busy fallback: RGhA surface when 8-BPP DML budget is unavailable triggers
        // on-demand pageoff in submit_prepare and restores fallbackMc + fallbackPitchPx=64 after console copy.
        env.prepareProducerBusy = false;
        env.dmlShouldFail8Bpp = true;
        env.boGpuDirty = true;
        const uint64_t origSrcAddr = env.srcAddr;
        constexpr uint64_t kRghaSrcAddr = 0xffffff8000310000ull;
        env.mem.alloc(kRghaSrcAddr, 64u * 8u * 8u);
        env.srcAddr = kRghaSrcAddr;
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, 64ull * 8ull);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, 64ull * 8ull);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, 64ull * 8ull * 8ull);
        const uint32_t prepBefore = env.boPrepareCalls;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret) == 1 &&
                ret == kWillPerform && env.boPrepareCalls == prepBefore &&
                env.boPageoffCalls == 1u && env.flipTable.fallbackPageoff == 1ull,
                "RGhA on 8-bit pipe skips prepare_scanout_bo and triggers on-demand fallback pageoff");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.consoleWrites > 0ull &&
                !env.dispFlipOwned && env.restoreFallbackCalls == 1u &&
                env.hwLastMc[0] == env.hwByDisp[0].fallbackMc && env.hwLastPitchPx[0] == 64u,
                "fallback copy restores both fallbackMc and console fallbackPitchPx=64");

        // Restore BGRA surface for kill-switch and tiled/first-frame busy pageoff checks.
        env.srcAddr = origSrcAddr;
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 4u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtBGRA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, env.consoleStride);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, env.consoleStride);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, sizeof(env.consoleBuf));

        // Pipe-not-ready Part B recovery fallback triggers on-demand pageoff for GPU-dirty BO.
        env.hwByDisp[0].ready = false;
        env.boGpuDirty = true;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret) == 1 &&
                env.boPageoffCalls == 2u && env.flipTable.fallbackPageoff == 2ull,
                "pipe-not-ready fallback triggers on-demand fallback pageoff before SysMem copy");

        // First-frame producerBusy when !sl.vramActive cannot hold -> triggers pageoff + SysMem copy.
        env.hwByDisp[0].ready = true;
        env.prepareProducerBusy = true;
        env.boGpuDirty = true;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret) == 1 &&
                env.boPageoffCalls == 3u && env.flipTable.fallbackPageoff == 3ull,
                "producerBusy with no active VRAM frontbuffer triggers fallback pageoff");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied,
                "producerBusy with no active VRAM frontbuffer falls back cleanly to SysMem copy");

        // Tiled/DCC pipe triggers on-demand pageoff.
        env.prepareProducerBusy = false;
        env.boGpuDirty = true;
        env.hwByDisp[0].dcc = true;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, subArg, 1u, &ret) == 1 &&
                env.boPageoffCalls == 4u && env.flipTable.fallbackPageoff == 4ull,
                "DCC-enabled pipe triggers on-demand fallback pageoff");
    }

    // 2. Multi-head (displays 0..2) independent VRAM flips with distinct pitches & restores.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "multi-head pitch test adopts & arms cleanly");
        // Register a third display pipe (dispIdx=2, HUBP2, fallbackPitchPx=128).
        constexpr uint64_t kPipe3Addr = 0xffffff8000043000ull;
        constexpr uint64_t kFb3Addr   = 0xffffff8000053000ull;
        env.pipes[2] = kPipe3Addr;
        env.nPipes   = 3u;
        s.check(pipe_map_insert(env.pipeMap, kPipe3Addr, kFb3Addr, 2u, 2u),
                "third display pipe registered in PipeFbMap");

        uint64_t ret = 0ull;
        uint64_t perfArg[1] = { env.txnAddr };
        constexpr uint64_t kBoD0 = 0xB300ull, kMcD0 = 0x0000020210000000ull;
        constexpr uint64_t kBoD1 = 0xB301ull, kMcD1 = 0x0000020220000000ull;
        constexpr uint64_t kBoD2 = 0xB302ull, kMcD2 = 0x0000020230000000ull;

        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoD0, kMcD0, 512ull * 8ull, 512u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.hwLastMc[0] == kMcD0 &&
                env.hwLastPitchPx[0] == 128u,
                "display 0 flips with pitchPx=128");

        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoD1, kMcD1, 768ull * 8ull, 768u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.hwLastMc[1] == kMcD1 &&
                env.hwLastPitchPx[1] == 192u,
                "display 1 flips independently with pitchPx=192");

        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoD2, kMcD2, 1024ull * 8ull, 1024u, 64u, 8u, true, 3ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, kPipe3Addr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.hwLastMc[2] == kMcD2 &&
                env.hwLastPitchPx[2] == 256u,
                "display 2 flips independently with pitchPx=256");

        flip_teardown_disp_flow(env, 2u, /*restoreHw=*/true, /*leak=*/false);
        s.check(env.hwLastMc[2] == env.hwByDisp[2].fallbackMc && env.hwLastPitchPx[2] == 128u &&
                env.hwLastMc[0] == kMcD0 && env.hwLastMc[1] == kMcD1 &&
                env.boRefs[kBoD2] == 0 && env.boRefs[kBoD1] == 1 && env.boRefs[kBoD0] == 1,
                "display 2 teardown restores its own fallbackMc + fallbackPitchPx=128 without disturbing displays 0..1");

        flip_teardown_flow(env, /*restoreHw=*/true, /*syncRelease=*/true, /*leak=*/false);
        s.check(env.hwLastMc[0] == env.hwByDisp[0].fallbackMc && env.hwLastPitchPx[0] == 64u &&
                env.hwLastMc[1] == env.hwByDisp[1].fallbackMc && env.hwLastPitchPx[1] == 64u &&
                env.boRefs[kBoD0] == 0 && env.boRefs[kBoD1] == 0,
                "full flip_teardown_flow restores fallbackMc + fallbackPitchPx on all remaining heads");
    }

    // 3. Display 0 teardown leaves dispFlipOwned == false; modeset/DPMS restore under
    //    transitionBusy == true succeeds cleanly with zero BO leak while blocking new flips.
    {
        MockEnv env;
        env.setupDefaultObjects();
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "preemption & modeset-transition restore test adopts & arms cleanly");
        uint64_t ret = 0ull;
        uint64_t perfArg[1] = { env.txnAddr };
        constexpr uint64_t kBoA = 0xB401ull, kMcA = 0x0000020310000000ull;
        constexpr uint64_t kBoB = 0xB402ull, kMcB = 0x0000020320000000ull;

        // Flip BO A on Display 0, then tear down Display 0 cleanly.
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoA, kMcA, 512ull * 8ull, 512u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.dispFlipOwned && env.boRefs[kBoA] == 1,
                "Display 0 claims dispFlipOwned on active VRAM flip");
        flip_teardown_disp_flow(env, 0u, /*restoreHw=*/true, /*leak=*/false, /*syncRelease=*/false);
        s.check(!env.dispFlipOwned && env.hwLastMc[0] == env.hwByDisp[0].fallbackMc &&
                env.hwLastPitchPx[0] == 64u && env.boRefs[kBoA] == 0 && env.boLeakCount[kBoA] == 0u,
                "Display 0 restore clears dispFlipOwned and retires BO without leak");

        // Flip BO B on Display 0, then enter modeset/DPMS transitionBusy=true and restore!
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoB, kMcB, 512ull * 8ull, 512u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.dispFlipOwned && env.boRefs[kBoB] == 1,
                "Display 0 flips BO B prior to modeset/DPMS transition");
        env.transitionBusy = true;
        // Concurrent performTransaction is still blocked by transitionBusy.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, perfArg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfTransition && env.boRefs[kBoB] == 1,
                "transitionBusy still blocks concurrent performTransaction from re-flipping");
        // Modeset/DPMS caller invokes flip_teardown_disp_flow(0, restoreHw=true) while holding transitionBusy.
        flip_teardown_disp_flow(env, 0u, /*restoreHw=*/true, /*leak=*/false, /*syncRelease=*/false);
        s.check(!env.dispFlipOwned && env.hwLastMc[0] == env.hwByDisp[0].fallbackMc &&
                env.hwLastPitchPx[0] == 64u && env.boRefs[kBoB] == 0 && env.boLeakCount[kBoB] == 0u,
                "modeset/DPMS restore under transitionBusy restores console + pitch and releases BO with leak=false");
    }
}

void test_dynamic_format_switch_and_fp16_hdr10_vram_flip(Suite &s) {
    // 1. Display 1 HDMI (10-bpc console fallbackFmt=10) flips BGRA8 zero-copy via dynamic format switch
    //    (CNVC=8, swapRb=false), and restores fallbackFmt=10 cleanly on teardown.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.hwByDisp[1].fmt = kPlaneFmtARGB2101010;
        env.hwByDisp[1].fallbackFmt = kPlaneFmtARGB2101010;
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk && env.pipeMap.count == 2u,
                "HDMI secondary dynamic format switch test adopts & arms cleanly");

        constexpr uint64_t kBoSec = 0xB501ull;
        constexpr uint64_t kMcSec = 0x0000020410000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoSec, kMcSec, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        uint64_t ret = 0ull;
        uint64_t arg[1] = { env.txn2Addr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.boPrepareCalls == 1u && env.dmlBppCalls == 0u,
                "BGRA8 on 10-bpc HDMI secondary prepares direct VRAM BO without 8-BPP DML churn");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.secWrites == 0ull &&
                env.hwLastMc[1] == kMcSec && env.hwLastCnvcFmt[1] == kPlaneFmtARGB8888 &&
                !env.hwLastSwapRb[1] && !env.hwLastHdr10Fp16[1] &&
                env.flipTable.s[1].fallbackFmt == kPlaneFmtARGB2101010,
                "BGRA8 on 10-bpc HDMI secondary switches HUBP/CNVC dynamically to 8 and records fallbackFmt=10");

        flip_teardown_disp_flow(env, 1u, /*restoreHw=*/true, /*leak=*/false);
        s.check(env.hwLastMc[1] == env.hwByDisp[1].fallbackMc &&
                env.hwLastCnvcFmt[1] == kPlaneFmtARGB2101010 && !env.hwLastSwapRb[1] &&
                env.boRefs[kBoSec] == 0,
                "HDMI secondary teardown restores original 10-bpc fallbackFmt=10 cleanly");
    }

    // 2. Display 0 HDR10 FP16 ('RGhA') -> 8-BPP DML upgrade -> CNVC=25 + swapRb + hdr10Fp16=false
    //    (CoreDisplay already writes BT.2020 ST.2084 PQ into 'RGhA' under AGDC FLAT_ONLY)
    //    -> switch to 'l10r' (CNVC=10, hdr10Fp16=false) -> deferred 4-BPP DML reclaim only AFTER HUBP leaves FP16
    //    -> fallback to SysMem copy uses console fallbackFmt=8 (never stale 25) and restores fallbackFmt=8.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.primaryPlaneFmt = kPlaneFmtARGB8888;
        env.hwByDisp[0].fallbackFmt = kPlaneFmtARGB8888;
        env.hwByDisp[0].hdr10Active = true;
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "HDR10 FP16 dynamic switch test adopts & arms cleanly");

        const uint64_t rghaSrcAddr = 0xFFFFFF8000390000ull;
        const uint64_t rghaBpr = 64ull * 8ull;
        const uint64_t rghaBytes = rghaBpr * 8ull;
        env.mem.alloc(rghaSrcAddr, rghaBytes);
        uint8_t *rghaSrc = env.mem.locate(rghaSrcAddr, rghaBytes);
        const uint16_t pxWhite[4] = { 0x3C00u, 0x3C00u, 0x3C00u, 0x3C00u };
        for (size_t i = 0u; i < 64u * 8u; ++i) {
            std::memcpy(rghaSrc + i * 8u, pxWhite, 8u);
        }
        env.srcAddr = rghaSrcAddr;
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);

        constexpr uint64_t kBoFp16 = 0xB601ull;
        constexpr uint64_t kMcFp16 = 0x0000020510000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoFp16, kMcFp16, rghaBytes, 512u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };

        uint64_t ret = 0ull;
        uint64_t arg[1] = { env.txnAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlBppCalls == 1u && env.dmlBppByDisp[0] == 8u && env.boPrepareCalls == 1u,
                "RGhA submit upgrades DML 2.1 to 8-BPP BEFORE HUBP format switch");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.consoleWrites == 0ull &&
                env.hwLastMc[0] == kMcFp16 && env.hwLastPitchPx[0] == 64u &&
                env.hwLastCnvcFmt[0] == kPlaneFmtABGR16161616F &&
                env.hwLastSwapRb[0] && !env.hwLastHdr10Fp16[0] &&
                env.flipTable.s[0].fallbackFmt == kPlaneFmtARGB8888,
                "RGhA on HDR10 pipe programs CNVC=25 + HUBPRET swapRb with hdr10Fp16=false (no double-PQ) and retains fallbackFmt=8");

        // Switch to wire-format PQ 'l10r' (4-BPP): first submit keeps 8-BPP DML until HUBP flips off FP16!
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 4u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtL10R);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, 256ull);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, 256ull);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, sizeof(env.consoleBuf));
        constexpr uint64_t kBoL10r = 0xB602ull;
        constexpr uint64_t kMcL10r = 0x0000020520000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoL10r, kMcL10r, 256ull * 8ull, 256u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlBppByDisp[0] == 8u,
                "first 4-BPP submit keeps 8-BPP DML budget until HUBP finishes flipping off FP16");
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0] = kMcFp16;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.hwLastMc[0] == kMcL10r &&
                env.hwLastCnvcFmt[0] == kPlaneFmtARGB2101010 &&
                !env.hwLastSwapRb[0] && !env.hwLastHdr10Fp16[0] &&
                env.flipTable.s[0].fallbackFmt == kPlaneFmtARGB8888,
                "l10r switches HUBP/CNVC to 10, clears swapRb/hdr10Fp16, and preserves original fallbackFmt=8");

        // Second 4-BPP submit now sees primaryPlaneFmt == 10 != 25 -> reclaims 4-BPP DML safely!
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlBppByDisp[0] == 4u && env.dmlBppCalls == 2u,
                "subsequent 4-BPP submit reclaims 4-BPP DML budget safely after HUBP left FP16");

        // Switch back to FP16, then drop BO -> fallback SysMem RGhA copy MUST convert for fallbackFmt=8
        // (NOT stale live fmt=25!) and restore HUBP to fallbackMc + fallbackFmt=8!
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoFp16, kMcFp16, rghaBytes, 512u, 64u, 8u, true, 3ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.primaryPlaneFmt == kPlaneFmtABGR16161616F,
                "pipe re-enters live FP16 (fmt=25) prior to fallback check");
        env.boByRes.erase(env.resAddr);
        std::memset(env.consoleBuf, 0, sizeof(env.consoleBuf));
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.consoleWrites > 0ull &&
                env.hwLastMc[0] == env.hwByDisp[0].fallbackMc &&
                env.hwLastCnvcFmt[0] == kPlaneFmtARGB8888 &&
                !env.hwLastSwapRb[0] && !env.hwLastHdr10Fp16[0] &&
                env.primaryPlaneFmt == kPlaneFmtARGB8888,
                "fallback from active FP16 VRAM flip converts SysMem for console fallbackFmt=8 and restores HW cleanly");
    }

    // 3. Honest VBL-armed fail-closed guard (kVfNoVbl) & secondary VBL lifecycle:
    //    - Unarmed secondary VBL fails closed to synchronous SysMem copy (no flipPending stall).
    //    - Armed secondary VBL admits zero-copy flip, waits honestly until hwFlipLatched, and
    //      drains cleanly if VBL is disarmed mid-flight during teardown/defer.
    {
        VramFlipIn noVbl = make_valid_vram_flip_in();
        noVbl.pipeVblArmed = false;
        s.check(vram_flip_validate(noVbl) == kVfNoVbl,
                "vram_flip_validate rejects pipe without armed VBL interrupt with kVfNoVbl");

        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.hwByDisp[1].vblArmed = false;
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk && env.pipeMap.count == 2u,
                "VBL fail-closed test adopts & arms cleanly");

        constexpr uint64_t kBoNoVbl = 0xB701ull;
        constexpr uint64_t kMcNoVbl = 0x0000020610000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoNoVbl, kMcNoVbl, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        env.boGpuDirty = true;
        uint64_t ret = 0ull;
        uint64_t arg[1] = { env.txn2Addr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.boPrepareCalls == 0u && env.boPageoffCalls == 1u,
                "unarmed secondary VBL skips direct VRAM prepare and runs on-demand pageoff");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied && env.flipTable.rejects[kVfNoVbl] == 1ull &&
                !env.flipTable.s[1].flipPending && env.boRefs[kBoNoVbl] == 0,
                "unarmed secondary VBL fails closed with kVfNoVbl to SysMem copy with flipPending=false");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                ret == 1ull,
                "unarmed secondary VBL completes immediately without parking transaction_wait_gated");

        // Now arm secondary VBL: flip is admitted, waits honestly while unlatched, and completes on latch.
        env.hwByDisp[1].vblArmed = true;
        env.hwFlipLatched[1] = false;
        env.hwEarliestMc[1] = env.hwByDisp[1].fallbackMc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.boPrepareCalls == 1u &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.flipTable.s[1].flipPending,
                "armed secondary VBL admits zero-copy VRAM flip");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                ret == 0ull,
                "armed secondary VBL honestly returns 0 while HUBP flip is still unlatched");
        env.hwFlipLatched[1] = true;
        env.hwEarliestMc[1] = kMcNoVbl;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                ret == 1ull && !env.flipTable.s[1].flipPending,
                "armed secondary VBL returns 1 once HUBP latches new frontbuffer");

        // If VBL is disarmed mid-flight (e.g. hot-unplug / defer teardown), in-flight wait drains cleanly.
        constexpr uint64_t kBoNoVbl2 = 0xB702ull;
        constexpr uint64_t kMcNoVbl2 = 0x0000020620000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoNoVbl2, kMcNoVbl2, 256ull * 8ull, 256u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        env.hwFlipLatched[1] = false;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.flipTable.s[1].flipPending,
                "second armed secondary flip enters flipPending");
        env.hwByDisp[1].vblArmed = false;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg, 1u, &ret) == 1 &&
                ret == 1ull && !env.flipTable.s[1].flipPending && env.boRefs[kBoNoVbl] == 1,
                "mid-flight VBL disarm unblocks transaction wait while keeping old BO pinned until HUBP moves");
    }

    // 4. Async non-blocking 8-BPP DML transition: first RGhA frame queues async upgrade & falls back
    //    cleanly to SysMem copy + pageoff; once async worker sets dmlBppByDisp[0]=8, next frame flips zero-copy.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.hwByDisp[0].hdr10Active = true;
        env.dmlShouldFail8Bpp = true; // simulates async worker not yet complete on Frame 1
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "async 8-BPP transition test adopts & arms cleanly");

        const uint64_t rghaSrcAddr = 0xFFFFFF80003A0000ull;
        constexpr uint64_t rghaBpr = 64ull * 8ull;
        constexpr uint64_t rghaBytes = rghaBpr * 8ull;
        env.mem.alloc(rghaSrcAddr, rghaBytes);
        uint8_t *rghaSrc = env.mem.locate(rghaSrcAddr, rghaBytes);
        const uint16_t pxWhite[4] = { 0x3C00u, 0x3C00u, 0x3C00u, 0x3C00u };
        for (size_t i = 0u; i < 64u * 8u; ++i) {
            std::memcpy(rghaSrc + i * 8u, pxWhite, 8u);
        }
        env.srcAddr = rghaSrcAddr;
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, rghaBpr);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, rghaBpr);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, rghaBytes);
        constexpr uint64_t kBoAsync = 0xB801ull;
        constexpr uint64_t kMcAsync = 0x0000020710000000ull;
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBoAsync, kMcAsync, rghaBytes, 512u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        env.boGpuDirty = true;

        uint64_t ret = 0ull;
        uint64_t arg[1] = { env.txnAddr };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlBppCalls == 1u && env.boPrepareCalls == 0u && env.boPageoffCalls == 1u &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfCopied,
                "Frame 1 queues async 8-BPP DML transition and falls back to SysMem copy + pageoff cleanly");

        // Async worker completes and marks 8-BPP ready; Frame 2 flips native 8-BPP FP16 zero-copy.
        env.dmlBppByDisp[0] = 8u;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.boPrepareCalls == 1u &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.hwLastCnvcFmt[0] == kPlaneFmtABGR16161616F &&
                env.hwLastSwapRb[0] && !env.hwLastHdr10Fp16[0],
                "Frame 2 flips native 8-BPP HDR10 FP16 zero-copy without double-PQ once async DML worker finishes");
    }
}

void test_sw64kb2d_tiled_vram_flip_and_linear_restore(Suite &s) {
    // 1. Pure vram_flip_validate checks for GFX12 SW_64KB_2D (boSwMode=3).
    VramFlipIn vin {};
    vin.hasBo         = true;
    vin.vramValid     = true;
    vin.writeGen      = 1ull;
    vin.producerReady = true;
    vin.gpuMc         = 0x0000010001000000ull; // 64 KiB aligned
    vin.surfW         = 1920u;
    vin.surfH         = 1080u;
    vin.surfBpr       = 1920u * 4u;
    vin.surfBpe       = 4u;
    vin.surfFmt       = kFmtBGRA;
    vin.surfPlanes    = 1u;
    vin.vramPitch     = 1920u * 4u; // 1920 px is multiple of 128
    vin.boSize        = static_cast<uint64_t>(vin.vramPitch) * 1152ull; // 1080 aligned up to 128 = 1152
    vin.boWidth       = 1920u;
    vin.boHeight      = 1080u;
    vin.pipeReady     = true;
    vin.pipeVblArmed  = true;
    vin.pipeW         = 1920u;
    vin.pipeH         = 1080u;
    vin.pipePitchPx   = 1920u;
    vin.pipeFmt       = kPlaneFmtARGB8888;
    vin.pipeSwMode    = 0u;
    vin.pipeDcc       = false;
    vin.scanoutLo     = 0x0000010000000000ull;
    vin.scanoutHi     = 0x0000050000000000ull;
    vin.boSwMode      = kVramFlipSw64k2d;
    vin.tiledDmlReady = true;
    vin.tiledAllowed  = true;

    s.check(vram_flip_validate(vin) == kVfAdmit,
            "vram_flip_validate admits valid 64KiB-aligned 128px-pitched SW_64KB_2D BO");

    // Kill-switch (tiledAllowed=false) must fail closed.
    auto badKill = vin;
    badKill.tiledAllowed = false;
    s.check(vram_flip_validate(badKill) == kVfTiledOrDcc,
            "garnet-tiled-scanout=0 (tiledAllowed=false) rejects SW_64KB_2D BO");

    // Missing DML 2.1 tiled readiness must fail closed.
    auto badDml = vin;
    badDml.tiledDmlReady = false;
    s.check(vram_flip_validate(badDml) == kVfTiledOrDcc,
            "missing tiledDmlReady rejects SW_64KB_2D BO until async worker finishes");

    // Unaligned MC (< 64 KiB) must fail closed with kVfAlign.
    auto badAlign = vin;
    badAlign.gpuMc += 4096ull;
    s.check(vram_flip_validate(badAlign) == kVfAlign,
            "SW_64KB_2D requires 64 KiB MC alignment");

    // Non-128px pitch must fail closed with kVfPitch.
    auto badPitch = vin;
    badPitch.vramPitch = 1984u * 4u; // 1984 % 128 == 64 (valid linear 256B, invalid tiled 128px!)
    badPitch.boSize = static_cast<uint64_t>(badPitch.vramPitch) * 1152ull;
    s.check(vram_flip_validate(badPitch) == kVfPitch,
            "SW_64KB_2D requires 128-pixel pitch alignment");

    // Undersized BO (linear height instead of 128-aligned tiled height) must fail closed with kVfBounds.
    auto badSize = vin;
    badSize.boSize = static_cast<uint64_t>(vin.vramPitch) * 1080ull;
    s.check(vram_flip_validate(badSize) == kVfBounds,
            "SW_64KB_2D rejects linear-height BO smaller than 128-row-aligned tiled size");

    // 2. Live submit_prepare -> perform_inner flow: async DML defer on frame 1 (pageoff detile),
    //    then zero-copy SW_64KB_2D flip on frame 2, then clean fallback restore.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.hwByDisp[0].width           = 128u;
        env.hwByDisp[0].height          = 128u;
        env.hwByDisp[0].pitchPx         = 128u;
        env.hwByDisp[0].fallbackPitchPx = 128u;
        const uint64_t tiledSrcAddr = 0xFFFFFF80003C0000ull;
        constexpr uint64_t tiledBpr = 128ull * 4ull;
        constexpr uint64_t tiledBytes = tiledBpr * 128ull;
        env.mem.alloc(tiledSrcAddr, tiledBytes);
        env.srcAddr = tiledSrcAddr;
        env.mem.wr<uint64_t>(env.surfAddr + kSurfW, 128u);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfH, 128u);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, tiledBpr);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, tiledBpr);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, tiledBytes);
        env.mem.wr<uint16_t>(env.resAddr + kResW, 128u);
        env.mem.wr<uint16_t>(env.resAddr + kResH, 128u);
        env.dmlAsyncDeferTiled = true;
        env.boGpuDirty = true;

        ScanoutBoFlow tiledBo {};
        tiledBo.boToken       = 0x711Eu;
        tiledBo.gpuMc         = 0x0000010002000000ull; // 64 KiB aligned
        tiledBo.vramPitch     = 128u * 4u;
        tiledBo.size          = tiledBytes; // 64 KiB exact 1 tile
        tiledBo.width         = 128u;
        tiledBo.height        = 128u;
        tiledBo.vramValid     = true;
        tiledBo.writeGen      = 1ull;
        tiledBo.producerReady = true;
        tiledBo.swizzleMode   = kVramFlipSw64k2d;
        env.boByRes[env.resAddr] = tiledBo;

        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "SW_64KB_2D tiled flow adopts & arms cleanly");

        // Frame 1: async worker defers -> submit_prepare triggers SDMA7 detile pageoff!
        uint64_t arg[1] = { env.txnAddr };
        uint64_t ret = 0u;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.boPageoffCalls == 1u && env.dmlSwByDisp[0] == 3u,
                "Frame 1 queues async tiled DML promotion and runs SDMA7 detile pageoff for fallback");

        // Frame 2: tiled DML ready -> perform_inner flips zero-copy directly with targetSwizzle=3!
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.hwLastSwizzle[0] == kVramFlipSw64k2d &&
                env.hwByDisp[0].sw == kVramFlipSw64k2d,
                "Frame 2 flips native GFX12 SW_64KB_2D zero-copy once tiled DML is ready");
    }
}

void test_vram_flip_rotation_validation(Suite &s) {
    const VramFlipIn base = make_valid_vram_flip_in();

    const uint32_t validRots[] = { 0x00u, 0x30u, 0x60u, 0x50u };
    for (uint32_t rot : validRots) {
        VramFlipIn in = base;
        in.rotationFlags = rot;
        s.check(vram_flip_rotation_valid(rot) && vram_flip_validate(in) == kVfAdmit,
                "vram_flip_validate admits valid 0/90/180/270 compositor-rotated physical IOSurface");
    }

    const uint32_t badRots[] = { 0x10u, 0x20u, 0x40u, 0x70u, 0x80u, 0xf0u };
    for (uint32_t rot : badRots) {
        VramFlipIn in = base;
        in.rotationFlags = rot;
        s.check(!vram_flip_rotation_valid(rot) && vram_flip_validate(in) == kVfGeom,
                "vram_flip_validate fails closed with kVfGeom on invalid rotationFlags");
    }
}

void test_gfx12_inline_dcc_vmid15_flip_and_retirement(Suite &s) {
    // 1. Pure validation rules for GFX12 Inline DCC BOs.
    {
        VramFlipIn in = make_valid_vram_flip_in();
        in.pipeW = 128u; in.pipeH = 128u; in.pipePitchPx = 128u;
        in.surfW = 128u; in.surfH = 128u; in.boWidth = 128u; in.boHeight = 128u;
        in.surfBpr = 128u * 4u; in.vramPitch = 128u * 4u; in.boSize = 128ull * 128ull * 4ull;
        in.gpuMc = 0x0000020010000000ull; // 64 KiB aligned
        in.boSwMode = kVramFlipSw64k2d;
        in.boDcc = true;
        in.tiledAllowed = true;
        in.dccAllowed = true;
        in.dccDmlReady = true;
        s.check(vram_flip_validate(in) == kVfAdmit, "DCC SW_64KB_2D BO admitted when DCC DML ready");

        VramFlipIn d = in; d.dccAllowed = false;
        s.check(vram_flip_validate(d) == kVfTiledOrDcc, "DCC BO rejected when garnet-dcc-scanout=0");

        d = in; d.dccDmlReady = false;
        s.check(vram_flip_validate(d) == kVfTiledOrDcc, "DCC BO rejected when DCC DML not ready");

        d = in; d.boSwMode = kVramFlipSwLinear;
        s.check(vram_flip_validate(d) == kVfTiledOrDcc, "linear+DCC BO rejected fail-closed");

        // Pipe already in SW_64KB_2D + DCC stays admitted for consecutive DCC or linear/tiled flips
        d = in; d.pipeSwMode = kVramFlipSw64k2d; d.pipeDcc = true;
        s.check(vram_flip_validate(d) == kVfAdmit, "live SW_64KB_2D+DCC pipe stays admitted");
    }

    // 2. Live end-to-end DCC VMID 15 flip, EARLIEST_INUSE retirement, exact 1:1 VM refcount,
    //    and rejected-flip non-unmap safety.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.hwByDisp[0].width           = 128u;
        env.hwByDisp[0].height          = 128u;
        env.hwByDisp[0].pitchPx         = 128u;
        env.hwByDisp[0].fallbackPitchPx = 128u;
        const uint64_t dccSrcAddr = 0xFFFFFF80003C0000ull;
        constexpr uint64_t dccBpr = 128ull * 4ull;
        constexpr uint64_t dccBytes = dccBpr * 128ull;
        env.mem.alloc(dccSrcAddr, dccBytes);
        env.srcAddr = dccSrcAddr;
        env.mem.wr<uint64_t>(env.surfAddr + kSurfW, 128u);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfH, 128u);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, dccBpr);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, dccBpr);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, dccBytes);
        env.mem.wr<uint16_t>(env.resAddr + kResW, 128u);
        env.mem.wr<uint16_t>(env.resAddr + kResH, 128u);
        env.dmlAsyncDeferTiled = true;
        env.boGpuDirty = true;

        ScanoutBoFlow dccBo1 {};
        dccBo1.boToken       = 0xDCC1u;
        dccBo1.gpuMc         = 0x0000010002000000ull;
        dccBo1.vramPitch     = 128u * 4u;
        dccBo1.size          = dccBytes;
        dccBo1.width         = 128u;
        dccBo1.height        = 128u;
        dccBo1.vramValid     = true;
        dccBo1.writeGen      = 1ull;
        dccBo1.producerReady = true;
        dccBo1.swizzleMode   = kVramFlipSw64k2d;
        dccBo1.dcc           = true;
        env.boByRes[env.resAddr] = dccBo1;

        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "Inline DCC flow adopts & arms cleanly");

        uint64_t arg[1] = { env.txnAddr };
        uint64_t ret = 0u;
        // Frame 1: async DML queues DCC mcache solve and falls back cleanly without mapping VMID 15.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlDccByDisp[0] && env.vmMapCalls == 0u,
                "Frame 1 queues async DCC DML mcache solve before touching VMID 15");

        // Frame 2: DCC DML ready -> maps BO1 in VMID 15 and flips HUBP to VMID=15, DCC=1, SW_MODE=3!
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.hwLastVmid[0] == 15u && env.hwLastDcc[0] &&
                env.hwLastSwizzle[0] == kVramFlipSw64k2d &&
                env.vmMapCalls == 1u && env.vmRefs[0xDCC1u] == 1 && env.boRefs[0xDCC1u] == 1,
                "Frame 2 maps BO1 in MMHUB VMID 15 and flips HUBP with DCC=1");
        const uint64_t bo1Va = env.hwLastMc[0];
        s.check(bo1Va >= 0x0000001000000000ull, "HUBP programmed with VMID 15 GPU VA (not raw MC)");

        // Frame 3: Re-flipping same BO1 deduplicates VMID 15 refcount (exact 1:1 -> still ref=1).
        env.hwEarliestMc[0] = bo1Va;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.vmRefs[0xDCC1u] == 1 && env.boRefs[0xDCC1u] == 1,
                "same-BO DCC flip keeps exact 1:1 VMID 15 and BO refcount");

        // Frame 4: Flip to BO2 -> BO1 moves to retiring (VM ref STILL 1 while EARLIEST_INUSE == bo1Va).
        ScanoutBoFlow dccBo2 = dccBo1;
        dccBo2.boToken = 0xDCC2u;
        dccBo2.gpuMc   = 0x0000010003000000ull;
        env.boByRes[env.resAddr] = dccBo2;
        env.hwFlipLatched[0] = false;
        env.hwEarliestMc[0] = bo1Va;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.vmRefs[0xDCC1u] == 1 && env.vmRefs[0xDCC2u] == 1,
                "BO1 stays mapped in VMID 15 while EARLIEST_INUSE still points to BO1");
        const uint64_t bo2Va = env.hwLastMc[0];

        // Frame 5: Once EARLIEST_INUSE advances to bo2Va, BO1 is unmapped from VMID 15 and released!
        env.hwFlipLatched[0] = true;
        env.hwEarliestMc[0] = bo2Va;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.vmRefs[0xDCC1u] == 0 && env.boRefs[0xDCC1u] == 0 &&
                env.vmRefs[0xDCC2u] == 1 && env.boRefs[0xDCC2u] == 1,
                "EARLIEST_INUSE retirement unmaps BO1 from VMID 15 and releases BO1 cleanly");

        // Frame 6: Withdraw / teardown reverts HUBP to VMID=0, DCC=0, SW_MODE=0 and unmaps BO2.
        withdraw_flow(env);
        s.check(env.hwLastVmid[0] == 0u && !env.hwLastDcc[0] && env.hwLastSwizzle[0] == 0u &&
                env.vmRefs[0xDCC2u] == 0 && env.boRefs[0xDCC2u] == 0,
                "withdraw reverts HUBP to VMID=0/DCC=0/SW_MODE=0 and unmaps remaining VMID 15 BO");
    }
}

void test_vram_flip_pending_txn_samebo_and_scanout_retire_query(Suite &s) {
    // 1. Pipelined transactions never clobber an unlatched pendingTxn, and
    //    isTransactionComplete(oldTxn) never returns 1 while HUBP EARLIEST_INUSE
    //    is still scanning oldTxn's displaced frontbuffer (primary + secondary).
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.secondaryPublished = true;
        env.probeInstallsSecondPipe = true;
        env.sampleFrameOk = true;
        env.otgFrameCount[0] = 10u;
        env.otgFrameCount[1] = 100u;
        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk && env.pipeMap.count == 2u,
                "pipelined/scanout-retire test adopts & arms cleanly");

        constexpr uint64_t kBo1Tok = 0xE101ull;
        constexpr uint64_t kBo2Tok = 0xE102ull;
        constexpr uint64_t kBo3Tok = 0xE103ull;
        constexpr uint64_t kBo1Mc  = 0x0000010910000000ull;
        constexpr uint64_t kBo2Mc  = 0x0000010920000000ull;
        constexpr uint64_t kBo3Mc  = 0x0000010930000000ull;
        constexpr uint64_t kTxn3   = 0xffffff8000105600ull;
        env.mem.alloc(kTxn3, kTxnSize);
        env.mem.wr<uint64_t>(kTxn3 + kTxnPlanes, env.planesAddr);
        env.mem.wr<uint64_t>(kTxn3 + kTxnDirty, kDirtyPlane0);
        env.mem.wr<uint32_t>(kTxn3 + kTxnStatus, 0u);
        env.classNames[kTxn3] = kTxnClass;

        uint64_t ret = 0ull;
        uint64_t sub1[1] = { env.txnAddr };
        uint64_t arg1[1] = { env.txnAddr };
        uint64_t arg2[1] = { env.txn2Addr };
        uint64_t arg3[1] = { kTxn3 };

        // Pure-VRAM resource (kResSysMem == 0) still calls note_display_source in submit_prepare!
        env.mem.wr<uint64_t>(env.resAddr + kResSysMem, 0ull);
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo1Tok, kBo1Mc, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
        };
        env.submittedSurface = 0ull;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, sub1, 1u, &ret) == 1 &&
                ret == kWillPerform && env.submittedSurface == env.surfAddr,
                "pure-VRAM submit_prepare records note_display_source even when kResSysMem == 0");

        // Flip secondary Display 1 (pipe2Addr, hubp=1, otg=1) to BO1 and latch it.
        env.hwFlipLatched[1] = true;
        env.hwEarliestMc[1]  = kBo1Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
                ret == 1ull,
                "secondary Display 1 flips and latches BO1");

        // Stationary active BO1 reports kScanoutBoStationaryActive (never deadlock-wait!).
        ScanoutBoQuery qAct = pipe_flip_bo_scanout_state(env.flipTable, kBo1Tok);
        s.check(qAct.state == kScanoutBoStationaryActive && qAct.hubp == 1u && qAct.dispIdx == 1u &&
                qAct.boMc == kBo1Mc,
                "stationary active secondary BO reports kScanoutBoStationaryActive");
        s.check(pipe_flip_bo_scanout_state(env.flipTable, 0xDEADull).state == kScanoutBoIdle,
                "untracked BO reports kScanoutBoIdle");

        // Queue BO2 (txn2) and then BO3 (txn3) BEFORE VUPDATE while EARLIEST_INUSE stays on BO1!
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo2Tok, kBo2Mc, 256ull * 8ull, 256u, 64u, 8u, true, 2ull, true, true, 1u, 1u
        };
        env.hwFlipLatched[1] = false;
        env.hwEarliestMc[1]  = kBo1Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped,
                "secondary Display 1 queues BO2 while HUBP1 still scans BO1");

        // Displaced BO1 is now kScanoutBoRetiring on secondary HUBP1!
        ScanoutBoQuery qRet = pipe_flip_bo_scanout_state(env.flipTable, kBo1Tok);
        s.check(qRet.state == kScanoutBoRetiring && qRet.hubp == 1u && qRet.otg == 1u &&
                qRet.dispIdx == 1u && qRet.boMc == kBo1Mc && qRet.expectedMc == kBo2Mc,
                "displaced secondary BO1 reports kScanoutBoRetiring with exact HUBP/OTG/MC");
        s.check(!scanout_bo_hw_off_surface(true, kBo1Mc, kBo1Mc) &&
                !scanout_bo_hw_off_surface(false, kBo1Mc, kBo2Mc) &&
                !scanout_bo_hw_off_surface(true, kBo1Mc, 0ull) &&
                scanout_bo_hw_off_surface(true, kBo1Mc, kBo2Mc),
                "scanout_bo_hw_off_surface requires pollOk && earliestMc != 0 && earliestMc != boMc");

        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo3Tok, kBo3Mc, 256ull * 8ull, 256u, 64u, 8u, true, 3ull, true, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg3, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped,
                "secondary Display 1 pipelines BO3 before BO2 latches");

        // Neither txn2 nor txn3 may complete while HUBP1 EARLIEST_INUSE is still BO1!
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                ret == 0ull,
                "pipelined txn2 stays incomplete (0) while EARLIEST_INUSE is still displaced BO1");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg3, 1u, &ret) == 1 &&
                ret == 0ull,
                "pipelined txn3 stays incomplete (0) while EARLIEST_INUSE is still BO1");

        // Once HUBP1 advances to BO2 (mid-pipeline), txn2 completes (BO1 retires) while txn3 stays pending!
        env.hwEarliestMc[1] = kBo2Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBo1Tok] == 0 && env.boRefs[kBo2Tok] == 1,
                "txn2 completes and retires BO1 once HUBP1 advances from BO1 to BO2");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg3, 1u, &ret) == 1 &&
                ret == 0ull && env.boRefs[kBo2Tok] == 1,
                "txn3 stays incomplete (0) while HUBP1 is still on txn3's displaced BO2");

        // Once HUBP1 latches BO3, txn3 completes and BO2 retires cleanly.
        env.hwFlipLatched[1] = true;
        env.hwEarliestMc[1]  = kBo3Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg3, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBo2Tok] == 0 && env.boRefs[kBo3Tok] == 1,
                "txn3 completes and retires BO2 once HUBP1 latches BO3");

        // 2. sameBo flip (BO3 -> BO3) must wait for OTG frame count advance even if hwLatched is true!
        env.hwFlipLatched[1] = true;
        env.hwEarliestMc[1]  = kBo3Mc;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped && env.flipTable.vramSameBo == 1ull,
                "sameBo flip on secondary Display 1 committed");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
                ret == 0ull,
                "sameBo isTransactionComplete returns 0 before OTG frame count advances");
        env.otgFrameCount[1] += 1u;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
                ret == 1ull,
                "sameBo isTransactionComplete returns 1 after OTG frame count advances");

        // 3. kPfVramHeldBusy paces completion across one OTG VBL edge when frame counter is available.
        env.boByRes[env.resAddr] = ScanoutBoFlow{
            kBo1Tok, kBo1Mc, 256ull * 8ull, 256u, 64u, 8u, true, 4ull, false, true, 1u, 1u
        };
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramHeldBusy && env.boRefs[kBo3Tok] == 1,
                "kPfVramHeldBusy retains active BO3 when BO1 producer is busy");
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                ret == 0ull && env.boRefs[kBo3Tok] == 1,
                "kPfVramHeldBusy txn waits for next OTG VBL frame advance instead of spinning same-frame");
        env.otgFrameCount[1] += 1u;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                ret == 1ull && env.boRefs[kBo3Tok] == 1,
                "kPfVramHeldBusy txn completes after OTG frame advance while BO3 remains pinned");

        // 4. Deadlock-freedom: if BO3 is in retiring[] AND re-flipped back to activeBo,
        //    pipe_flip_bo_scanout_state returns kScanoutBoStationaryActive (not Retiring!).
        PipeFlipTable ft {};
        ft.s[0].vramActive = true;
        ft.s[0].activeBo = kBo3Tok;
        ft.s[0].activeMc = kBo3Mc;
        ft.s[0].pendingMc = kBo3Mc;
        ft.s[0].retiring[0] = RetiringBo{ kBo3Tok, kBo3Mc, 100ull, false };
        ft.s[0].retireCount = 1u;
        s.check(pipe_flip_bo_scanout_state(ft, kBo3Tok).state == kScanoutBoStationaryActive,
                "BO both activeBo and retiring[] reports kScanoutBoStationaryActive (deadlock-free)");

        // 5. Modeset teardown waits for VMID 0 fallback latch BEFORE unmapping VMID 15 PTBs,
        //    and quarantines (leaks) the VMID 15 slot fail-closed if fallback latch times out.
        {
            MockEnv tdEnv;
            tdEnv.pipes[0] = tdEnv.pipeAddr;
            tdEnv.nPipes = 1u;
            PipeFlipSlot &sl = tdEnv.flipTable.s[0];
            sl.vramActive = true;
            sl.dispIdx = 0u;
            sl.otg = 0u;
            sl.hubp = 0u;
            sl.activeBo = 0xAA01ull;
            sl.activeMc = 0x0000001000000000ull;
            sl.activeVmMapped = true;
            sl.fallbackMc = 0x0000008005E00000ull;
            sl.fallbackPitchPx = 2560u;
            sl.fallbackFmt = 8u;
            tdEnv.boRefs[0xAA01ull] = 1;
            flip_teardown_disp_flow(tdEnv, 0u, /*restoreHw=*/true, /*leak=*/false, /*syncRelease=*/false);
            s.check(tdEnv.waitFallbackCalls == 1u && tdEnv.waitFallbackCallsAtDefer == 1u &&
                    tdEnv.deferredRels.size() == 1u && !tdEnv.deferredRels[0].leak &&
                    tdEnv.deferredRels[0].vmMapped,
                    "flip_teardown_disp_flow waits for VMID 0 fallback latch before unmapping VMID 15 slot");
        }
        {
            MockEnv tdEnv;
            tdEnv.pipes[0] = tdEnv.pipeAddr;
            tdEnv.nPipes = 1u;
            tdEnv.waitFallbackShouldFail = true;
            PipeFlipSlot &sl = tdEnv.flipTable.s[0];
            sl.vramActive = true;
            sl.dispIdx = 0u;
            sl.otg = 0u;
            sl.hubp = 0u;
            sl.activeBo = 0xAA02ull;
            sl.activeMc = 0x0000001000000000ull;
            sl.activeVmMapped = true;
            sl.fallbackMc = 0x0000008005E00000ull;
            sl.fallbackPitchPx = 2560u;
            sl.fallbackFmt = 8u;
            tdEnv.boRefs[0xAA02ull] = 1;
            flip_teardown_disp_flow(tdEnv, 0u, /*restoreHw=*/true, /*leak=*/false, /*syncRelease=*/false);
            s.check(tdEnv.waitFallbackCalls == 1u && tdEnv.deferredRels.size() == 1u &&
                    tdEnv.deferredRels[0].leak && tdEnv.deferredRels[0].vmMapped,
                    "flip_teardown_disp_flow quarantines VMID 15 slot fail-closed on fallback latch timeout");
        }

        // 6. Bounded pending-flip latch wait: when BO2 is still unlatched in HUBP and BO3
        //    arrives, perform_inner waits for BO2 to latch and retires BO1 BEFORE programming BO3
        //    so BO2 is never silently overwritten in HUBP before VUPDATE.
        {
            PipeFlipSlot sl {};
            sl.vramActive = true;
            sl.activeBo = kBo2Tok;
            sl.activeMc = kBo2Mc;
            sl.flipPending = true;
            sl.pendingMc = kBo2Mc;
            sl.pendingTxnCount = 1u;
            sl.pendingTxns[0] = PendingFlipTxn{ 2ull, kBo2Mc, kBo1Mc, 100ull, 1u, false, true, false };
            s.check(pipe_flip_needs_latch_wait(sl, kBo3Tok),
                    "pipe_flip_needs_latch_wait returns true for unlatched HW flip to different BO");
            s.check(!pipe_flip_needs_latch_wait(sl, kBo2Tok),
                    "pipe_flip_needs_latch_wait returns false for sameBo flip");
            sl.pendingTxns[0].heldBusy = true;
            s.check(!pipe_flip_needs_latch_wait(sl, kBo3Tok),
                    "pipe_flip_needs_latch_wait returns false when only heldBusy txns are pending");
            sl.pendingTxns[0].heldBusy = false;
            sl.pendingTxns[0].sameBo = true;
            s.check(!pipe_flip_needs_latch_wait(sl, kBo3Tok),
                    "pipe_flip_needs_latch_wait returns false when only sameBo txns are pending");
            sl.pendingTxns[0].sameBo = false;
            sl.restoringFb = true;
            s.check(!pipe_flip_needs_latch_wait(sl, kBo3Tok),
                    "pipe_flip_needs_latch_wait returns false during fallback restore");

            // End-to-end perform_inner: queue BO1 (latched), queue BO2 (unlatched), then submit BO3
            // with waitPendingFlipShouldLatch=true -> waits on BO2, retires BO1, then flips to BO3.
            env.waitPendingFlipCalls = 0u;
            env.waitPendingFlipLastMc = 0ull;
            env.waitPendingFlipShouldLatch = true;
            env.hwFlipLatched[1] = true;
            env.hwEarliestMc[1] = kBo3Mc;
            env.boByRes[env.resAddr] = ScanoutBoFlow{
                kBo1Tok, kBo1Mc, 256ull * 8ull, 256u, 64u, 8u, true, 5ull, true, true, 1u, 1u
            };
            s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
                    env.lastPerfReason == kPfVramFlipped && env.waitPendingFlipCalls == 0u,
                    "first flip (BO1) after idle needs no latch wait");
            env.hwFlipLatched[1] = true;
            env.hwEarliestMc[1] = kBo1Mc;
            env.boByRes[env.resAddr] = ScanoutBoFlow{
                kBo2Tok, kBo2Mc, 256ull * 8ull, 256u, 64u, 8u, true, 6ull, true, true, 1u, 1u
            };
            s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
                    env.lastPerfReason == kPfVramFlipped && env.waitPendingFlipCalls == 0u,
                    "second flip (BO2) after BO1 latched needs no latch wait");
            // Keep BO2 unlatched in HUBP while BO3 arrives!
            env.hwFlipLatched[1] = false;
            env.hwEarliestMc[1] = kBo1Mc;
            env.boByRes[env.resAddr] = ScanoutBoFlow{
                kBo3Tok, kBo3Mc, 256ull * 8ull, 256u, 64u, 8u, true, 7ull, true, true, 1u, 1u
            };
            s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg3, 1u, &ret) == 1 &&
                    env.lastPerfReason == kPfVramFlipped &&
                    env.waitPendingFlipCalls == 1u &&
                    env.waitPendingFlipLastMc == kBo2Mc &&
                    env.boRefs[kBo1Tok] == 0 && env.boRefs[kBo2Tok] == 1 && env.boRefs[kBo3Tok] == 1,
                    "BO3 arrival waits for unlatched BO2, retires BO1, and preserves BO2 until BO3 latches");
            env.waitPendingFlipShouldLatch = false;
        }
    }
}

void test_odm_dual_hubp_flip_latch_retire_and_teardown(Suite &s) {
    MockEnv env;
    env.setupDefaultObjects();
    env.secondaryPublished = true;
    env.probeInstallsSecondPipe = true;
    s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
            "ODM dual-HUBP test adopts and arms both displays");

    env.sampleFrameOk = true;
    env.hwByDisp[1].ready = true;
    env.hwByDisp[1].vblArmed = true;
    env.hwByDisp[1].dispIdx = 1u;
    env.hwByDisp[1].otg = 2u;
    env.hwByDisp[1].nHubps = 2u;
    env.hwByDisp[1].hubps[0] = 2u;
    env.hwByDisp[1].hubps[1] = 3u;
    env.hwByDisp[1].width = 64u;
    env.hwByDisp[1].height = 8u;
    env.hwByDisp[1].pitchPx = 64u;
    env.hwByDisp[1].fallbackPitchPx = 64u;
    env.hwByDisp[1].fmt = kPlaneFmtARGB8888;
    env.hwByDisp[1].fallbackFmt = kPlaneFmtARGB8888;
    env.hwByDisp[1].scanoutLo = 0x8000000000ull;
    env.hwByDisp[1].scanoutHi = 0x8100000000ull;
    env.hwByDisp[1].fallbackMc = 0x8001000000ull;
    env.hwByDisp[1].fallbackBytes = 256ull * 8ull;

    const uint64_t kBo1Tok = 0xB101ull, kBo1Mc = 0x8002000000ull;
    const uint64_t kBo2Tok = 0xB102ull, kBo2Mc = 0x8003000000ull;
    const uint64_t kBo3Tok = 0xB103ull, kBo3Mc = 0x8004000000ull;
    constexpr uint64_t kTxn3 = 0xffffff8000106600ull;
    env.mem.alloc(kTxn3, kTxnSize);
    env.mem.wr<uint64_t>(kTxn3 + kTxnPlanes, env.planesAddr);
    env.mem.wr<uint64_t>(kTxn3 + kTxnDirty, kDirtyPlane0);
    env.mem.wr<uint32_t>(kTxn3 + kTxnStatus, 0u);
    env.classNames[kTxn3] = kTxnClass;

    uint64_t ret = 0ull;
    const uint64_t arg1[1] = { env.txnAddr };
    const uint64_t arg2[1] = { env.txn2Addr };
    const uint64_t arg3[1] = { kTxn3 };

    // 1. Flip 2:1 ODM secondary (HUBP2 + HUBP3) to BO1 and latch both pipes.
    env.boByRes[env.resAddr] = ScanoutBoFlow{
        kBo1Tok, kBo1Mc, 256ull * 8ull, 256u, 64u, 8u, true, 1ull, true, true, 1u, 1u
    };
    env.hwFlipLatched[2] = true;
    env.hwFlipLatched[3] = true;
    env.hwEarliestMc[2]  = kBo1Mc;
    env.hwEarliestMc[3]  = kBo1Mc;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfVramFlipped &&
            env.hwLastMc[2] == kBo1Mc && env.hwLastMc[3] == kBo1Mc,
            "2:1 ODM flip programs both HUBP2 and HUBP3 to BO1");

    const ScanoutBoQuery qAct = pipe_flip_bo_scanout_state(env.flipTable, kBo1Tok);
    s.check(qAct.state == kScanoutBoStationaryActive && qAct.nHubps == 2u &&
            qAct.hubps[0] == 2u && qAct.hubps[1] == 3u && qAct.otg == 2u,
            "ScanoutBoQuery tracks both active HUBPs (2 and 3) on 2:1 ODM slot");

    // 2. Flip to BO2 where HUBP2 latched BO2 early while partner HUBP3 still scans BO1!
    env.boByRes[env.resAddr] = ScanoutBoFlow{
        kBo2Tok, kBo2Mc, 256ull * 8ull, 256u, 64u, 8u, true, 2ull, true, true, 1u, 1u
    };
    env.hwFlipLatched[2] = true;
    env.hwEarliestMc[2]  = kBo2Mc;
    env.hwFlipLatched[3] = false;
    env.hwEarliestMc[3]  = kBo1Mc;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfVramFlipped,
            "2:1 ODM queues BO2 across HUBP2 and HUBP3");

    const uint64_t splitMcs[2] = { kBo2Mc, kBo1Mc };
    const uint64_t bothMcs[2]  = { kBo2Mc, kBo2Mc };
    s.check(!scanout_bo_hw_off_surface_multi(true, kBo1Mc, splitMcs, 2u) &&
            scanout_bo_hw_off_surface_multi(true, kBo1Mc, bothMcs, 2u) &&
            !scanout_bo_hw_off_surface_multi(false, kBo1Mc, bothMcs, 2u),
            "scanout_bo_hw_off_surface_multi requires ALL active HUBPs to leave displaced BO1");

    const ScanoutBoQuery qRet = pipe_flip_bo_scanout_state(env.flipTable, kBo1Tok);
    s.check(qRet.state == kScanoutBoRetiring && qRet.nHubps == 2u &&
            qRet.hubps[0] == 2u && qRet.hubps[1] == 3u,
            "retiring BO1 query reports both HUBP2 and HUBP3");

    // iscomplete MUST stay 0 and MUST NOT retire BO1 while HUBP3 lags on BO1!
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
            ret == 0ull && env.boRefs[kBo1Tok] == 1 && env.boRefs[kBo2Tok] == 1,
            "iscomplete stays 0 and pins displaced BO1 while partner HUBP3 lags on BO1");

    // Once partner HUBP3 latches BO2, txn2 completes and BO1 retires cleanly.
    env.hwFlipLatched[3] = true;
    env.hwEarliestMc[3]  = kBo2Mc;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 278u, env.pipe2Addr, arg2, 1u, &ret) == 1 &&
            ret == 1ull && env.boRefs[kBo1Tok] == 0 && env.boRefs[kBo2Tok] == 1,
            "iscomplete returns 1 and retires BO1 only after BOTH HUBP2 and HUBP3 latch BO2");

    // 3. Pending-flip latch wait when BO3 arrives while HUBP3 still hasn't latched BO2.
    env.hwFlipLatched[2] = true;
    env.hwEarliestMc[2]  = kBo2Mc;
    env.hwFlipLatched[3] = false;
    env.hwEarliestMc[3]  = kBo1Mc;
    env.boByRes[env.resAddr] = ScanoutBoFlow{
        kBo3Tok, kBo3Mc, 256ull * 8ull, 256u, 64u, 8u, true, 3ull, true, true, 1u, 1u
    };
    env.waitPendingFlipCalls = 0u;
    env.waitPendingFlipLastNHubps = 0u;
    env.waitPendingFlipShouldLatch = true;
    // Queue BO2 back so pendingTxns is non-empty, then queue BO3.
    env.boByRes[env.resAddr] = ScanoutBoFlow{
        kBo1Tok, kBo1Mc, 256ull * 8ull, 256u, 64u, 8u, true, 4ull, true, true, 1u, 1u
    };
    env.hwFlipLatched[2] = true;
    env.hwEarliestMc[2]  = kBo2Mc;
    env.hwFlipLatched[3] = true;
    env.hwEarliestMc[3]  = kBo2Mc;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg1, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfVramFlipped,
            "2:1 ODM queues BO1 while HUBP2/3 currently scan BO2");
    env.hwFlipLatched[2] = true;
    env.hwEarliestMc[2]  = kBo1Mc;
    env.hwFlipLatched[3] = false;
    env.hwEarliestMc[3]  = kBo2Mc;
    env.boByRes[env.resAddr] = ScanoutBoFlow{
        kBo3Tok, kBo3Mc, 256ull * 8ull, 256u, 64u, 8u, true, 5ull, true, true, 1u, 1u
    };
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipe2Addr, arg3, 1u, &ret) == 1 &&
            env.lastPerfReason == kPfVramFlipped &&
            env.waitPendingFlipCalls == 1u && env.waitPendingFlipLastNHubps == 2u &&
            env.boRefs[kBo2Tok] == 0 && env.boRefs[kBo1Tok] == 1 && env.boRefs[kBo3Tok] == 1,
            "2:1 ODM wait_pending_flip_latched polls both HUBP2+HUBP3 before programming BO3");
    env.waitPendingFlipShouldLatch = false;

    // 4. Modeset teardown restores and waits for fallback latch on BOTH HUBP2 and HUBP3.
    env.restoreFallbackLastNHubps = 0u;
    env.waitFallbackLastNHubps = 0u;
    flip_teardown_disp_flow(env, 1u, /*restoreHw=*/true, /*leak=*/false, /*syncRelease=*/true);
    s.check(env.restoreFallbackLastNHubps == 2u && env.waitFallbackLastNHubps == 2u &&
            env.hwLastMc[2] == env.hwByDisp[1].fallbackMc &&
            env.hwLastMc[3] == env.hwByDisp[1].fallbackMc &&
            env.boRefs[kBo1Tok] == 0 && env.boRefs[kBo3Tok] == 0,
            "flip_teardown_disp_flow restores and waits for fallback latch on BOTH HUBP2 and HUBP3");
}

void test_tiled_4bpp_to_8bpp_fp16_and_back_dml_slots(Suite &s) {
    // 1. Pure vram_flip_validate enforces exact 6-slot (bpp, sw, dcc) snapshot availability.
    {
        VramFlipIn vin {};
        vin.hasBo         = true;
        vin.vramValid     = true;
        vin.writeGen      = 1ull;
        vin.producerReady = true;
        vin.gpuMc         = 0x0000010001000000ull; // 64 KiB aligned
        vin.surfW         = 128u;
        vin.surfH         = 128u;
        vin.surfBpr       = 128u * 8u;
        vin.surfBpe       = 8u;
        vin.surfFmt       = kFmtRGhA;
        vin.surfPlanes    = 1u;
        vin.vramPitch     = 128u * 8u;
        vin.boSize        = 128ull * 128ull * 8ull;
        vin.boWidth       = 128u;
        vin.boHeight      = 128u;
        vin.pipeReady     = true;
        vin.pipeVblArmed  = true;
        vin.pipeW         = 128u;
        vin.pipeH         = 128u;
        vin.pipePitchPx   = 128u;
        vin.pipeFmt       = kPlaneFmtARGB8888;
        vin.pipeSwMode    = kVramFlipSw64k2d;
        vin.pipeDcc       = false;
        vin.scanoutLo     = 0x0000010000000000ull;
        vin.scanoutHi     = 0x0000050000000000ull;
        vin.boSwMode      = kVramFlipSw64k2d;
        vin.tiledAllowed  = true;
        vin.tiledDmlReady = true;
        vin.fp16DmlReady  = true;
        // Only 4-BPP linear + 4-BPP SW_64KB_2D slots cached: 8-BPP SW_64KB_2D MUST fail closed!
        vin.dmlSlotMask = rdna4dcn::pipe_dml_slot_bit(4u, 0u, false) |
                          rdna4dcn::pipe_dml_slot_bit(4u, 3u, false);
        s.check(vram_flip_validate(vin) == kVfTiledOrDcc,
                "8-BPP SW_64KB_2D rejected fail-closed when only 4-BPP SW_64KB_2D DML slot is cached");

        // Once 8-BPP SW_64KB_2D slot is cached, 8-BPP SW_64KB_2D is admitted while 8-BPP DCC stays rejected.
        vin.dmlSlotMask |= rdna4dcn::pipe_dml_slot_bit(8u, 3u, false);
        s.check(vram_flip_validate(vin) == kVfAdmit,
                "8-BPP SW_64KB_2D admitted once exact 8-BPP tiled DML slot is cached");

        auto dcc8 = vin;
        dcc8.boDcc = true;
        dcc8.dccAllowed = true;
        dcc8.dccDmlReady = true;
        s.check(vram_flip_validate(dcc8) == kVfTiledOrDcc,
                "8-BPP SW_64KB_2D+DCC rejected until exact 8-BPP DCC DML slot is cached");
        dcc8.dmlSlotMask |= rdna4dcn::pipe_dml_slot_bit(8u, 3u, true);
        s.check(vram_flip_validate(dcc8) == kVfAdmit,
                "8-BPP SW_64KB_2D+DCC admitted once exact 8-BPP DCC DML slot is cached");
    }

    // 2. Live round-trip: 4-BPP SW_64KB_2D -> 8-BPP FP16 ('RGhA') SW_64KB_2D -> back to 4-BPP SW_64KB_2D
    //    with 4-BPP DML budget reclaim once hardware is scanning 4-BPP again.
    {
        MockEnv env;
        env.setupDefaultObjects();
        env.dmlTrackSlotMask = true;
        env.hwByDisp[0].width           = 128u;
        env.hwByDisp[0].height          = 128u;
        env.hwByDisp[0].pitchPx         = 128u;
        env.hwByDisp[0].fallbackPitchPx = 128u;
        const uint64_t srcAddr = 0xFFFFFF80003C0000ull;
        constexpr uint64_t bpr4 = 128ull * 4ull;
        constexpr uint64_t bpr8 = 128ull * 8ull;
        constexpr uint64_t bytes8 = bpr8 * 128ull;
        env.mem.alloc(srcAddr, bytes8);
        env.srcAddr = srcAddr;
        env.mem.wr<uint64_t>(env.surfAddr + kSurfW, 128u);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfH, 128u);
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, bpr4);
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 4u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtBGRA);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, bpr4);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, bpr4 * 128ull);
        env.mem.wr<uint16_t>(env.resAddr + kResW, 128u);
        env.mem.wr<uint16_t>(env.resAddr + kResH, 128u);

        ScanoutBoFlow bo4 {};
        bo4.boToken       = 0x4B00u;
        bo4.gpuMc         = 0x0000010002000000ull;
        bo4.vramPitch     = static_cast<uint32_t>(bpr4);
        bo4.size          = bpr4 * 128ull;
        bo4.width         = 128u;
        bo4.height        = 128u;
        bo4.vramValid     = true;
        bo4.writeGen      = 1ull;
        bo4.producerReady = true;
        bo4.swizzleMode   = kVramFlipSw64k2d;
        env.boByRes[env.resAddr] = bo4;

        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "tiled 4-BPP <-> 8-BPP test adopts & arms cleanly");

        uint64_t arg[1] = { env.txnAddr };
        uint64_t ret = 0u;
        // Frame 1: promote 4-BPP SW_64KB_2D and flip.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.hwLastSwizzle[0] == kVramFlipSw64k2d &&
                env.hwLastCnvcFmt[0] == kPlaneFmtARGB8888,
                "Frame 1 flips 4-BPP SW_64KB_2D zero-copy");

        // Frame 2: Blender opens -> 8-BPP FP16 ('RGhA') SW_64KB_2D while sw is ALREADY 3.
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, bpr8);
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 8u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtRGhA);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, bpr8);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, bytes8);
        ScanoutBoFlow bo8 = bo4;
        bo8.boToken   = 0x8B00u;
        bo8.gpuMc     = 0x0000010003000000ull;
        bo8.vramPitch = static_cast<uint32_t>(bpr8);
        bo8.size      = bytes8;
        bo8.writeGen  = 2ull;
        env.boByRes[env.resAddr] = bo8;
        env.dmlAsyncDeferTiled = true;
        env.boGpuDirty = true;
        const uint32_t dmlBefore8 = env.dmlBppCalls;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlBppCalls == dmlBefore8 + 1u &&
                env.dmlBppByDisp[0] == 8u &&
                (env.dmlSlotMaskByDisp[0] & rdna4dcn::pipe_dml_slot_bit(8u, 3u, false)) != 0u &&
                (env.dmlSlotMaskByDisp[0] & rdna4dcn::pipe_dml_slot_bit(4u, 3u, false)) != 0u,
                "Frame 2 queues async 8-BPP SW_64KB_2D DML solve while preserving 4-BPP SW_64KB_2D slot");

        // Frame 3: 8-BPP SW_64KB_2D slot ready -> flips zero-copy CNVC=25 + SW_64KB_2D!
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.hwLastSwizzle[0] == kVramFlipSw64k2d &&
                env.hwLastCnvcFmt[0] == kPlaneFmtABGR16161616F &&
                env.primaryPlaneFmt == kPlaneFmtABGR16161616F,
                "Frame 3 flips native 8-BPP FP16 SW_64KB_2D zero-copy");

        // Frame 4: Blender closes -> back to 4-BPP SW_64KB_2D flips immediately on preserved 4-BPP slot!
        env.mem.wr<uint64_t>(env.surfAddr + kSurfBpr, bpr4);
        env.mem.wr<uint16_t>(env.surfAddr + kSurfBpe, 4u);
        env.mem.wr<uint32_t>(env.surfAddr + kSurfFmt, kFmtBGRA);
        env.mem.wr<uint64_t>(env.resAddr + kResBpr, bpr4);
        env.mem.wr<uint64_t>(env.smAddr + kSmLen, bpr4 * 128ull);
        bo4.writeGen = 3ull;
        env.boByRes[env.resAddr] = bo4;
        const uint32_t dmlBeforeClose = env.dmlBppCalls;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.hwLastSwizzle[0] == kVramFlipSw64k2d &&
                env.hwLastCnvcFmt[0] == kPlaneFmtARGB8888 &&
                env.primaryPlaneFmt == kPlaneFmtARGB8888 &&
                env.dmlBppCalls == dmlBeforeClose,
                "Frame 4 flips immediately back to 4-BPP SW_64KB_2D before reclaiming 8-BPP DET budget");

        // Frame 5: now that HW is back on 4-BPP, submit_prepare reclaims 4-BPP DML budget.
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.dmlBppCalls == dmlBeforeClose + 1u &&
                env.dmlBppByDisp[0] == 4u,
                "Frame 5 reclaims 4-BPP SW_64KB_2D DML budget after HW switched back to 4-BPP");
    }
}

void test_transition_busy_race_and_submit_skip(Suite &s) {
    // 1. submit_prepare skips BO prepare, VRAM->SysMem pageoff, DML ensure, and MD prepare
    //    immediately with kMdSkipTransition while transition_busy(pipe) is active (e.g., WSAA Defer).
    {
        MockEnv env;
        env.setupDefaultObjects();
        ScanoutBoFlow bo {};
        bo.boToken       = 0x9100u;
        bo.gpuMc         = 0x0000010002000000ull;
        bo.vramPitch     = env.consoleStride;
        bo.size          = sizeof(env.consoleBuf);
        bo.width         = env.consoleW;
        bo.height        = env.consoleH;
        bo.vramValid     = true;
        bo.writeGen      = 1ull;
        bo.producerReady = true;
        env.boByRes[env.resAddr] = bo;
        env.boGpuDirty = true;

        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "submit_prepare transition skip test adopts and arms cleanly");

        env.transitionBusy = true;
        const uint32_t prepRes = submit_prepare(env, env.pipeAddr, env.txnAddr);
        s.check(prepRes == kMdSkipTransition &&
                env.boPrepareCalls == 0u &&
                env.boPageoffCalls == 0u &&
                env.mdPrepareCount == 0u &&
                env.dmlBppCalls == 0u,
                "submit_prepare returns kMdSkipTransition with zero prepare/pageoff/DML work during transition");
        env.transitionBusy = false;
    }

    // 2. perform_inner mid-call transitionBusy 0->1 race:
    //    (A) hw.transitionBusy flips 0->1 inside pipe_hw_info after top-of-function check.
    //    (B) transition_busy flips 0->1 inside program_flip after pipe_hw_info succeeded.
    //    In both cases perform_inner must return kPfTransition immediately, release ONLY the
    //    newly looked-up BO token, and NEVER call restore_pipe_fallback or mutate activeBo /
    //    vramActive / dispFlipOwned / console VRAM.
    {
        MockEnv env;
        env.setupDefaultObjects();
        ScanoutBoFlow bo1 {};
        bo1.boToken       = 0xA100u;
        bo1.gpuMc         = 0x0000010004000000ull;
        bo1.vramPitch     = env.consoleStride;
        bo1.size          = sizeof(env.consoleBuf);
        bo1.width         = env.consoleW;
        bo1.height        = env.consoleH;
        bo1.vramValid     = true;
        bo1.writeGen      = 1ull;
        bo1.producerReady = true;
        env.boByRes[env.resAddr] = bo1;

        s.check(adopt_flow(env) == kOk && arm_flow(env, 1ull) == kOk,
                "mid-call transitionBusy race test adopts and arms cleanly");

        uint64_t arg[1] = { env.txnAddr };
        uint64_t ret = 0ull;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 279u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfVramFlipped &&
                env.flipTable.s[0].vramActive &&
                env.flipTable.s[0].activeBo == bo1.boToken &&
                env.boRefs[bo1.boToken] == 1 &&
                env.dispFlipOwned,
                "Frame 1 establishes live zero-copy VRAM scanout on bo1");

        // Case A: transitionBusy flips 0->1 inside pipe_hw_info during Frame 2.
        ScanoutBoFlow bo2 = bo1;
        bo2.boToken  = 0xA200u;
        bo2.gpuMc    = 0x0000010005000000ull;
        bo2.writeGen = 2ull;
        env.boByRes[env.resAddr] = bo2;
        env.flipTransitionBusyOnHwQuery = true;
        const uint64_t writesBeforeA = env.consoleWrites;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfTransition &&
                env.boRefs[bo2.boToken] == 0 &&
                env.boLeakCount[bo2.boToken] == 0u &&
                env.boRefs[bo1.boToken] == 1 &&
                env.flipTable.s[0].vramActive &&
                env.flipTable.s[0].activeBo == bo1.boToken &&
                env.flipTable.s[0].retireCount == 0u &&
                env.flipTable.restores == 0u &&
                env.restoreFallbackCalls == 0u &&
                env.dispFlipOwned &&
                env.consoleWrites == writesBeforeA,
                "Case A: mid-call hw.transitionBusy 0->1 returns kPfTransition without restore or BO leak");

        // Case B: transitionBusy clears, then flips 0->1 inside program_flip during Frame 3.
        env.transitionBusy = false;
        ScanoutBoFlow bo3 = bo1;
        bo3.boToken  = 0xA300u;
        bo3.gpuMc    = 0x0000010006000000ull;
        bo3.writeGen = 3ull;
        env.boByRes[env.resAddr] = bo3;
        env.flipTransitionBusyOnProgramFlip = true;
        const uint64_t writesBeforeB = env.consoleWrites;
        s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 277u, env.pipeAddr, arg, 1u, &ret) == 1 &&
                env.lastPerfReason == kPfTransition &&
                env.boRefs[bo3.boToken] == 0 &&
                env.boLeakCount[bo3.boToken] == 0u &&
                env.boRefs[bo1.boToken] == 1 &&
                env.flipTable.s[0].vramActive &&
                env.flipTable.s[0].activeBo == bo1.boToken &&
                env.flipTable.s[0].retireCount == 0u &&
                env.flipTable.restores == 0u &&
                env.restoreFallbackCalls == 0u &&
                env.dispFlipOwned &&
                env.consoleWrites == writesBeforeB,
                "Case B: mid-call program_flip transitionBusy 0->1 returns kPfTransition without restore or BO leak");
    }
}

void test_validate_transaction_slot276(Suite &s) {
    // Pure verdict checks.
    TxnValidateIn good {};
    good.txnPtrOk = true;
    good.classOk = true;
    good.fieldsKnown = true;
    good.hasPlane0 = true;
    good.resPtrValid = true;
    good.surfPtrValid = true;
    good.surfPresent = true;
    good.surfKnown = true;
    good.surfW = 3840u;
    good.surfH = 2160u;
    good.surfBpr = 3840ull * 4ull;
    good.surfBpe = 4u;
    s.check(validate_txn_verdict(good) == kIoReturnOk, "validate_txn_verdict accepts valid 4K BGRA8 plane0");

    TxnValidateIn badNull = good;
    badNull.txnPtrOk = false;
    s.check(validate_txn_verdict(badNull) == kIoReturnBadArg, "validate_txn_verdict rejects null txn");

    TxnValidateIn badHung = good;
    badHung.hung = true;
    s.check(validate_txn_verdict(badHung) == kIoReturnAbort, "validate_txn_verdict rejects hung GPU");

    TxnValidateIn badDim = good;
    badDim.surfW = kMaxTxnDimPx + 1u;
    s.check(validate_txn_verdict(badDim) == kIoReturnBadArg, "validate_txn_verdict rejects >16K width");

    TxnValidateIn badBpr = good;
    badBpr.surfBpr = 100ull;
    s.check(validate_txn_verdict(badBpr) == kIoReturnBadArg, "validate_txn_verdict rejects undersized bpr");

    TxnValidateIn badOvf = good;
    badOvf.surfW = 16384u;
    badOvf.surfH = 16384u;
    badOvf.surfBpr = 131072ull;
    badOvf.surfBpe = 8u;
    // 131072 * 16384 = 2 GiB (fits in UINT32_MAX); test overflow at 16384*400000 > UINT32_MAX via bpr > kMaxTxnRowBytes
    badOvf.surfBpr = kMaxTxnRowBytes + 4ull;
    s.check(validate_txn_verdict(badOvf) == kIoReturnBadArg, "validate_txn_verdict rejects >max rowBytes");

    // End-to-end slot 276 hook_dispatch checks via MockEnv.
    MockEnv env;
    env.setupDefaultObjects();
    uint64_t ret = 999ull;
    uint64_t argGood[1] = { env.txnAddr };
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 276u, env.pipeAddr, argGood, 1u, &ret) == 1 &&
            ret == kIoReturnOk,
            "slot 276 accepts valid plane0 transaction");

    uint64_t argNull[1] = { 0ull };
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 276u, env.pipeAddr, argNull, 1u, &ret) == 1 &&
            ret == kIoReturnBadArg,
            "slot 276 rejects null transaction pointer");

    env.isHung = true;
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 276u, env.pipeAddr, argGood, 1u, &ret) == 1 &&
            ret == kIoReturnAbort,
            "slot 276 rejects transaction when GPU is hung");
    env.isHung = false;

    // Corrupt plane0 IOSurface width to 0 -> rejected honestly.
    env.mem.wr<uint64_t>(env.surfAddr + kSurfW, 0ull);
    s.check(hook_dispatch(env, GARNET_VC_DISPLAYPIPE, 276u, env.pipeAddr, argGood, 1u, &ret) == 1 &&
            ret == kIoReturnBadArg,
            "slot 276 rejects zero-width plane0 surface");
}

}  // namespace

int main() {
    Suite s;
    test_pure_helpers(s);
    test_adopt_arm_and_hooks(s);
    test_adopt_null_pipe_refusal(s);
    test_multipipe_adopt_present_and_vbl(s);
    test_crash_guard_same_pid_vs_restart_loop(s);
    test_bounded_ws_rearm_and_fallback(s);
    test_format_conversion_and_transition_guard(s);
    test_adopt_mismatch_retry(s);
    test_rgha_fallback_multidisplay_and_edge_values(s);
    test_atomic_pipe_fb_map_fail_closed(s);
    test_vram_flip_pure_validation(s);
    test_vram_flip_primary_and_secondary_flow(s);
    test_vram_flip_hardening_quarantine_and_authoritative(s);
    test_vram_flip_busy_hold_pageoff_and_dynamic_pitch(s);
    test_dynamic_format_switch_and_fp16_hdr10_vram_flip(s);
    test_sw64kb2d_tiled_vram_flip_and_linear_restore(s);
    test_vram_flip_rotation_validation(s);
    test_gfx12_inline_dcc_vmid15_flip_and_retirement(s);
    test_vram_flip_pending_txn_samebo_and_scanout_retire_query(s);
    test_odm_dual_hubp_flip_latch_retire_and_teardown(s);
    test_tiled_4bpp_to_8bpp_fp16_and_back_dml_slots(s);
    test_transition_busy_race_and_submit_skip(s);
    test_validate_transaction_slot276(s);
    std::printf("native_disp_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
