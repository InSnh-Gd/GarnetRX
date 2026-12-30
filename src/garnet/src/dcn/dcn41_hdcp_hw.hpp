// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdcp_hw.hpp: DCN 4.01 HDCP 1.4 / 2.3 live hardware runtime controller.
//
// Bridges the freestanding rdna4hdcp state machine (dcn41_hdcp_pure.h) to:
//  - DCN 4.01 DP AUX (native DPCD 0x68000..0x6803B, 0x69000..0x6951F in <= 16 B chunks)
//  - DCN 4.01 HDMI DC_I2C (DDC port 0x74 serialized under gDcnI2cLock with EDID/SCDC/DDC-CI)
//  - AMD PSP v14.0.2 (Navi 44) & v14.0.3 (Navi 48) DTM + HDCP Trusted Applications
//  - DCN 4.01 DIO/HPO link & DP stream encryption control via PSP TA
//
// Invariants:
//  - Strictly fail-closed: never reports authenticated or encrypted unless both DTM and HDCP
//    TAs loaded, invoked, and succeeded AND sink verification passed.
//  - Default-ON with explicit garnet-hdcp=0 kill-switch.
//  - Zero SysKC (IOFramebuffer/IODisplay) imports: works under both AuxKC and BootKC LATEBIND=1.
//  - Dedicated leaf IOLock (fLock) released across inter-step sleeps; callers must never hold
//    fFbLock or gNubLock when calling into this controller.
//  - Zero static C++ destructors and tiny kernel stack frames.

#ifndef GARNET_DCN41_HDCP_HW_HPP
#define GARNET_DCN41_HDCP_HW_HPP

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dcn41_hdcp_hw_pure.h"

#ifdef KERNEL
class GarnetDriver;
struct _IOLock;
typedef struct _IOLock IOLock;
struct thread_call;
typedef struct thread_call *thread_call_t;
#include "../amd/amdgpu_vram.h"
#else
class GarnetDriver;
#endif

namespace garnet {
namespace dcn {

// Injectable hardware operations table (used by deterministic Linux ASan+UBSan tests;
// leave callbacks null in kernel to use the real DCN AUX/I2C + PSP TA + VRAM backend).
struct HdcpHwOps {
    void *ctx = nullptr;

    // Transport callbacks
    bool (*dpcdRead)(void *ctx, const rdna4hdcp::DisplayBinding &binding,
                     uint32_t dpcdAddr, uint8_t *buf, uint32_t len) = nullptr;
    bool (*dpcdWrite)(void *ctx, const rdna4hdcp::DisplayBinding &binding,
                      uint32_t dpcdAddr, const uint8_t *buf, uint32_t len) = nullptr;
    bool (*i2cRead)(void *ctx, const rdna4hdcp::DisplayBinding &binding,
                    uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len) = nullptr;
    bool (*i2cWrite)(void *ctx, const rdna4hdcp::DisplayBinding &binding,
                     uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len) = nullptr;

    // PSP TA lifecycle & shared-memory callbacks
    bool (*pspTaReady)(void *ctx) = nullptr;
    bool (*pspTaLoad)(void *ctx, amdgpu::psp_ta::TaFwType fwType,
                      uint64_t shmemBusAddr, uint32_t shmemSize,
                      uint32_t *outSessionId, uint32_t *outStatus) = nullptr;
    bool (*pspTaInvoke)(void *ctx, amdgpu::psp_ta::TaFwType fwType,
                        uint32_t taCmdId, uint32_t *outStatus) = nullptr;
    bool (*pspTaUnload)(void *ctx, amdgpu::psp_ta::TaFwType fwType) = nullptr;
    bool (*pspTaUnloadAll)(void *ctx) = nullptr;

    // Shared-memory host<->PSP transfer callbacks
    bool (*shmemWrite)(void *ctx, amdgpu::psp_ta::TaFwType fwType,
                       const void *src, uint32_t bytes) = nullptr;
    bool (*shmemRead)(void *ctx, amdgpu::psp_ta::TaFwType fwType,
                      void *dst, uint32_t bytes) = nullptr;
    void (*shmemZero)(void *ctx, amdgpu::psp_ta::TaFwType fwType) = nullptr;

    // Monotonic clock & sleep callbacks
    uint64_t (*nowMs)(void *ctx) = nullptr;
    void (*sleepMs)(void *ctx, uint32_t ms) = nullptr;
};

struct HdcpAttrResult {
    bool     supported = false;
    bool     ok        = false;
    uint32_t value     = 0u;
};

class DisplayHdcpController {
public:
    DisplayHdcpController() = default;

    // Driver & test backend wiring
    void attachDriver(GarnetDriver *drv);
    void detachDriver();
    void setHwOps(const HdcpHwOps &ops);

