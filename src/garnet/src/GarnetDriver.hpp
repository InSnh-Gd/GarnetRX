// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriver.hpp: Core PCIe hardware owner service (decomposed across
// GarnetDriverCore, GarnetDriverBarRebar, GarnetDriverStages, GarnetDriverIrq,
// GarnetDriverPmS3, GarnetDriverDiag, and untouched GarnetDisplayGate).

#ifndef GarnetDriver_hpp
#define GarnetDriver_hpp

#include <stdint.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread_call.h>

#include "GarnetDriverInternal.hpp"
#include "GarnetMetalOps.h"
#include "garnet_vfs_guard_pure.h"
#include "ipdiscovery.hpp"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_ip_dispatch.hpp"
#include "amd/garnet_instance_table.h"
#include "amd/garnet_pcie_atomic_pure.h"
#include "amd/garnet_s3_driver_pure.h"
#include "amd/garnet_s3_lifecycle.hpp"
#include "amd/garnet_s3_pm_pure.h"
#include "amd/native_disp.h"
#include "amd/rdna4_log.h"
#include "amd/rebar_pure.h"
#include "dcn/dcn41_atom_pure.h"
#include "dcn/display_state_pure.h"

struct rdna4_display_txn {
    uint64_t token { 0u };
    bool     ok    { false };
    explicit rdna4_display_txn(uint32_t kind, uint64_t fbEntryID = 0) {
        if (rdna4displaytxn::covers(kind, fbEntryID)) ok = true;
        else ok = rdna4displaytxn::begin(kind, fbEntryID, &token);
    }
    void release() {
        if (ok && token != 0u) rdna4displaytxn::end(token);
        ok = false;
        token = 0u;
    }
    ~rdna4_display_txn() { release(); }
    rdna4_display_txn(const rdna4_display_txn &) = delete;
    rdna4_display_txn &operator=(const rdna4_display_txn &) = delete;
};

struct rdna4_display_fast_txn {
    uint64_t token { 0u };
    bool     ok    { false };
    explicit rdna4_display_fast_txn(bool ackPriority, uint64_t fbEntryID = 0) {
        if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, fbEntryID)) ok = true;
        else ok = rdna4displaytxn::begin_fast(ackPriority, &token, fbEntryID);
    }
    void release() {
        if (ok && token != 0u) rdna4displaytxn::end(token);
        ok = false;
        token = 0u;
    }
    ~rdna4_display_fast_txn() { release(); }
    rdna4_display_fast_txn(const rdna4_display_fast_txn &) = delete;
    rdna4_display_fast_txn &operator=(const rdna4_display_fast_txn &) = delete;
};

IOService *garnet_driver_service_retained(void);

class GarnetDriver : public IOService {
    OSDeclareDefaultStructors(GarnetDriver)

public:
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool       start(IOService *provider) APPLE_KEXT_OVERRIDE;
    bool       willTerminate(IOService *provider, IOOptionBits options) APPLE_KEXT_OVERRIDE;
    void       stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void       free(void) APPLE_KEXT_OVERRIDE;

    IOReturn   newUserClient(task_t owningTask, void *securityID, UInt32 type,
                             OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    IOReturn   callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                    void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;

    // Power management (GarnetDriverPmS3.cpp)
    IOReturn   setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
    IOReturn   powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber,
                                      IOService *whatDevice) APPLE_KEXT_OVERRIDE;
    void       systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;

    // Core hardware/context accessors
    amdgpu::DeviceContext  *deviceContext() { return &devCtx; }
    const amdgpu::DeviceContext *deviceContext() const { return &devCtx; }
    amdgpu::BringupContext *bringupContext() { return &bringup; }
    const amdgpu::BringupContext *bringupContext() const { return &bringup; }
    bool isDriverStopping() const { return isStopping; }
    IOPCIDevice            *pci() const { return pciDevice; }
    const amdgpu::AsicInfo *asic() const { return asicInfo; }
    uint32_t                gpuInstanceIndex() const { return gpuIndex; }
    uint64_t                pciRegistryId() const { return pciRegistryEntryId; }
    const IpDiscovery      &ipDisc() const { return disc; }
    bool                    interruptsArmed() const { return __atomic_load_n(&irqArmed, __ATOMIC_ACQUIRE) != 0u; }
    bool                    hasConsoleFramebuffer() const {
        return bootConsoleOwned && bootFbPhys != 0ull && bootFbWidth != 0u && bootFbHeight != 0u;
    }
    bool                    hasDisplayCandidate() const {
        return hasConsoleFramebuffer() ||
               (__atomic_load_n(&displayCandidateLatched, __ATOMIC_ACQUIRE) != 0u);
    }
    void                    noteDisplayCandidate(bool available) {
        __atomic_store_n(&displayCandidateLatched, available ? 1u : 0u, __ATOMIC_RELEASE);
    }

    bool consoleGeometry(uint64_t *off, uint64_t *len, uint32_t *w, uint32_t *h, uint32_t *row) const;
    bool updateConsoleGeometry(uint32_t w, uint32_t h, uint32_t rowBytes);
    bool validatedVfctRom(const uint8_t **outData, uint32_t *outSize) const;
    bool validatedAtomBoard(rdna4atom::Board *out) const;

    // Lockless-safe rate-limited THM telemetry (ABI 5)
    IOReturn readThermalTelemetry(int32_t *tempC, uint32_t *fanRpm, uint32_t *validMask);
    void     quiesceThermalTelemetry();

    // Display peer lease gate (implemented in untouched GarnetDisplayGate.cpp)
    bool     buildDisplayPeerSnapshot(uint32_t state, rdna4peer::Snapshot &out, uint32_t &reason) const;
    void     publishDisplayDiagnostics(const rdna4peer::Snapshot &s, const rdna4peer::GateState &g,
                                       const rdna4peer::PrimaryView &p, bool primaryService,
                                       const char *status);
    void     publishDisplayPeer(uint32_t state);
    bool     displayPeerCallerOnGpu(IOService *caller, uint64_t framebufferEntryID) const;
    bool     displayPeerCallerUnderGpu(IOService *caller) const;
    bool     displayGateBegin(uint32_t kind, uint64_t expectedFbEntryID,
                              uint64_t *token, bool ackPriority = false);
    void     displayGateEnd(uint64_t token);
    bool     displayGateHeld() const;
    bool     displayGateHeldFor(uint64_t expectedFbEntryID) const;
    bool     displayGateHeldCovers(uint32_t kind, uint64_t expectedFbEntryID) const;
    void     displayGateExclusiveWait(bool enter);
    bool     displayPeerActive() const;
    bool     waitForDisplayLeasesAndReleasePrimary();
    uint32_t registerPrimaryFramebuffer(IOService *fb, const rdna4peer::PrimaryView &candidate,
                                        rdna4peer::Snapshot *outSnapshot = nullptr,
                                        rdna4peer::PrimaryView *outStored = nullptr);
    uint32_t unregisterPrimaryFramebuffer(IOService *fb, uint64_t expectedGeneration = 0);
    bool     queryPrimaryFramebuffer(rdna4peer::Snapshot *outSnapshot,
                                     rdna4peer::PrimaryView *outPrimary,
                                     IOService **outRetainedFb = nullptr) const;
    bool     snapshotDisplayState(rdna4peer::Snapshot *outSnapshot) const;

    // Diagnostic user-client & PM coordination
    IOReturn accelExperiment(uint32_t action, uint64_t arg, uint64_t *out, uint32_t outCap);
    void     notePrimaryDisplayActive(bool active);
    bool     s3OptInEnabled() const { return s3OptIn; }
    bool     s3SuspendedOrQuarantined() const;
    IOReturn ensureAwakeForDisplay();
    void     quiesceForEarlyShutdown();
    bool     mmioAccessibleForShutdown() const;
    bool     registerFramebufferPowerChild(IOService *fb);
    void     publishInterruptCounters();
    void     publishGfxOffProperties();

    // BAR5 MMIO helpers (GarnetDriverBarRebar.cpp)
    uint32_t mmioRead32(uint32_t regDw) const;
    void     mmioWrite32(uint32_t regDw, uint32_t val) const;
    bool     vramReadMM(uint64_t vramOffset, uint32_t *dst, uint32_t dwords);
    bool     vramWriteMM(uint64_t vramOffset, const uint32_t *src, uint32_t dwords);
    bool     vramWrite(uint64_t vramOffset, const void *src, size_t len);
    bool     consoleWrite(uint64_t consoleOff, const void *src, size_t len);
    bool     bar0WriteCombined() const { return bar0WC; }
    bool     hasVerifiedBar0() const { return bar0Verified && vramMapBase != nullptr && bar0Limit != 0ull; }
    volatile uint8_t *bar0Base() const { return vramMapBase; }

    // Interrupt & S3 callbacks
    static void     handleInterruptTrampoline(OSObject *target, IOInterruptEventSource *src, int count);
    static IOReturn s3SleepInterestTrampoline(void *target, void *refCon, UInt32 messageType,
                                              IOService *provider, void *messageArgument, vm_size_t argSize);
    static bool     coldPspReinitTrampoline(void *ctx);
    static bool     iobsdMatchingTrampoline(void *target, void *refCon, IOService *newService,
                                            IONotifier *notifier);
    static void     iobsdDeferredCallTrampoline(thread_call_param_t p0, thread_call_param_t p1);