    // Boot-arg kill-switch policy (default ON unless garnet-hdcp=0).
    // Disabling immediately tears down active sessions and unloads HDCP/DTM TAs.
    void setBootPolicy(bool argPresent, uint32_t argValue);
    bool isBootPolicyEnabled() const;
    bool areTasLoaded() const;

    // Head binding & display topology lifecycle (head 0 = primary, 1..3 = secondary).
    // The HdcpHeadBinding overload carries the explicit DTM encoder/PHY identifiers that
    // cannot be recovered from the compact DisplayBinding; the plain overload keeps its
    // routing-only callers working and preserves any previously registered identifiers.
    void bindHead(uint32_t head,
                  const rdna4hdcp::DisplayBinding &binding,
                  bool connected,
                  bool isHpo = false,
                  bool isFrl = false);
    void bindHead(uint32_t head,
                  const hdcp_hw::HdcpHeadBinding &binding,
                  bool connected);
    void unbindHead(uint32_t head);

    // macOS IOFramebuffer attribute handlers ('hdcp' & 'sHDC')
    HdcpAttrResult getHdcpLimitAttr(uint32_t head);
    HdcpAttrResult setHdcpLimitAttr(uint32_t head, uint32_t limitMask);
    HdcpAttrResult getHdcpStateAttr(uint32_t head);
    HdcpAttrResult setHdcpStateAttr(uint32_t head, uint32_t requestVal);

    // Explicit authentication, integrity polling, and CP_IRQ handling
    static constexpr uint32_t kLinkIntegrityPollIntervalMs = 2000u;
    bool authenticateHead(uint32_t head, uint32_t maxSteps = 64u);
    bool pollLinkIntegrity(uint32_t head);
    uint32_t pollAllAuthenticatedHeads();
    bool isLinkPollArmed() const;
    bool onCpIrq(uint32_t head);
    bool forwardDpCpIrqByAux(uint32_t auxInst);
    bool forwardDpCpIrqByOtg(uint32_t otgInst);

    // Deterministic progress hook for the asynchronous per-head authentication worker.
    // In kernel builds the worker is driven by a dedicated thread_call; host tests (and
    // diagnostics) call this to run pending work inline without any concurrency.
    bool runPendingAuthWork(uint32_t head);
    uint32_t runAllPendingAuthWork();

    // Immediate fail-closed teardown & power-management hooks
    void onHpdUnplug(uint32_t head);
    void onModesetBegin(uint32_t head);
    void onModesetComplete(uint32_t head,
                           const rdna4hdcp::DisplayBinding &binding,
                           bool connected,
                           bool isHpo = false,
                           bool isFrl = false);
    void onModesetComplete(uint32_t head,
                           const hdcp_hw::HdcpHeadBinding &binding,
                           bool connected);
    void onDpmsBlank(uint32_t head);
    void onDpmsWake(uint32_t head);
    void onS3Suspend();
    void onS3Resume();
    void onShutdown(bool skipTaUnload = false);

    // Honest read-only diagnostics & IORegistry telemetry
    bool getCapabilityReport(uint32_t head, rdna4hdcp::HdcpCapabilityReport *outReport) const;
    size_t formatStateTelemetry(uint32_t head, char *outBuf, size_t outCap) const;

    // Deterministic timeout override (for fast host unit tests)
    void setHeadTimeouts(uint32_t head, const rdna4hdcp::HdcpTimeouts &timeouts);

private:
    struct HeadSlot {
        bool                      bound            = false;
        bool                      connected        = false;
        bool                      dpmsBlanked      = false;
        bool                      modesetActive    = false;
        bool                      isHpo            = false;
        bool                      isFrl            = false;
        bool                      authDesired      = false;
        bool                      dtmRegistered    = false;
        uint32_t                  limitMask            = hdcp_hw::kHdcpLimitAllowAll;
        uint32_t                  generation           = 0u;
        uint32_t                  lastDestroyedHandle  = 0u;
        // Explicit DTM topology identifiers that DisplayBinding cannot carry.
        uint32_t                  phyId                = 0u;
        uint32_t                  dioOutputId          = 0u;
        uint32_t                  dioOutputType        = hdcp_hw::TaDtmDioOutputType::Direct;
        uint32_t                  linkHdcpCap          = 1u;
        rdna4hdcp::DisplayBinding binding {};
        rdna4hdcp::HdcpTimeouts   timeouts {};
        rdna4hdcp::HdcpSession    session {};
    };

    struct CallbackCtx {
        DisplayHdcpController *self = nullptr;
        uint32_t               head = 0u;
    };

    void lock() const;
    void unlock() const;
    void initDefaultsInPlace();
    friend DisplayHdcpController &sharedDisplayHdcpController();

    bool hasCustomOpsLocked() const;
    uint64_t nowMsLocked() const;
    void sleepMsUnlocked(uint32_t ms) const;

    // Transport dispatchers (must be called under fLock)
    bool hwDpcdReadLocked(uint32_t head, uint32_t addr, uint8_t *buf, uint32_t len);
    bool hwDpcdWriteLocked(uint32_t head, uint32_t addr, const uint8_t *buf, uint32_t len);
    bool hwI2cReadLocked(uint32_t head, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len);
    bool hwI2cWriteLocked(uint32_t head, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len);

    // PSP TA shmem & invocation helpers (must be called under fLock)
    bool ensureTaShmemLocked();
    void releaseTaShmemLocked();
    void zeroAllShmemLocked();
    bool pspTaReadyLocked() const;
    bool ensureTasLoadedLocked();
    void unloadTasLocked(bool invokeDestroyAll);
    bool invokeDtmCmdLocked(uint32_t cmdId);
    bool invokeHdcpCmdLocked(uint32_t cmdId);

    // State machine ops builders
    void buildOpsLocked(CallbackCtx &cbCtx,
                        rdna4hdcp::LinkTransportOps &outIo,
                        rdna4hdcp::PspTaCryptoOps &outPsp);
    void teardownHeadLocked(uint32_t head, rdna4hdcp::FailureReason reason, bool clearCaps);
    void scrubHeadSessionLocked(HeadSlot &slot);
    bool runAuthLoopLocked(uint32_t head, uint32_t maxSteps, bool fromWorker = false);
    bool buildCapabilityReportLocked(uint32_t head, rdna4hdcp::HdcpCapabilityReport &out) const;
    void applyHeadBindingLocked(HeadSlot &slot, const hdcp_hw::HdcpHeadBinding &binding);
    bool registerDtmTopologyLocked(uint32_t head, bool enable);

    // Per-head asynchronous authentication worker and periodic link-integrity timer.
    // Workers never sleep while holding fLock: runAuthLoopLocked drops it across waits.
    bool authWorkerGateOpen() const;
    void scheduleAuthWorkerLocked(uint32_t head);
    void scheduleLinkPollLocked();
    bool anyHeadAuthenticatedLocked() const;
    void stopAuthWorkersOutsideLock(bool freeCalls, bool drain);
#ifdef KERNEL
    static void authWorkerTrampoline(thread_call_param_t p0, thread_call_param_t p1);
    static void linkPollTrampoline(thread_call_param_t p0, thread_call_param_t p1);
#endif

    // Static trampolines for rdna4hdcp::LinkTransportOps & PspTaCryptoOps
    static bool cbDpcdRead(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len);
    static bool cbDpcdWrite(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len);
    static bool cbI2cRead(void *ctx, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len);
    static bool cbI2cWrite(void *ctx, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len);

    static bool cbTaReady(void *ctx);
    static bool cbDtmUpdateTopology(void *ctx, const rdna4hdcp::DisplayBinding &binding, bool enable);
    static bool cbHdcp2CreateSession(void *ctx, uint32_t displayId, uint32_t *outHandle);
    static bool cbHdcp2DestroySession(void *ctx, uint32_t handle);
    static bool cbHdcp2PrepareAkeInit(void *ctx, uint32_t handle,
                                      uint8_t outRtx[rdna4hdcp::kHdcp2RtxBytes],
                                      uint8_t outTxCaps[rdna4hdcp::kHdcp2TxCapsBytes]);
    static bool cbHdcp2ValidateCertAndKm(void *ctx, uint32_t handle,
                                         const uint8_t certRx[rdna4hdcp::kHdcp2CertRxBytes],
                                         const uint8_t rrx[rdna4hdcp::kHdcp2RrxBytes],
                                         const uint8_t rxCaps[rdna4hdcp::kHdcp2RxCapsBytes],
                                         bool *outUseStoredKm,
                                         uint8_t outEkpubKm[rdna4hdcp::kHdcp2EkpubKmBytes],
                                         uint8_t outEkhKm[rdna4hdcp::kHdcp2EkhKmBytes],
                                         uint8_t outM[rdna4hdcp::kHdcp2MBytes]);
    static bool cbHdcp2ValidateHPrime(void *ctx, uint32_t handle,
                                      const uint8_t hPrime[rdna4hdcp::kHdcp2HPrimeBytes]);
    static bool cbHdcp2StorePairingInfo(void *ctx, uint32_t handle,
                                        const uint8_t ekhKm[rdna4hdcp::kHdcp2EkhKmBytes]);
    static bool cbHdcp2PrepareLcInit(void *ctx, uint32_t handle,
                                     uint8_t outRn[rdna4hdcp::kHdcp2RnBytes]);
    static bool cbHdcp2ValidateLPrime(void *ctx, uint32_t handle,
                                      const uint8_t lPrime[rdna4hdcp::kHdcp2LPrimeBytes]);
    static bool cbHdcp2PrepareSke(void *ctx, uint32_t handle,
                                  uint8_t outEdkeyKs[rdna4hdcp::kHdcp2EdkeyKsBytes],
                                  uint8_t outRiv[rdna4hdcp::kHdcp2RivBytes]);
    static bool cbHdcp2ValidateRxIdList(void *ctx, uint32_t handle,
                                        const uint8_t rxInfo[rdna4hdcp::kHdcp2RxInfoBytes],
                                        const uint8_t seqNumV[rdna4hdcp::kHdcp2SeqNumBytes],
                                        const uint8_t vPrime[rdna4hdcp::kHdcp2VPrimeBytes],
                                        const uint8_t *rxIdList, uint32_t rxIdCount,
                                        uint8_t outVAck[rdna4hdcp::kHdcp2VAckBytes]);
    static bool cbHdcp2PrepareStreamManage(void *ctx, uint32_t handle, uint8_t contentType,
                                           uint8_t outSeqNumM[rdna4hdcp::kHdcp2SeqNumBytes],
                                           uint8_t outK[2],
                                           uint8_t outStreamIdType[2]);
    static bool cbHdcp2ValidateMPrime(void *ctx, uint32_t handle,
                                      const uint8_t mPrime[rdna4hdcp::kHdcp2MPrimeBytes]);
    static bool cbHdcp2SetEncryption(void *ctx, uint32_t handle, bool enable);