    // Public/shared state read by GarnetDisplayGate.cpp and sibling TUs
    IOPCIDevice        *pciDevice   { nullptr };
    uint32_t            vramMB      { 0u };
    uint64_t            vramBase    { 0ull };
    uint64_t            bar0Phys    { 0ull };
    uint64_t            bar0Size    { 0ull };
    uint64_t            bar0Limit   { 0ull };
    uint64_t            bar2Phys    { 0ull };
    uint64_t            bar2Size    { 0ull };
    uint64_t            bar5Phys    { 0ull };
    uint64_t            bar5Size    { 0ull };
    uint32_t            rebarMask   { 0u };
    uint32_t            rebarCurMB  { 0u };
    bool                rebarFound  { false };
    bool                fullBarFallback { false };
    uint32_t            fullBarRefusal  { 0u };
    rdna4rebar::PlanIn  bar0Plan    {};

    bool                bootConsoleOwned { false };
    uint64_t            bootFbPhys     { 0ull };
    uint64_t            bootFbSize     { 0ull };
    uint32_t            bootFbWidth    { 0u };
    uint32_t            bootFbHeight   { 0u };
    uint32_t            bootFbRowBytes { 0u };
    uint32_t            bootFbDepth    { 0u };
    volatile uint32_t   bootFbSeq      { 0u };

    // Display peer state (accessed directly by untouched GarnetDisplayGate.cpp)
    rdna4peer::Grant       displayGrant                 {};
    IOLock                *displayPeerLock              { nullptr };
    rdna4peer::GateState   displayPeerGate              {};
    rdna4peer::Snapshot    displayPeerSnapshot          {};
    rdna4peer::PrimaryView displayPrimary               {};
    IOService             *displayPrimaryService        { nullptr };
    uint64_t               displayPeerRefusedX[6]       {};
    uint64_t               displayPeerRefusedS          { 0ull };
    uint64_t               displayPeerRefusedUpgrade    { 0ull };
    uint64_t               displayPeerSDeferredByWriter { 0ull };
    uint64_t               displayPeerHealCount         { 0ull };
    uint32_t               displayPeerLastRefusalReason { 0u };
    uint64_t               displayPeerRefusals          { 0ull };
    uint64_t               displayPeerWindowStartNs     { 0ull };
    uint64_t               displayPeerWindowRefusals    { 0ull };
    uint64_t               displayPeerWindowX           { 0ull };
    uint64_t               displayPeerWindowS           { 0ull };
    uint64_t               displayPeerWindowUpgrade     { 0ull };
    uint64_t               displayPeerWindowHeal        { 0ull };

private:
    // BAR / ReBAR / PAT / PCIe / VFCT helpers (GarnetDriverBarRebar.cpp)
    bool mapBars();
    void unmapBars();
    void locateBootFramebuffer();
    bool verifyBar0VsMmWindow();
    void latchHostRamTopAndPciBars();
    void configurePatWcIfRequested();
    void enablePcieAtomicReq();
    void restorePcieAtomicReq();
    void loadVfctAndAtomBoard();

    // Bring-up stages & PSP (GarnetDriverStages.cpp)
    bool loadIpDiscovery();
    bool stagePSP();
    bool assembleDeviceContext();
    void runStages();
    bool coldReinitAfterS3(bool abortedS3);

    // Interrupt setup/teardown/drain (GarnetDriverIrq.cpp)
    bool setupInterrupts();
    void teardownInterrupts();
    void handleInterrupt(IOInterruptEventSource *src, int count);

    // PM / S3 / RunPM (GarnetDriverPmS3.cpp)
    void     initPowerManagement();
    void     teardownPowerManagement();
    IOReturn handleSystemSleepMessage(UInt32 messageType);
    IOReturn performS3Suspend();
    IOReturn performS3Resume();

    // SMC bridge lifecycle (GarnetDriverCore.cpp)
    void     smcOpsActivate();
    void     smcOpsQuiesceAndDrain();

    // BootKC deterministic IOBSD deferred-VFS notification (GarnetDriverCore.cpp)
    void     setupIobsdNotifier();
    void     teardownIobsdNotifier();
    void     scheduleIobsdDeferredCall(uint32_t delayMs);
    void     handleIobsdDeferredVfs();

    // PCI mappings
    IOMemoryMap        *bar5Map       { nullptr };
    IOMemoryMap        *bar2Map       { nullptr };
    IOMemoryMap        *bar0Map       { nullptr };
    volatile uint32_t  *mmioBase      { nullptr };
    volatile uint32_t  *doorbellBase  { nullptr };
    volatile uint8_t   *vramMapBase   { nullptr };
    bool                bar0WC        { false };
    bool                bar0Verified  { false };
    bool                firmwareReady { false };
    bool                pspSosAlive   { false };

    // Hardware & bringup contexts
    uint8_t                  *discBuf     { nullptr };
    size_t                    discBufSize { 0u };
    IpDiscovery               disc        {};
    amdgpu::DeviceContext     devCtx      {};
    amdgpu::BringupContext    bringup     {};
    const amdgpu::AsicInfo   *asicInfo { nullptr };
    uint32_t                  gpuIndex { garnet_inst::kInvalidGpuIndex };
    uint32_t                  smcSlotIndex { garnet_inst::kInvalidGpuIndex };
    garnet::v030::InstanceHandle engineHandle {};
    uint32_t                  pciBdf { 0u };
    uint64_t                  pciRegistryEntryId { 0ull };
    uint16_t                  pciVendor { 0u };
    uint16_t                  pciDeviceId { 0u };
    uint8_t                   pciRevId { 0u };

    // PCIe AtomicOp saved state
    uint8_t  pcieCapOff       { 0u };
    uint16_t savedDevCtl2     { 0u };
    bool     atomicReqEnabled { false };

    // Validated VFCT VBIOS copy & AtomBIOS board parameters
    uint8_t         *vfctCopy   { nullptr };
    size_t           vfctSize   { 0u };
    bool             atomBoardOk { false };
    rdna4atom::Board atomBoard  {};

    // MSI IRQ workloop & counters
    IOWorkLoop             *irqWorkLoop    { nullptr };
    IOInterruptEventSource *irqSource      { nullptr };
    uint32_t                irqArmed       { 0u };
    uint64_t                irqTotal       { 0ull };
    uint64_t                irqCpEop       { 0ull };
    uint64_t                irqVmFaults    { 0ull };
    uint64_t                irqCpErrors    { 0ull };
    uint64_t                irqDce         { 0ull };
    uint64_t                irqVcn         { 0ull };
    uint64_t                irqSdma        { 0ull };
    uint64_t                irqOther       { 0ull };
    uint32_t                irqFaultLogs   { 0u };
    uint64_t                irqPublishLastNs { 0ull };
    // Latest UTCL2/VM fault tuple (src 0), captured in ISR and published as
    // IORegistry properties so faults remain attributable even if dmesg logs
    // are absent. Protected by a single-writer seqlock (odd = write in flight).
    uint64_t                irqLastFaultSeq    { 0ull };
    uint32_t                irqLastFaultClient { 0u };
    uint32_t                irqLastFaultVmid   { 0u };
    uint32_t                irqLastFaultRing   { 0u };
    uint64_t                irqLastFaultData0  { 0ull };
    uint64_t                irqLastFaultData1  { 0ull };
    uint64_t                irqLastFaultCount  { 0ull };

    // Lockless cached thermal telemetry (ABI 5, >= 2 s rate limit)
    uint32_t telemThmBaseDw   { 0u };
    uint32_t telemReady       { 0u };
    uint32_t telemRefreshing  { 0u };
    uint64_t telemLastNs      { 0ull };
    int32_t  telemTempC       { 0 };
    uint32_t telemFanRpm      { 0u };
    uint32_t telemValidMask   { 0u };

    // S3 & Runtime PM state
    bool                         pmInited     { false };
    bool                         s3OptIn      { false };
    bool                         runpmOptIn   { false };
    unsigned long                curPowerState { 1ul };
    IOLock                      *pmLock       { nullptr };
    IONotifier                  *sleepNotifier { nullptr };
    garnet_s3::S3StateMachine    s3Machine    {};
    amdgpu::BringupStage         s3SavedStage { amdgpu::BringupStage::None };
    garnets3::PciConfigSnapshot  s3PciSnap    {};
    amdgpu::RuntimePmController  runPm        {};
    bool                         primaryActive { true };
    uint32_t                     displayCandidateLatched { 0u };
    bool                         isStopping   { false };
    volatile uint32_t            earlyShutdownDone       { 0u };
    volatile uint32_t            s5Quiesced              { 0u };
    bool                         s5PreExistingPowerFault { false };

    // BootKC deterministic IOBSD deferred-VFS notification state
    IONotifier                      *iobsdNotifier     { nullptr };
    thread_call_t                    iobsdDeferredCall { nullptr };
    volatile uint32_t                iobsdCallPending  { 0u };
    garnet_vfs::DeferredVfsState     iobsdVfsGate      {};
};

#endif /* GarnetDriver_hpp */