    static bool cbHdcp1CreateSession(void *ctx, uint32_t displayId, uint32_t *outHandle,
                                     uint8_t outAn[rdna4hdcp::kHdcp14AnBytes],
                                     uint8_t outAksv[rdna4hdcp::kHdcp14KsvBytes]);
    static bool cbHdcp1DestroySession(void *ctx, uint32_t handle);
    static bool cbHdcp1FirstPartAuth(void *ctx, uint32_t handle,
                                     const uint8_t bksv[rdna4hdcp::kHdcp14KsvBytes],
                                     uint8_t bcaps, uint16_t r0Prime);
    static bool cbHdcp1SecondPartAuth(void *ctx, uint32_t handle, uint16_t binfoOrBstatus,
                                      const uint8_t *ksvList, uint32_t ksvCount,
                                      const uint8_t vPrime[rdna4hdcp::kHdcp14VPrimeBytes]);
    static bool cbHdcp1SetEncryption(void *ctx, uint32_t handle, bool enable);
    static bool cbHdcp1VerifyRiPrime(void *ctx, uint32_t handle, uint16_t riPrime);

    GarnetDriver *fDriver            = nullptr;
    HdcpHwOps     fOps {};
    bool          fBootPolicyEnabled = true; // Default-ON; garnet-hdcp=0 disables
    bool          fSuspended         = false;
    bool          fShuttingDown      = false;
    bool          fDtmTaLoaded       = false;
    bool          fHdcpTaLoaded      = false;
    bool          fShmemAllocated    = false;
    uint32_t      fTaInitFailCount   = 0u;
    static constexpr uint32_t kMaxTaInitFailures = 3u;

    uint64_t      fDtmShmemMc        = 0ull;
    uint64_t      fDtmShmemVramOff   = 0ull;
    uint64_t      fHdcpShmemMc       = 0ull;
    uint64_t      fHdcpShmemVramOff  = 0ull;
#ifdef KERNEL
    amdgpu::VRAMAllocation fDtmVramAlloc {};
    amdgpu::VRAMAllocation fHdcpVramAlloc {};
    mutable IOLock        *fLock     = nullptr;
#endif

    HeadSlot                   fHeads[hdcp_hw::kMaxHeads] {};
    hdcp_hw::TaDtmSharedMemory fDtmScratch {};
    hdcp_hw::TaHdcpSharedMemory fHdcpScratch {};

#ifdef KERNEL
    thread_call_t              fAuthCall[hdcp_hw::kMaxHeads] {};
    thread_call_t              fLinkPollCall = nullptr;
#endif
    volatile uint32_t          fAuthPending[hdcp_hw::kMaxHeads] {};
    volatile uint32_t          fAuthInFlight[hdcp_hw::kMaxHeads] {};
    volatile uint32_t          fAuthWorkerActive[hdcp_hw::kMaxHeads] {};
    volatile uint32_t          fLinkPollArmed = 0u;
    volatile uint32_t          fLinkPollActive = 0u;
    volatile uint32_t          fAuthStopping = 0u;
};

// Shared process/kext-wide singleton (zero static destructors).
DisplayHdcpController &sharedDisplayHdcpController();

} // namespace dcn
} // namespace garnet

#endif // GARNET_DCN41_HDCP_HW_HPP
