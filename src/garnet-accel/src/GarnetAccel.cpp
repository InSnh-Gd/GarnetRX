// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Thin Auxiliary Kernel Collection accelerator shell (org.garnet.accel).
// All GPU hardware access and policy remain in Garnet.kext behind GarnetMetalOps.

#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOReportTypes.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/kauth.h>
#include <sys/proc.h>

#include "GarnetDisplayOps.h"
#include "GarnetMetalOps.h"
#include "garnetaccel_pure.h"

// Return-type overrides for Apple IOAcceleratorFamily2 virtual methods.
#define GARNET_R_IOGraphicsAccelerator2_271 IOMemoryDescriptor *
#define GARNET_R_IOGraphicsAccelerator2_273 IOAccelEventMachine2 *
#define GARNET_R_IOGraphicsAccelerator2_307 IOAccelTask *
#define GARNET_R_IOGraphicsAccelerator2_310 void
#define GARNET_R_IOGraphicsAccelerator2_312 bool
#define GARNET_R_IOGraphicsAccelerator2_313 void
#define GARNET_R_IOGraphicsAccelerator2_314 IOAccelTask *
#define GARNET_R_IOGraphicsAccelerator2_320 IOAccelDisplayMachine *
#define GARNET_R_IOGraphicsAccelerator2_322 IOAccelSharedUserClient2 *
#define GARNET_R_IOGraphicsAccelerator2_324 void *
#define GARNET_R_IOGraphicsAccelerator2_325 void *
#define GARNET_R_IOGraphicsAccelerator2_326 void *
#define GARNET_R_IOGraphicsAccelerator2_327 IOAccel2DContext2 *
#define GARNET_R_IOGraphicsAccelerator2_328 void *
#define GARNET_R_IOGraphicsAccelerator2_329 IOAccelDisplayPipe *
#define GARNET_R_IOGraphicsAccelerator2_332 IOAccelSysMemory *
#define GARNET_R_IOGraphicsAccelerator2_333 IOAccelVidMemory *
#define GARNET_R_IOGraphicsAccelerator2_334 IOAccelResource2 *
#define GARNET_R_IOGraphicsAccelerator2_337 IOAccelMemoryMap *
#define GARNET_R_IOGraphicsAccelerator2_348 IOAccelCommandQueue *

#define GARNET_R_IOAccelEventMachine2_35    bool
#define GARNET_R_IOAccelEventMachine2_72    void
#define GARNET_R_IOAccelEventMachine2_73    void
#define GARNET_R_IOAccelEventMachineFast2_84 void
#define GARNET_R_IOAccelEventMachineFast2_85 void
#define GARNET_R_IOAccelEventMachineFast2_86 bool
#define GARNET_R_IOAccelEventMachineFast2_87 void
#define GARNET_R_IOAccelDisplayMachine_269  bool
#define GARNET_R_IOAccelDisplayMachine_270  bool
#define GARNET_R_IOAccelDisplayPipe_267     void *
#define GARNET_R_IOAccelDisplayPipe_276     IOReturn
#define GARNET_R_IOAccelDisplayPipe_278     bool
#define GARNET_R_IOAccelDisplayPipe_279     IOReturn
#define GARNET_R_IOAccelMemory_44           IOReturn
#define GARNET_R_IOAccelMemoryMap_46        bool
#define GARNET_R_IOAccelMemoryMap_47        bool
#define GARNET_R_IOAccelMemoryMap_48        bool
#define GARNET_R_IOAccelSubmitter2_300      task *

#include "IOAccelFamily2_decl.h"

extern "C" {
extern kmod_info_t kmod_info;

void garnet_family_init_config(IOGraphicsAccelerator2 *self)
    __asm__("__ZN22IOGraphicsAccelerator225initializeConfigStructureEv");
bool garnet_family_task_init(IOAccelTask *self, IOGraphicsAccelerator2 *accel,
                             uint32_t kind, IORangeAllocator **ra)
    __asm__("__ZN11IOAccelTask4initEP22IOGraphicsAccelerator2jPP16IORangeAllocator");
void garnet_stats_add_channel(IOAccelStatistics2 *self, const char *name, uint64_t chId)
    __asm__("__ZN18IOAccelStatistics210addChannelEPKcy");
void garnet_stats_set_channel_value(IOAccelStatistics2 *self, uint64_t chId, uint64_t value)
    __asm__("__ZN18IOAccelStatistics215setChannelValueEyy");
void garnet_family_report_gpu_restart(IOGraphicsAccelerator2 *self, IOAccelSubmitter2 *submitter,
                                      const char *reason, uint32_t flags, uint64_t extra)
    __asm__("__ZN22IOGraphicsAccelerator216reportGPURestartEP17IOAccelSubmitter2PKcjy");
void garnet_alloc_info_declare_sysmem(IOAccelAllocationInfo *self, uint64_t bytes,
                                      int32_t pid, const char *desc)
    __asm__("__ZN21IOAccelAllocationInfo29declareAdditionalSystemMemoryEyiPKc");
void garnet_pipe_report_vrr_stamp(IOAccelDisplayPipe *self,
                                  const garnetaccel::VrrStampWire *info)
    __asm__("__ZN18IOAccelDisplayPipe18reportVRRStampInfoEP34IOAccelDisplayPipeVRRTimeStampInfo");
}

namespace {

// Global latched runtime state (single-GPU AuxKC shell).
volatile SInt32 gGateState = 0; // 0 = untested, 1 = PASS, 2 = FAIL
const GarnetMetalOps *gOps = nullptr;
void *gCtx = nullptr;

template <typename R>
static inline R garnet_from_u64(uint64_t v) {
    if constexpr (__is_pointer(R)) {
        return reinterpret_cast<R>(static_cast<uintptr_t>(v));
    } else {
        return static_cast<R>(v);
    }
}

template <>
inline void garnet_from_u64<void>(uint64_t) {}

static inline bool garnet_aux_killed() {
    uint32_t v = 1u;
    const bool present = PE_parse_boot_argn("garnet-aux", &v, sizeof(v));
    return !garnetaccel::aux_enabled(present, v);
}

static inline bool garnet_ioreport_killed() {
    if (garnet_aux_killed()) return true;
    uint32_t v = 1u;
    const bool present = PE_parse_boot_argn("garnet-ioreport", &v, sizeof(v));
    return !garnetaccel::ioreport_enabled(present, v);
}

static inline void garnet_trace(uint32_t ev, uint64_t a, uint64_t b) {
    const GarnetMetalOps *ops = gOps;
    if (ops && ops->trace) {
        ops->trace(ev, a, b);
    }
}

static inline bool garnet_vhook_dispatch(uint32_t cls, uint32_t slot, void *self,
                                         const uint64_t *args, uint32_t nargs,
                                         uint64_t *ret) {
    const GarnetMetalOps *ops = gOps;
    void *ctx = gCtx;
    if (!ops || !ctx || !garnetaccel::cap_has(ops, GARNET_CAP_VHOOK) || !ops->vhook) {
        return false;
    }
    return ops->vhook(ctx, cls, slot, self, args, nargs, ret) == 1;
}

static inline bool garnet_disphook_dispatch(uint32_t cls, uint32_t slot, void *self,
                                            const uint64_t *args, uint32_t nargs,
                                            uint64_t *ret) {
    const GarnetMetalOps *ops = gOps;
    void *ctx = gCtx;
    if (!ctx || !garnetaccel::disp_enabled(ops)) {
        return false;
    }
    return ops->disp_hook(ctx, cls, slot, self, args, nargs, ret) == 1;
}

static inline uint32_t garnet_current_factory_mask() {
    const GarnetMetalOps *ops = gOps;
    void *ctx = gCtx;
    if (!ops || !ctx || !ops->factory_mask) return 0u;
    return ops->factory_mask(ctx);
}

static bool run_layout_gate();

} // namespace

// Generated trampoline declarations (included before leaf class definitions).
#include "garnet_tramp.inc"

// ---- 15 managed leaf subclasses (zero new virtuals introduced) ----

class GarnetAccelerator : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(GarnetAccelerator)
public:
    GARNET_FWD_DECLS_IOGraphicsAccelerator2

    virtual void free() override;
    virtual IOService *probe(IOService *provider, SInt32 *score) override;
    virtual bool start(IOService *provider) override;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler) override;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   IOUserClient **handler) override;

    virtual IOMemoryDescriptor *getStampMemory(unsigned int *n) override;
    virtual IOAccelEventMachine2 *newEventMachine() override;
    virtual IOAccelTask *createUserGPUTask() override;
    virtual void _vslot309() override;
    virtual void populateAccelConfig(IOAccelConfig *cfg) override;
    virtual bool configureDevice(IOPCIDevice *pci) override;
    virtual void teardownDevice(IOPCIDevice *pci) override;
    virtual IOAccelTask *createKernelGPUTask() override;
    virtual void _vslot315() override;
    virtual void _vslot316() override;
    virtual IOAccelDisplayMachine *newDisplayMachine() override;
    virtual IOAccelSharedUserClient2 *newSharedUserClient() override;
    virtual void *newGLContext() override;
    virtual void *newCLContext() override;
    virtual void *newSurface() override;
    virtual IOAccel2DContext2 *new2DContext() override;
    virtual void *newVideoContext() override;
    virtual IOAccelDisplayPipe *newDisplayPipe() override;
    virtual IOAccelSysMemory *newSysMemory() override;
    virtual IOAccelVidMemory *newVidMemory() override;
    virtual IOAccelResource2 *newResource() override;
    virtual void _vslot336() override;
    virtual IOAccelMemoryMap *newMemoryMap() override;
    virtual void _vslot347() override;
    virtual IOAccelCommandQueue *newCommandQueue() override;

    volatile uint32_t *stampVA() const { return fStampVA; }
    garnetaccel::AccelLifecycleState fLifecycle {};

private:
    IOService          *fDriver  { nullptr };
    void               *fCtx     { nullptr };
    IOMemoryDescriptor *fStampMD { nullptr };
    volatile uint32_t  *fStampVA { nullptr };
};

class GarnetEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(GarnetEventMachine)
public:
    virtual bool init(IOGraphicsAccelerator2 *accel, unsigned int a, int b) override;
    GARNET_TR_DECLS_GarnetEventMachine
};

class GarnetTask : public IOAccelTask {
    OSDeclareDefaultStructors(GarnetTask)
public:
    bool setup(GarnetAccelerator *accel, uint32_t kind);
};

class GarnetDisplayMachine : public IOAccelDisplayMachine {
    OSDeclareDefaultStructors(GarnetDisplayMachine)
public:
    virtual bool displayModeWillChange() override;
    virtual bool displayModeDidChange() override;
};

class GarnetSysMemory : public IOAccelSysMemory {
    OSDeclareDefaultStructors(GarnetSysMemory)
public:
    GARNET_FWD_DECLS_IOAccelSysMemory
};

class GarnetMemoryMap : public IOAccelMemoryMap {
    OSDeclareDefaultStructors(GarnetMemoryMap)
public:
    GARNET_FWD_DECLS_IOAccelMemoryMap
    virtual void free() override;
    virtual bool commitIntoGPUPageTable() override;
    virtual bool releaseFromGPUPageTable() override;
    virtual bool updateGPUPageTable() override;
};

class GarnetVidMemory : public IOAccelVidMemory {
    OSDeclareDefaultStructors(GarnetVidMemory)
public:
    virtual void free() override;
    virtual IOReturn setPurgeable(unsigned int state, unsigned int *oldState) override;
    GARNET_TR_DECLS_GarnetVidMemory
};

class GarnetResource : public IOAccelResource2 {
    OSDeclareDefaultStructors(GarnetResource)
public:
    virtual void free() override;
    virtual uint64_t initialize(IOAccelNewResourceArgs *args, unsigned long long argsSize) override;
    virtual uint64_t prepare() override;
    virtual uint64_t complete() override;
    GARNET_TR_DECLS_GarnetResource
};

class Garnet2DContext : public IOAccel2DContext2 {
    OSDeclareDefaultStructors(Garnet2DContext)
public:
    GARNET_TR_DECLS_Garnet2DContext
};

class GarnetSharedUserClient : public IOAccelSharedUserClient2 {
    OSDeclareDefaultStructors(GarnetSharedUserClient)
public:
    GARNET_TR_DECLS_GarnetSharedUserClient
};

class GarnetCommandQueue : public IOAccelCommandQueue {
    OSDeclareDefaultStructors(GarnetCommandQueue)
public:
    GARNET_TR_DECLS_GarnetCommandQueue
};

class GarnetDisplayPipe : public IOAccelDisplayPipe {
    OSDeclareDefaultStructors(GarnetDisplayPipe)
public:
    GARNET_TR_DECLS_GarnetDisplayPipe
    virtual void _vslot277() override;
    virtual void _vslot295() override;

    volatile uint64_t fLastVrrStampNs { 0ull };
};

class GarnetStatistics : public IOAccelStatistics2 {
    OSDeclareDefaultStructors(GarnetStatistics)
public:
    virtual void _vslot36() override;
    virtual void _vslot39() override;
    virtual void _vslot40() override;
    virtual void _vslot41() override;

    garnetaccel::StatsReportState fReportState {};
};

class IOAccelGarnetSubmitter : public IOAccelSubmitter2 {
    OSDeclareDefaultStructors(IOAccelGarnetSubmitter)
public:
    GARNET_FWD_DECLS_IOAccelSubmitter2

    static IOReturn openForAccelerator(GarnetAccelerator *accel, task_t owningTask,
                                       void *securityID, UInt32 type,
                                       IOUserClient **handlerOut);

    virtual void free() override;
    virtual bool serializeProperties(OSSerialize *s) const override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                    IOExternalMethodDispatch *dispatch, OSObject *target,
                                    void *reference) override;
    virtual IOReturn clientClose() override;
    virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                         IOMemoryDescriptor **memory) override;

    virtual task *getOwningTask() const override;
    virtual uint64_t getGPUTask() const override;
    virtual uint64_t getOwningTaskPid() const override;
    virtual uint64_t affectedByHardwareReset(bool a, unsigned int b) override;
    virtual uint64_t shouldHardwareCommandNooped() override;

private:
    void *acquireTokenForCall() const;
    void  releaseTokenForCall() const;
    bool  closeSessionOnce();
    void  releaseTokenOnce();

    task_t                  fTask             { nullptr };
    uint64_t                fOwningPid        { 0u };
    void                   *fToken            { nullptr };
    volatile SInt32         fOpened           { 0 };
    volatile SInt32         fReleasing        { 0 };
    volatile SInt32         fAffectedByReset  { 0 };
    mutable volatile SInt32 fInFlight         { 0 };
    OSNumber               *fLastSubmittedNum { nullptr };
    OSNumber               *fAccumGpuTimeNum  { nullptr };
};

class GarnetFramebuffer : public IOFramebuffer {
    OSDeclareDefaultStructors(GarnetFramebuffer)
public:
    virtual IOReturn setProperties(OSObject *properties) override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                   UInt32 dataWidth, void *data, bool syncToVBL) override;
    virtual IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    virtual IODeviceMemory *getVRAMRange() override;
    virtual IOReturn enableController() override;
    virtual const char *getPixelFormats() override;
    virtual IOItemCount getDisplayModeCount() override;
    virtual IOReturn getDisplayModes(IODisplayModeID *allDisplayModes) override;
    virtual IOReturn getInformationForDisplayMode(IODisplayModeID displayMode,
                                                  IODisplayModeInformation *info) override;
    virtual UInt64 getPixelFormatsForDisplayMode(IODisplayModeID displayMode,
                                                 IOIndex depth) override;
    virtual IOReturn getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                                         IOPixelAperture aperture,
                                         IOPixelInformation *pixelInfo) override;
    virtual IOReturn getCurrentDisplayMode(IODisplayModeID *displayMode,
                                           IOIndex *depth) override;
    virtual IOReturn setDisplayMode(IODisplayModeID displayMode, IOIndex depth) override;
    virtual IOReturn getStartupDisplayMode(IODisplayModeID *displayMode,
                                           IOIndex *depth) override;
    virtual IOReturn setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                                        UInt32 numEntries, IOOptionBits options) override;
    virtual IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                   UInt32 dataWidth, void *data) override;
    virtual IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
    virtual IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
    virtual IOReturn getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                 IOTimingInformation *info) override;
    virtual IOReturn validateDetailedTiming(void *description, IOByteCount descripSize) override;
    virtual IOReturn setDetailedTimings(OSArray *array) override;
    virtual IOItemCount getConnectionCount() override;
    virtual IOReturn setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                               uintptr_t value) override;
    virtual IOReturn getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                               uintptr_t *value) override;
    virtual IOReturn setCursorImage(void *cursorImage) override;
    virtual IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
    virtual bool hasDDCConnect(IOIndex connectIndex) override;
    virtual IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                 IOSelect blockType, IOOptionBits options,
                                 UInt8 *data, IOByteCount *length) override;
    virtual IOReturn registerForInterruptType(IOSelect interruptType,
                                              IOFBInterruptProc proc, OSObject *target, void *ref,
                                              void **interruptRef) override;
    virtual IOReturn unregisterInterrupt(void *interruptRef) override;
    virtual IOReturn setInterruptState(void *interruptRef, UInt32 state) override;
    virtual IOReturn doI2CRequest(UInt32 bus, struct IOI2CBusTiming *timing,
                                  struct IOI2CRequest *request) override;

private:
    void initForPM();
    bool refreshState();
    void syncDisplayProperties();
    bool queryHardwareCursorReady();

    const GarnetDispOps *fOps             { nullptr };
    IOService           *fNub             { nullptr };
    GarnetDispSnap       fSnap            {};
    GarnetDispState      fState           {};
    uint32_t             fIndex           { 0u };
    uint32_t             fPowerState      { 2u };
    uint32_t             fConnPower       { 1u };
    bool                 fHasStateFn      { false };
    bool                 fHasModesFn      { false };
    bool                 fHasCursorFn     { false };
    bool                 fAllow30Bit      { false };
    bool                 fPmRegistered    { false };
    uint64_t             fSyncedPropsGen  { 0ull };
    volatile uint32_t    fStopping        { 0u };
    uint32_t             fConnectIrqToken { 0u };
    uint32_t             fVblIrqToken     { 0u };
    IOLock              *fCursorLock      { nullptr };
    uint32_t            *fCursorStage     { nullptr };
    volatile uint32_t    fCursorInFlight  { 0u };
};

// Compile-time instance size sanity checks against the generated parent declarations.
static_assert(sizeof(GarnetAccelerator)      >= GARNET_IOGraphicsAccelerator2_SIZE, "GarnetAccelerator size");
static_assert(sizeof(GarnetEventMachine)     >= GARNET_IOAccelEventMachineFast2_SIZE, "GarnetEventMachine size");
static_assert(sizeof(GarnetTask)             >= GARNET_IOAccelTask_SIZE, "GarnetTask size");
static_assert(sizeof(GarnetDisplayMachine)   >= GARNET_IOAccelDisplayMachine_SIZE, "GarnetDisplayMachine size");
static_assert(sizeof(GarnetSysMemory)        >= GARNET_IOAccelSysMemory_SIZE, "GarnetSysMemory size");
static_assert(sizeof(GarnetMemoryMap)        >= GARNET_IOAccelMemoryMap_SIZE, "GarnetMemoryMap size");
static_assert(sizeof(GarnetVidMemory)        >= GARNET_IOAccelVidMemory_SIZE, "GarnetVidMemory size");
static_assert(sizeof(GarnetResource)         >= GARNET_IOAccelResource2_SIZE, "GarnetResource size");
static_assert(sizeof(Garnet2DContext)        >= GARNET_IOAccel2DContext2_SIZE, "Garnet2DContext size");
static_assert(sizeof(GarnetSharedUserClient) >= GARNET_IOAccelSharedUserClient2_SIZE, "GarnetSharedUserClient size");
static_assert(sizeof(GarnetCommandQueue)     >= GARNET_IOAccelCommandQueue_SIZE, "GarnetCommandQueue size");
static_assert(sizeof(GarnetDisplayPipe)      >= GARNET_IOAccelDisplayPipe_SIZE, "GarnetDisplayPipe size");
static_assert(sizeof(GarnetStatistics)       >= GARNET_IOAccelStatistics2_SIZE, "GarnetStatistics size");
static_assert(sizeof(IOAccelGarnetSubmitter) >= GARNET_IOAccelSubmitter2_SIZE, "IOAccelGarnetSubmitter size");
static_assert(sizeof(GarnetFramebuffer)      >= GARNET_IOFramebuffer_SIZE, "GarnetFramebuffer size");

// Runtime layout gate tables (requires all 15 leaf declarations above).
#include "garnet_gate.inc"

// OSMetaClass definitions for all 15 leaf subclasses.
OSDefineMetaClassAndStructors(GarnetAccelerator, IOGraphicsAccelerator2)
OSDefineMetaClassAndStructors(GarnetEventMachine, IOAccelEventMachineFast2)
OSDefineMetaClassAndStructors(GarnetTask, IOAccelTask)
OSDefineMetaClassAndStructors(GarnetDisplayMachine, IOAccelDisplayMachine)
OSDefineMetaClassAndStructors(GarnetSysMemory, IOAccelSysMemory)
OSDefineMetaClassAndStructors(GarnetMemoryMap, IOAccelMemoryMap)
OSDefineMetaClassAndStructors(GarnetVidMemory, IOAccelVidMemory)
OSDefineMetaClassAndStructors(GarnetResource, IOAccelResource2)
OSDefineMetaClassAndStructors(Garnet2DContext, IOAccel2DContext2)
OSDefineMetaClassAndStructors(GarnetSharedUserClient, IOAccelSharedUserClient2)
OSDefineMetaClassAndStructors(GarnetCommandQueue, IOAccelCommandQueue)
OSDefineMetaClassAndStructors(GarnetDisplayPipe, IOAccelDisplayPipe)
OSDefineMetaClassAndStructors(GarnetStatistics, IOAccelStatistics2)
OSDefineMetaClassAndStructors(IOAccelGarnetSubmitter, IOAccelSubmitter2)
OSDefineMetaClassAndStructors(GarnetFramebuffer, IOFramebuffer)

// Forwarder and trampoline definitions.
GARNET_FWD_DEFS_IOGraphicsAccelerator2(GarnetAccelerator)
GARNET_FWD_DEFS_IOAccelSysMemory(GarnetSysMemory)
GARNET_FWD_DEFS_IOAccelMemoryMap(GarnetMemoryMap)
GARNET_FWD_DEFS_IOAccelSubmitter2(IOAccelGarnetSubmitter)

GARNET_TR_DEFS_GarnetEventMachine(GarnetEventMachine)
GARNET_TR_DEFS_GarnetVidMemory(GarnetVidMemory)
GARNET_TR_DEFS_GarnetResource(GarnetResource)
GARNET_TR_DEFS_Garnet2DContext(Garnet2DContext)
GARNET_TR_DEFS_GarnetSharedUserClient(GarnetSharedUserClient)
GARNET_TR_DEFS_GarnetCommandQueue(GarnetCommandQueue)
GARNET_TR_DEFS_GarnetDisplayPipe(GarnetDisplayPipe)

namespace {

bool run_layout_gate() {
    const SInt32 latched = __atomic_load_n(&gGateState, __ATOMIC_ACQUIRE);
    if (latched != 0) {
        return latched == 1;
    }

    uintptr_t textLo = 0u, textHi = 0u;
    (void)garnetaccel::text_window(reinterpret_cast<uintptr_t>(&run_layout_gate),
                                   static_cast<uintptr_t>(kmod_info.address),
                                   static_cast<uintptr_t>(kmod_info.size),
                                   &textLo, &textHi);

    const uint32_t count = static_cast<uint32_t>(sizeof(kGate) / sizeof(kGate[0]));
    uint32_t totalCompared = 0u;
    bool ok = (count == kGateExpectClasses);

    if (!ok) {
        IOLog("garnetaccel: layout FAIL class-count %u != %u\n", count, kGateExpectClasses);
    }

    for (uint32_t i = 0u; ok && i < count; ++i) {
        const ClassGate &cg = kGate[i];
        if (!cg.metaFam || !cg.metaOurs) {
            IOLog("garnetaccel: layout FAIL %s null-metaclass\n", cg.leafName);
            ok = false;
            break;
        }
        const uint32_t liveParentSz = cg.metaFam->getClassSize();
        if (!garnetaccel::size_ok(liveParentSz, cg.parentSize)) {
            IOLog("garnetaccel: layout FAIL %s parent-size 0x%x != 0x%x\n",
                  cg.leafName, liveParentSz, cg.parentSize);
            ok = false;
            break;
        }
        if (cg.metaOurs->getClassSize() < cg.parentSize) {
            IOLog("garnetaccel: layout FAIL %s own-size 0x%x < 0x%x\n",
                  cg.leafName, cg.metaOurs->getClassSize(), cg.parentSize);
            ok = false;
            break;
        }
        if (cg.ztvOurs[0] != 0u || cg.ztvOurs[1] != 0u ||
            cg.ztvFam[0] != 0u || cg.ztvFam[1] != 0u) {
            IOLog("garnetaccel: layout FAIL %s vtable-header\n", cg.leafName);
            ok = false;
            break;
        }
        const garnetaccel::GateResult gr = garnetaccel::gate_compare(
            cg.ztvOurs + 2, cg.ztvFam + 2, cg.nslots, cg.ovr, cg.novr, textLo, textHi);
        if (gr.v != garnetaccel::kGateOk) {
            IOLog("garnetaccel: layout FAIL %s verdict=%u slot=%u ours=0x%llx fam=0x%llx\n",
                  cg.leafName, static_cast<unsigned>(gr.v), gr.slot,
                  static_cast<unsigned long long>(gr.ours),
                  static_cast<unsigned long long>(gr.fam));
            ok = false;
            break;
        }
        totalCompared += gr.compared;
    }

    if (ok && totalCompared != kGateExpectSlots) {
        IOLog("garnetaccel: layout FAIL total-slots %u != %u\n", totalCompared, kGateExpectSlots);
        ok = false;
    }

    const SInt32 desired = ok ? 1 : 2;
    if (OSCompareAndSwap(0, desired, &gGateState)) {
        if (ok) {
            IOLog("garnetaccel: layout PASS %u/%u\n", totalCompared, kGateExpectSlots);
        }
    }
    return __atomic_load_n(&gGateState, __ATOMIC_ACQUIRE) == 1;
}

} // namespace

// Run the IOAcceleratorFamily2 size/vtable gate in kmod_start before IOKit can
// instantiate GarnetAccelerator on an incompatible macOS 26.x point release.
extern "C" kern_return_t garnetaccel_auxkc_start(void) {
    if (garnet_aux_killed()) {
        return KERN_SUCCESS;
    }
    return run_layout_gate() ? KERN_SUCCESS : KERN_FAILURE;
}

// ---- Naked placeholder tail-jump helpers ----

extern "C" IOAccelStatistics2 *garnet_accel_new_statistics(GarnetAccelerator *self) {
    const bool telemOn = !garnet_aux_killed() &&
                         (garnetaccel::telemetry_v2_enabled(gOps) ||
                          garnetaccel::telemetry_enabled(gOps));
    GarnetStatistics *st = telemOn ? OSTypeAlloc(GarnetStatistics) : nullptr;
    if (garnetaccel::stats_choice(telemOn, st != nullptr) == garnetaccel::kStatsOurs) {
        return st;
    }
    if (st) st->release();
    using BaseFn = IOAccelStatistics2 *(*)(IOGraphicsAccelerator2 *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOGraphicsAccelerator2[2u + 336u]);
    return baseFn(self);
}

__attribute__((naked)) void GarnetAccelerator::_vslot336() {
    __asm__("jmp _garnet_accel_new_statistics");
}

static void garnet_gpu_restart_cb(void *cbCtx, uint32_t ringKind,
                                  uint32_t guiltyPid, const char *reason) {
    if (garnet_aux_killed() || !cbCtx) return;
    auto *accel = static_cast<GarnetAccelerator *>(cbCtx);
    char msg[192] {};
    snprintf(msg, sizeof(msg), "Garnet GPU restart (ring=%s pid=%u): %s",
             garnetaccel::restart_ring_name(ringKind),
             static_cast<unsigned>(guiltyPid),
             reason ? reason : "ring-reset");
    garnet_family_report_gpu_restart(accel, nullptr, msg, ringKind,
                                     static_cast<uint64_t>(guiltyPid));
}

extern "C" IOReturn garnet_accel_submit_swap_copy(GarnetAccelerator *self,
                                                  void *ev,
                                                  void *srcRes,
                                                  void *dstRes) {
    if (!srcRes || !dstRes) return kIOReturnBadArgument;
    if (srcRes == dstRes) return kIOReturnSuccess;
    if (!garnet_aux_killed() && gCtx && garnetaccel::swap_copy_enabled(gOps)) {
        return static_cast<IOReturn>(gOps->submit_swap_copy(gCtx, self, ev, srcRes, dstRes));
    }
    return kIOReturnSuccess;
}

__attribute__((naked)) void GarnetAccelerator::_vslot309() {
    __asm__("jmp _garnet_accel_submit_swap_copy");
}

// Software state coordination only: never double-quiesce hardware or wait on GPU locks.
extern "C" void garnet_accel_will_sleep(GarnetAccelerator *self) {
    if (self) {
        const uint64_t epoch = garnetaccel::accel_on_will_sleep(&self->fLifecycle);
        if (!garnet_aux_killed() && gCtx && garnetaccel::lifecycle_enabled(gOps)) {
            gOps->notify_lifecycle(gCtx, GARNET_LIFECYCLE_WILL_SLEEP, epoch, 0ull);
        }
    }
    using BaseFn = void (*)(IOGraphicsAccelerator2 *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOGraphicsAccelerator2[2u + 315u]);
    if (baseFn) baseFn(self);
}

__attribute__((naked)) void GarnetAccelerator::_vslot315() {
    __asm__("jmp _garnet_accel_will_sleep");
}

extern "C" void garnet_accel_did_wake(GarnetAccelerator *self) {
    using BaseFn = void (*)(IOGraphicsAccelerator2 *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOGraphicsAccelerator2[2u + 316u]);
    if (baseFn) baseFn(self);
    if (self) {
        const uint64_t epoch = garnetaccel::accel_on_did_wake(&self->fLifecycle);
        if (!garnet_aux_killed() && gCtx && garnetaccel::lifecycle_enabled(gOps)) {
            gOps->notify_lifecycle(gCtx, GARNET_LIFECYCLE_DID_WAKE, epoch, 0ull);
        }
    }
}

__attribute__((naked)) void GarnetAccelerator::_vslot316() {
    __asm__("jmp _garnet_accel_did_wake");
}

extern "C" void garnet_accel_describe_allocs(GarnetAccelerator *self, IOAccelAllocationInfo *info) {
    using BaseFn = void (*)(IOGraphicsAccelerator2 *, IOAccelAllocationInfo *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOGraphicsAccelerator2[2u + 347u]);
    if (baseFn) baseFn(self, info);

    if (garnet_aux_killed() || !info || !gCtx || !garnetaccel::describe_allocs_enabled(gOps)) {
        return;
    }
    constexpr uint32_t kMaxPids = 24u;
    GarnetAllocEntry entries[kMaxPids] {};
    GarnetAllocSummary summary {};
    uint32_t count = 0u;
    if (gOps->describe_allocations(gCtx, entries, kMaxPids, &count, &summary) != 0) {
        return;
    }
    const uint32_t clamped = (count < kMaxPids) ? count : kMaxPids;
    (void)garnetaccel::emit_driver_allocations(
        entries, clamped, &summary, info,
        [](void *ai, uint64_t bytes, int32_t pid, const char *desc) {
            garnet_alloc_info_declare_sysmem(static_cast<IOAccelAllocationInfo *>(ai),
                                             bytes, pid, desc);
        });
}

__attribute__((naked)) void GarnetAccelerator::_vslot347() {
    __asm__("jmp _garnet_accel_describe_allocs");
}

static void garnet_disp_maybe_report_vrr_stamp(GarnetDisplayPipe *self) {
    if (!self || garnet_aux_killed() || !gCtx || !garnetaccel::vrr_stamp_enabled(gOps)) return;
    const auto *raw = reinterpret_cast<const uint8_t *>(self);
    const void *vrrBuf = nullptr;
    const void *vrrClient = nullptr;
    memcpy(&vrrBuf, raw + garnetaccel::kDisplayPipeVrrBufOffset, sizeof(vrrBuf));
    memcpy(&vrrClient, raw + garnetaccel::kDisplayPipeVrrClientOffset, sizeof(vrrClient));
    if (!vrrBuf || !vrrClient) return;

    GarnetVrrStampSnapshot snap {};
    if (gOps->get_vrr_stamp_info(gCtx, self, &snap) != 0) return;
    const uint64_t prevNs = __atomic_load_n(&self->fLastVrrStampNs, __ATOMIC_ACQUIRE);
    garnetaccel::VrrStampWire wire {};
    if (!garnetaccel::pack_vrr_stamp_wire(&snap, prevNs, &wire)) return;
    __atomic_store_n(&self->fLastVrrStampNs, wire.lastVblNs, __ATOMIC_RELEASE);
    garnet_pipe_report_vrr_stamp(self, &wire);
}

extern "C" uint64_t garnet_disp_perform_txn(GarnetDisplayPipe *self, void *txn) {
    if (!garnet_aux_killed()) {
        uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(txn)) };
        uint64_t rv = 0u;
        if (garnet_disphook_dispatch(GARNET_VC_DISPLAYPIPE, 277u, self, args, 1u, &rv)) {
            garnet_disp_maybe_report_vrr_stamp(self);
            return rv;
        }
    }
    using BaseFn = uint64_t (*)(void *, void *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOAccelDisplayPipe[2u + 277u]);
    return baseFn(self, txn);
}

__attribute__((naked)) void GarnetDisplayPipe::_vslot277() {
    __asm__("jmp _garnet_disp_perform_txn");
}

extern "C" IOReturn garnet_disp_triage(GarnetDisplayPipe *self, char **buf, unsigned long long *rem) {
    using BaseFn = IOReturn (*)(void *, char **, unsigned long long *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOAccelDisplayPipe[2u + 295u]);
    const IOReturn rc = baseFn ? baseFn(self, buf, rem) : kIOReturnSuccess;
    if (rc == kIOReturnSuccess && !garnet_aux_killed() && gCtx &&
        garnetaccel::display_triage_enabled(gOps) && buf && *buf && rem && *rem > 1ull) {
        char triageText[320] {};
        uint32_t outLen = 0u;
        if (gOps->get_display_triage(gCtx, self, triageText, sizeof(triageText), &outLen) == 0 &&
            outLen > 0u) {
            uint64_t rem64 = static_cast<uint64_t>(*rem);
            (void)garnetaccel::triage_append_line(buf, &rem64, triageText);
            *rem = static_cast<unsigned long long>(rem64);
        }
    }
    return rc;
}

__attribute__((naked)) void GarnetDisplayPipe::_vslot295() {
    __asm__("jmp _garnet_disp_triage");
}

static void garnet_dict_set_u64(OSDictionary *dict, const char *key, uint64_t value) {
    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 64u);
    if (!num) return;
    dict->setObject(key, num);
    num->release();
}

extern "C" void garnet_stats_write_perf(GarnetStatistics *self, OSDictionary *dict, bool reset) {
    using BaseFn = void (*)(void *, OSDictionary *, bool);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOAccelStatistics2[2u + 36u]);
    baseFn(self, dict, reset);

    if (garnet_aux_killed() || !dict || !gOps || !gCtx) {
        return;
    }

    if (garnetaccel::telemetry_v2_enabled(gOps)) {
        GarnetTelemetryV2 t {};
        if (gOps->get_telemetry_v2(gCtx, &t) == 0 && t.valid_mask != 0u) {
            if (t.valid_mask & GARNET_TELEM2_DEVICE_UTIL) {
                garnet_dict_set_u64(dict, "Device Utilization %", t.device_util_pct);
            }
            if (t.valid_mask & GARNET_TELEM2_GPU_ACTIVITY) {
                garnet_dict_set_u64(dict, "GPU Activity(%)", t.gpu_activity_pct);
            }
            if (t.valid_mask & GARNET_TELEM2_CORE_CLOCK) {
                garnet_dict_set_u64(dict, "Core Clock(MHz)", t.core_clock_mhz);
            }
            if (t.valid_mask & GARNET_TELEM2_MEM_CLOCK) {
                garnet_dict_set_u64(dict, "Memory Clock(MHz)", t.mem_clock_mhz);
            }
            if (t.valid_mask & GARNET_TELEM2_TEMP) {
                garnet_dict_set_u64(dict, "Temperature(C)",
                                    static_cast<uint64_t>(static_cast<int64_t>(t.temp_c)));
            }
            if (t.valid_mask & GARNET_TELEM2_TOTAL_POWER) {
                garnet_dict_set_u64(dict, "Total Power(W)", t.total_power_w);
            }
            if (t.valid_mask & GARNET_TELEM2_FAN_RPM) {
                garnet_dict_set_u64(dict, "Fan Speed(RPM)", t.fan_rpm);
            }
            if (t.valid_mask & GARNET_TELEM2_FAN_PCT) {
                garnet_dict_set_u64(dict, "Fan Speed(%)", t.fan_pct);
            }
            if (t.valid_mask & GARNET_TELEM2_VRAM_FREE) {
                garnet_dict_set_u64(dict, "vramFreeBytes", t.vram_free_bytes);
            }
            if (t.valid_mask & GARNET_TELEM2_VRAM_USED) {
                garnet_dict_set_u64(dict, "vramUsedBytes", t.vram_used_bytes);
                garnet_dict_set_u64(dict, "inUseVidMemoryBytes", t.vram_used_bytes);
            }
            if ((t.valid_mask & (GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED)) ==
                (GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED)) {
                garnet_dict_set_u64(dict, "vramTotalBytes", t.vram_used_bytes + t.vram_free_bytes);
            }
            if (t.valid_mask & GARNET_TELEM2_SYS_USED) {
                garnet_dict_set_u64(dict, "inUseSysMemoryBytes", t.sys_used_bytes);
                garnet_dict_set_u64(dict, "inUseSystemMemory", t.sys_used_bytes);
            }
        }
        if (garnetaccel::telemetry_v3_enabled(gOps)) {
            GarnetTelemetryV3 t3 {};
            if (gOps->get_telemetry_v3(gCtx, &t3) == 0 && t3.valid_mask != 0u) {
                if (t3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP)
                    garnet_dict_set_u64(dict, "Hotspot Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t3.hotspot_temp_c)));
                if (t3.valid_mask & GARNET_TELEM3_VRAM_TEMP)
                    garnet_dict_set_u64(dict, "VRAM Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t3.vram_temp_c)));
                if (t3.valid_mask & GARNET_TELEM3_VR_TEMP)
                    garnet_dict_set_u64(dict, "VR Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t3.vr_temp_c)));
                if (t3.valid_mask & GARNET_TELEM3_SOCKET_POWER)
                    garnet_dict_set_u64(dict, "Socket Power(W)", t3.socket_power_w);
                if (t3.valid_mask & GARNET_TELEM3_VCN_ACTIVITY)
                    garnet_dict_set_u64(dict, "VCN Activity(%)", t3.vcn_activity_pct);
                if (t3.valid_mask & GARNET_TELEM3_UCLK_ACTIVITY)
                    garnet_dict_set_u64(dict, "UCLK Activity(%)", t3.uclk_activity_pct);
                if (t3.valid_mask & GARNET_TELEM3_FCLK)
                    garnet_dict_set_u64(dict, "FCLK(MHz)", t3.fclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_SOCCLK)
                    garnet_dict_set_u64(dict, "SOCCLK(MHz)", t3.socclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_DCLK)
                    garnet_dict_set_u64(dict, "DCLK(MHz)", t3.dclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_VCLK)
                    garnet_dict_set_u64(dict, "VCLK(MHz)", t3.vclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_PCIE_LINK) {
                    garnet_dict_set_u64(dict, "PCIe Gen", t3.pcie_gen);
                    garnet_dict_set_u64(dict, "PCIe Width", t3.pcie_width);
                }
                if (t3.valid_mask & GARNET_TELEM3_VRAM_LARGEST_FREE)
                    garnet_dict_set_u64(dict, "vramLargestFreeBytes", t3.vram_largest_free_bytes);
                if (t3.valid_mask & GARNET_TELEM3_GFX_VOLTAGE)
                    garnet_dict_set_u64(dict, "Core Voltage(mV)", t3.gfx_voltage_mv);
            }
        }
        return;
    }

    if (garnetaccel::telemetry_enabled(gOps)) {
        int32_t tempC = 0;
        uint32_t fanRpm = 0u;
        uint32_t valid = 0u;
        if (gOps->get_telemetry(gCtx, &tempC, &fanRpm, &valid) == 0 && valid != 0u) {
            if (valid & GARNET_TELEM_TEMP) {
                garnet_dict_set_u64(dict, "Temperature(C)",
                                    static_cast<uint64_t>(static_cast<int64_t>(tempC)));
            }
            if (valid & GARNET_TELEM_FAN) {
                garnet_dict_set_u64(dict, "Fan Speed(RPM)", fanRpm);
            }
        }
    }
}

__attribute__((naked)) void GarnetStatistics::_vslot36() {
    __asm__("jmp _garnet_stats_write_perf");
}

extern "C" void garnet_stats_setup_channels(GarnetStatistics *self) {
    using BaseFn = void (*)(void *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOAccelStatistics2[2u + 39u]);
    if (baseFn) baseFn(self);

    if (!self) return;
    garnetaccel::stats_report_state_init(&self->fReportState);
    if (garnet_ioreport_killed()) return;

    garnetaccel::stats_register_all_channels(
        &self->fReportState, self,
        [](void *s, const char *name, uint64_t chId) {
            garnet_stats_add_channel(static_cast<IOAccelStatistics2 *>(s), name, chId);
        });
}

extern "C" IOReturn garnet_stats_configure_report(GarnetStatistics *self,
                                                  IOReportChannelList *channels,
                                                  IOReportConfigureAction action,
                                                  void *result, void *destination) {
    if (!garnet_ioreport_killed() && self && channels &&
        __atomic_load_n(&self->fReportState.channelsReady, __ATOMIC_ACQUIRE) != 0u) {
        const uint32_t n = (channels->nchannels > garnetaccel::kMaxConfigureChannels)
            ? garnetaccel::kMaxConfigureChannels
            : channels->nchannels;
        for (uint32_t i = 0u; i < n; ++i) {
            garnetaccel::stats_configure_channel(&self->fReportState,
                                                 static_cast<uint32_t>(action),
                                                 channels->channels[i].channel_id);
        }
    }
    using BaseFn = IOReturn (*)(void *, IOReportChannelList *, IOReportConfigureAction, void *, void *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOAccelStatistics2[2u + 40u]);
    return baseFn ? baseFn(self, channels, action, result, destination) : kIOReturnSuccess;
}

extern "C" IOReturn garnet_stats_update_report(GarnetStatistics *self,
                                               IOReportChannelList *channels,
                                               IOReportUpdateAction action,
                                               void *result, void *destination) {
    if (!garnet_ioreport_killed() && self && action == kIOReportCopyChannelData &&
        __atomic_load_n(&self->fReportState.channelsReady, __ATOMIC_ACQUIRE) != 0u &&
        gOps && gCtx && garnetaccel::telemetry_v2_enabled(gOps)) {
        GarnetTelemetryV2 t2 {};
        const bool v2Ok = (gOps->get_telemetry_v2(gCtx, &t2) == 0 && t2.valid_mask != 0u);
        GarnetTelemetryV3 t3 {};
        const bool v3Ok = garnetaccel::telemetry_v3_enabled(gOps) &&
                          (gOps->get_telemetry_v3(gCtx, &t3) == 0 && t3.valid_mask != 0u);

        uint64_t ticks = 0ull, nowNs = 0ull;
        clock_get_uptime(&ticks);
        absolutetime_to_nanoseconds(ticks, &nowNs);

        garnetaccel::StatsChannelSample sample {};
        garnetaccel::stats_sample_step(&self->fReportState, nowNs,
                                       v2Ok ? &t2 : nullptr,
                                       v3Ok ? &t3 : nullptr,
                                       &sample);
        garnetaccel::stats_emit_sample(
            &sample, self,
            [](void *s, uint64_t chId, uint64_t val) {
                garnet_stats_set_channel_value(static_cast<IOAccelStatistics2 *>(s), chId, val);
            });
    }
    using BaseFn = IOReturn (*)(void *, IOReportChannelList *, IOReportUpdateAction, void *, void *);
    auto baseFn = reinterpret_cast<BaseFn>(garnet_ztvfam_IOAccelStatistics2[2u + 41u]);
    return baseFn ? baseFn(self, channels, action, result, destination) : kIOReturnSuccess;
}

__attribute__((naked)) void GarnetStatistics::_vslot39() {
    __asm__("jmp _garnet_stats_setup_channels");
}

__attribute__((naked)) void GarnetStatistics::_vslot40() {
    __asm__("jmp _garnet_stats_configure_report");
}

__attribute__((naked)) void GarnetStatistics::_vslot41() {
    __asm__("jmp _garnet_stats_update_report");
}

// ---- GarnetAccelerator ----

IOService *GarnetAccelerator::probe(IOService *provider, SInt32 *score) {
    if (garnet_aux_killed()) return nullptr;
    if (!provider || !provider->metaCast("IOPCIDevice")) return nullptr;
    if (!run_layout_gate()) return nullptr;

    const OSSymbol *cat = OSSymbol::withCStringNoCopy(GARNET_METAL_DRIVER_CATEGORY);
    if (!cat) return nullptr;
    IOService *drv = provider->copyClientWithCategory(cat);
    cat->release();
    if (!drv) return nullptr;

    const GarnetMetalOps *ops = nullptr;
    const IOReturn fnRc = drv->callPlatformFunction(
        GARNET_METAL_FN_SYMBOL, false, &ops, nullptr, nullptr, nullptr);
    if (fnRc != kIOReturnSuccess ||
        garnetaccel::ops_check(ops) != garnetaccel::kOpsOk ||
        !garnetaccel::link_usable(ops)) {
        drv->release();
        return nullptr;
    }

    garnet_family_init_config(this);
    if (ops->populate_config(reinterpret_cast<uint8_t *>(this) + 0xc88u, 0x90u) != 0) {
        drv->release();
        return nullptr;
    }

    if (fDriver) fDriver->release();
    fDriver = drv;
    gOps = ops;
    garnet_trace(GARNET_TR_PROBE_OK, static_cast<uint64_t>(ops->abi),
                 static_cast<uint64_t>(ops->kext_build));
    return IOService::probe(provider, score);
}

bool GarnetAccelerator::start(IOService *provider) {
    if (garnet_aux_killed()) return false;
    if (!gOps || !fDriver || !provider || !provider->metaCast("IOPCIDevice") ||
        __atomic_load_n(&gGateState, __ATOMIC_ACQUIRE) != 1 ||
        !garnetaccel::link_usable(gOps)) {
        return false;
    }

    const bool familyOk = IOGraphicsAccelerator2::start(provider);
    if (!familyOk) {
        garnet_trace(GARNET_TR_STARTED, 0u, reinterpret_cast<uintptr_t>(this));
        return false;
    }

    const int32_t preRc = gOps->pre_register(gCtx, this);
    garnet_trace(GARNET_TR_PRE_REGISTER, static_cast<uint64_t>(static_cast<uint32_t>(preRc)),
                 reinterpret_cast<uintptr_t>(this));

    const garnetaccel::StartPlan plan = garnetaccel::start_plan(familyOk, preRc);
    if (plan.unwindFamily) {
        IOGraphicsAccelerator2::stop(provider);
        garnet_trace(GARNET_TR_STARTED, 0u, reinterpret_cast<uintptr_t>(this));
        return false;
    }
    if (!plan.registerService) {
        garnet_trace(GARNET_TR_STARTED, 0u, reinterpret_cast<uintptr_t>(this));
        return false;
    }

    uint32_t glArg = 1u;
    const bool glPresent = PE_parse_boot_argn("garnet-gl", &glArg, sizeof(glArg));
    if (garnetaccel::gl_enabled(glPresent, glArg)) {
        setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    } else {
        removeProperty("IOGLBundleName");
    }
    setProperty("Garnet,IOReport", garnet_ioreport_killed() ? "disabled" : "active");
    setProperty("Garnet,DisplayPipeScanout", kOSBooleanTrue);

    registerService();
    garnet_trace(GARNET_TR_STARTED, 1u, reinterpret_cast<uintptr_t>(this));
    return true;
}

void GarnetAccelerator::free() {
    if (fCtx) {
        teardownDevice(nullptr);
    }
    if (fDriver) {
        fDriver->release();
        fDriver = nullptr;
    }
    IOGraphicsAccelerator2::free();
}

bool GarnetAccelerator::configureDevice(IOPCIDevice *pci) {
    if (garnet_aux_killed() || !gOps) return false;
    if (fCtx) return true;
    void *prov = pci ? static_cast<void *>(pci) : static_cast<void *>(getProvider());
    void *ctx = gOps->device_open(this, prov);
    if (!ctx) return false;

    fCtx = ctx;
    gCtx = ctx;
    uint32_t n = 0u;
    fStampMD = static_cast<IOMemoryDescriptor *>(gOps->stamp_memory(ctx, &n));
    fStampVA = gOps->stamp_va(ctx);
    garnet_trace(GARNET_TR_DEVICE_OPEN, reinterpret_cast<uintptr_t>(ctx),
                 reinterpret_cast<uintptr_t>(fStampVA));
    if (!fStampMD || !fStampVA) {
        gOps->device_close(ctx);
        fCtx = nullptr;
        if (gCtx == ctx) gCtx = nullptr;
        fStampMD = nullptr;
        fStampVA = nullptr;
        return false;
    }
    if (garnetaccel::restart_cb_enabled(gOps)) {
        gOps->set_gpu_restart_callback(ctx, &garnet_gpu_restart_cb, this);
    }
    return true;
}

void GarnetAccelerator::teardownDevice(IOPCIDevice *pci) {
    (void)pci;
    fStampMD = nullptr;
    fStampVA = nullptr;
    if (fCtx) {
        void *ctx = fCtx;
        if (garnetaccel::restart_cb_enabled(gOps)) {
            gOps->set_gpu_restart_callback(ctx, nullptr, nullptr);
        }
        fCtx = nullptr;
        if (gCtx == ctx) gCtx = nullptr;
        if (gOps && gOps->device_close) {
            gOps->device_close(ctx);
        }
        garnet_trace(GARNET_TR_DEVICE_CLOSE, reinterpret_cast<uintptr_t>(ctx), 0u);
    }
}

void GarnetAccelerator::populateAccelConfig(IOAccelConfig *cfg) {
    const bool active = !garnet_aux_killed() && gOps != nullptr && gOps->populate_config != nullptr;
    const int rc = active ? gOps->populate_config(reinterpret_cast<uint8_t *>(cfg), 0x90u) : -1;
    garnet_trace(GARNET_TR_POPULATE, static_cast<uint64_t>(static_cast<int64_t>(rc)), 0u);

    if (!garnetaccel::config_keep(active, rc)) {
        // Keep offset 0 non-NULL for IOAccelDevice2::get_name(), then tear down so start aborts.
        if (cfg) {
            static const char kFallbackName[] = "GarnetAccel";
            const char *name = kFallbackName;
            memcpy(cfg, &name, sizeof(name));
        }
        teardownDevice(nullptr);
    }
}

IOMemoryDescriptor *GarnetAccelerator::getStampMemory(unsigned int *n) {
    if (n) *n = 0u;
    garnet_trace(GARNET_TR_STAMP, reinterpret_cast<uintptr_t>(fStampMD), 0u);
    if (garnet_aux_killed()) return nullptr;
    return fStampMD;
}

IOAccelEventMachine2 *GarnetAccelerator::newEventMachine() {
    if (garnet_aux_killed()) return nullptr;
    return OSTypeAlloc(GarnetEventMachine);
}

IOAccelTask *GarnetAccelerator::createUserGPUTask() {
    if (garnet_aux_killed()) return nullptr;
    GarnetTask *t = OSTypeAlloc(GarnetTask);
    if (!t || !t->setup(this, 0u)) {
        if (t) t->release();
        return nullptr;
    }
    return t;
}

IOAccelTask *GarnetAccelerator::createKernelGPUTask() {
    if (garnet_aux_killed()) return nullptr;
    GarnetTask *t = OSTypeAlloc(GarnetTask);
    if (!t || !t->setup(this, 1u)) {
        if (t) t->release();
        return nullptr;
    }
    return t;
}

IOAccelDisplayMachine *GarnetAccelerator::newDisplayMachine() {
    garnet_trace(GARNET_TR_DISPLAY, 0u, 0u);
    if (garnet_aux_killed()) return nullptr;
    return OSTypeAlloc(GarnetDisplayMachine);
}

IOAccelDisplayPipe *GarnetAccelerator::newDisplayPipe() {
    const bool dispOn = !garnet_aux_killed() && garnetaccel::disp_enabled(gOps);
    GarnetDisplayPipe *ours = dispOn ? OSTypeAlloc(GarnetDisplayPipe) : nullptr;
    if (garnetaccel::pipe_choice(dispOn, ours != nullptr) == garnetaccel::kPipeOurs) {
        garnet_trace(GARNET_TR_DISPPIPE, reinterpret_cast<uintptr_t>(ours), 1u);
        return ours;
    }
    if (ours) ours->release();
    IOAccelDisplayPipe *fam = IOGraphicsAccelerator2::newDisplayPipe();
    garnet_trace(GARNET_TR_DISPPIPE, reinterpret_cast<uintptr_t>(fam), 0u);
    return fam;
}

IOAccelSharedUserClient2 *GarnetAccelerator::newSharedUserClient() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_SHAREDUC, mask);
    if (garnetaccel::factory_allowed(ok, mask, GARNET_FACT_SHAREDUC)) {
        GarnetSharedUserClient *uc = OSTypeAlloc(GarnetSharedUserClient);
        if (uc) return uc;
    }
    return IOGraphicsAccelerator2::newSharedUserClient();
}

IOAccelCommandQueue *GarnetAccelerator::newCommandQueue() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_CMDQUEUE, mask);
    if (garnetaccel::factory_allowed(ok, mask, GARNET_FACT_CMDQUEUE)) {
        GarnetCommandQueue *q = OSTypeAlloc(GarnetCommandQueue);
        if (q) return q;
    }
    return IOGraphicsAccelerator2::newCommandQueue();
}

IOAccelSysMemory *GarnetAccelerator::newSysMemory() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_SYSMEMORY, mask);
    return garnetaccel::factory_allowed(ok, mask, GARNET_FACT_SYSMEMORY)
               ? OSTypeAlloc(GarnetSysMemory)
               : nullptr;
}

IOAccelVidMemory *GarnetAccelerator::newVidMemory() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_VIDMEMORY, mask);
    return garnetaccel::factory_allowed(ok, mask, GARNET_FACT_VIDMEMORY)
               ? OSTypeAlloc(GarnetVidMemory)
               : nullptr;
}

IOAccelResource2 *GarnetAccelerator::newResource() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_RESOURCE, mask);
    return garnetaccel::factory_allowed(ok, mask, GARNET_FACT_RESOURCE)
               ? OSTypeAlloc(GarnetResource)
               : nullptr;
}

IOAccelMemoryMap *GarnetAccelerator::newMemoryMap() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_MEMORYMAP, mask);
    return garnetaccel::factory_allowed(ok, mask, GARNET_FACT_MEMORYMAP)
               ? OSTypeAlloc(GarnetMemoryMap)
               : nullptr;
}

IOAccel2DContext2 *GarnetAccelerator::new2DContext() {
    const bool ok = !garnet_aux_killed() && gOps != nullptr;
    const uint32_t mask = ok ? garnet_current_factory_mask() : 0u;
    garnet_trace(GARNET_TR_FACTORY, GARNET_FACT_CTX2D, mask);
    return garnetaccel::factory_allowed(ok, mask, GARNET_FACT_CTX2D)
               ? OSTypeAlloc(Garnet2DContext)
               : nullptr;
}

void *GarnetAccelerator::newGLContext() {
    garnet_trace(GARNET_TR_STUB, 324u, 0u);
    return nullptr;
}

void *GarnetAccelerator::newCLContext() {
    garnet_trace(GARNET_TR_STUB, 325u, 0u);
    return nullptr;
}

void *GarnetAccelerator::newSurface() {
    garnet_trace(GARNET_TR_STUB, 326u, 0u);
    return nullptr;
}

void *GarnetAccelerator::newVideoContext() {
    garnet_trace(GARNET_TR_STUB, 328u, 0u);
    return nullptr;
}

IOReturn GarnetAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                          OSDictionary *properties, IOUserClient **handler) {
    if (type == GARNET_METAL_UC_GARNETN) {
        return newUserClient(owningTask, securityID, type, handler);
    }
    return IOService::newUserClient(owningTask, securityID, type, properties, handler);
}

IOReturn GarnetAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                          IOUserClient **handler) {
    const garnetaccel::NucPlan plan = garnetaccel::nuc_plan(
        type,
        !garnet_aux_killed(),
        __atomic_load_n(&gGateState, __ATOMIC_ACQUIRE) == 1,
        gOps,
        fCtx != nullptr);

    if (plan == garnetaccel::kNucFamily) {
        return IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler);
    }
    if (plan == garnetaccel::kNucUnsupported) {
        garnet_trace(GARNET_TR_NATIVE_OPEN, static_cast<uint32_t>(kIOReturnUnsupported), 0u);
        return kIOReturnUnsupported;
    }
    if (!handler) {
        return kIOReturnBadArgument;
    }

    *handler = nullptr;
    IOUserClient *uc = nullptr;
    int32_t rc = kIOReturnUnsupported;

    if (garnetaccel::submitter_enabled(gOps)) {
        rc = IOAccelGarnetSubmitter::openForAccelerator(this, owningTask, securityID, type, &uc);
    } else {
        void *rawUc = nullptr;
        rc = gOps->native_open(fCtx, this, owningTask, securityID, type, &rawUc);
        uc = static_cast<IOUserClient *>(rawUc);
    }

    const int32_t outRc = garnetaccel::nuc_result(rc, uc != nullptr);
    if (outRc != garnetaccel::kIoSuccess) {
        if (uc) {
            uc->release();
            uc = nullptr;
        }
    }
    *handler = uc;
    garnet_trace(GARNET_TR_NATIVE_OPEN, static_cast<uint32_t>(outRc),
                 reinterpret_cast<uintptr_t>(uc));
    return static_cast<IOReturn>(outRc);
}

// ---- GarnetEventMachine ----

bool GarnetEventMachine::init(IOGraphicsAccelerator2 *accel, unsigned int a, int b) {
    if (garnet_aux_killed()) return false;

    const bool superOk = IOAccelEventMachineFast2::init(accel, a, b);
    GarnetAccelerator *ga = OSDynamicCast(GarnetAccelerator, accel);
    volatile uint32_t *stamp = ga ? ga->stampVA() : nullptr;

    const garnetaccel::EmInitPlan plan = garnetaccel::em_init_plan(superOk, stamp != nullptr);
    garnet_trace(GARNET_TR_EM_INIT, plan.ok ? 1u : 0u, reinterpret_cast<uintptr_t>(stamp));
    if (!plan.ok) return false;

    // Slot 38: IOAccelEventMachine2::setStampBaseAddress(volatile uint32_t *).
    using SetStampFn = void (*)(IOAccelEventMachine2 *, volatile uint32_t *);
    auto setStamp = reinterpret_cast<SetStampFn>(garnet_ztvfam_IOAccelEventMachineFast2[2u + 38u]);
    setStamp(this, stamp);
    return true;
}

// ---- GarnetTask ----

bool GarnetTask::setup(GarnetAccelerator *accel, uint32_t kind) {
    if (garnet_aux_killed() || !accel || !gOps || !gCtx) return false;

    uint64_t size = 0u, reserve = 0u;
    const int rc = gOps->task_window(gCtx, kind, &size, &reserve);
    garnet_trace(GARNET_TR_TASK, kind, size);
    if (rc != 0 || !garnetaccel::task_window_ok(size, reserve)) return false;

    IORangeAllocator *ra = IORangeAllocator::withRange(size - 1ull, 0x1000u, 0x400u, 0u);
    if (!ra) return false;
    if (reserve != 0u && !ra->allocateRange(0u, reserve)) {
        ra->release();
        return false;
    }

    IORangeAllocator *ioRa = ra;
    const bool ok = garnet_family_task_init(this, accel, 1u, &ioRa);
    if (ioRa) ioRa->release();
    return ok;
}

// ---- GarnetVidMemory & GarnetResource lifecycle overrides ----

void GarnetVidMemory::free() {
    if (!garnet_aux_killed()) {
        uint64_t rv = 0u;
        (void)garnet_vhook_dispatch(GARNET_VC_VIDMEMORY, 18u, this, nullptr, 0u, &rv);
    }
    IOAccelVidMemory::free();
}

IOReturn GarnetVidMemory::setPurgeable(unsigned int state, unsigned int *oldState) {
    if (!garnet_aux_killed() && gCtx && garnetaccel::purgeable_enabled(gOps)) {
        uint32_t garnetReq = GARNET_PURGE_NONVOLATILE;
        if (garnetaccel::apple_to_garnet_purge_state(state, garnetReq)) {
            void *resPtr = nullptr;
            memcpy(&resPtr, reinterpret_cast<const uint8_t *>(this) + garnetaccel::kVidMemResourceOffset,
                   sizeof(resPtr));
            if (resPtr) {
                uint32_t garnetOld = GARNET_PURGE_NONVOLATILE;
                const int32_t rc = gOps->set_resource_purgeable(gCtx, resPtr, garnetReq, &garnetOld);
                if (rc == kIOReturnBusy) {
                    // Fail closed without unwiring live UMQ-mapped or scanout-pinned VRAM.
                    if (oldState) *oldState = garnetaccel::garnet_to_apple_purge_state(garnetOld);
                    return kIOReturnBusy;
                }
                if (rc == kIOReturnSuccess) {
                    unsigned int baseOld = garnetaccel::kApplePurgeNonVolatile;
                    (void)IOAccelVidMemory::setPurgeable(state, &baseOld);
                    if (oldState) *oldState = garnetaccel::garnet_to_apple_purge_state(garnetOld);
                    return kIOReturnSuccess;
                }
            }
        }
    }
    return IOAccelVidMemory::setPurgeable(state, oldState);
}

void GarnetResource::free() {
    if (!garnet_aux_killed()) {
        uint64_t rv = 0u;
        (void)garnet_vhook_dispatch(GARNET_VC_RESOURCE, 18u, this, nullptr, 0u, &rv);
    }
    IOAccelResource2::free();
}

uint64_t GarnetResource::initialize(IOAccelNewResourceArgs *args, unsigned long long argsSize) {
    const uint64_t parentRet = IOAccelResource2::initialize(args, argsSize);
    if (!garnet_aux_killed() && (parentRet & 0xFFu) != 0u) {
        uint64_t hargs[3] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(args)),
            static_cast<uint64_t>(argsSize),
            parentRet,
        };
        uint64_t rv = 0u;
        (void)garnet_vhook_dispatch(GARNET_VC_RESOURCE, 40u, this, hargs, 3u, &rv);
    }
    return parentRet;
}

uint64_t GarnetResource::prepare() {
    const uint64_t parentRet = IOAccelResource2::prepare();
    if (!garnet_aux_killed()) {
        uint64_t hargs[1] = { parentRet };
        uint64_t rv = 0u;
        (void)garnet_vhook_dispatch(GARNET_VC_RESOURCE, 46u, this, hargs, 1u, &rv);
    }
    return parentRet;
}

uint64_t GarnetResource::complete() {
    if (!garnet_aux_killed()) {
        uint64_t rv = 0u;
        (void)garnet_vhook_dispatch(GARNET_VC_RESOURCE, 47u, this, nullptr, 0u, &rv);
    }
    return IOAccelResource2::complete();
}

// ---- IOAccelGarnetSubmitter (15th managed leaf class) ----

IOReturn IOAccelGarnetSubmitter::openForAccelerator(GarnetAccelerator *accel,
                                                    task_t owningTask,
                                                    void *securityID,
                                                    UInt32 type,
                                                    IOUserClient **handlerOut) {
    if (garnet_aux_killed() || !accel || !handlerOut || !gOps || !gCtx ||
        !garnetaccel::submitter_enabled(gOps)) {
        return kIOReturnUnsupported;
    }

    IOAccelGarnetSubmitter *sub = OSTypeAlloc(IOAccelGarnetSubmitter);
    if (!sub) return kIOReturnNoMemory;

    if (!sub->initWithTask(owningTask, securityID, type)) {
        sub->release();
        return kIOReturnError;
    }

    void *token = nullptr;
    const int32_t openRc = gOps->submitter_open(
        gCtx, accel, owningTask, securityID, type, sub, &token);
    if (openRc != kIOReturnSuccess || !token) {
        sub->release();
        return (openRc != kIOReturnSuccess) ? static_cast<IOReturn>(openRc) : kIOReturnError;
    }

    sub->fTask = owningTask;
    const int pid = proc_selfpid();
    sub->fOwningPid = (pid > 0) ? static_cast<uint64_t>(pid) : 0u;
    __atomic_store_n(&sub->fToken, token, __ATOMIC_RELEASE);
    __atomic_store_n(&sub->fOpened, 1, __ATOMIC_RELEASE);

    if (!sub->attach(accel)) {
        sub->closeSessionOnce();
        sub->releaseTokenOnce();
        sub->release();
        return kIOReturnError;
    }
    if (!sub->start(accel)) {
        sub->detach(accel);
        sub->closeSessionOnce();
        sub->releaseTokenOnce();
        sub->release();
        return kIOReturnError;
    }

    *handlerOut = sub;
    return kIOReturnSuccess;
}

void *IOAccelGarnetSubmitter::acquireTokenForCall() const {
    __atomic_fetch_add(&fInFlight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&fReleasing, __ATOMIC_SEQ_CST) != 0 ||
        __atomic_load_n(&fOpened, __ATOMIC_ACQUIRE) == 0) {
        __atomic_fetch_sub(&fInFlight, 1, __ATOMIC_ACQ_REL);
        return nullptr;
    }
    void *tok = __atomic_load_n(&fToken, __ATOMIC_ACQUIRE);
    if (!tok) {
        __atomic_fetch_sub(&fInFlight, 1, __ATOMIC_ACQ_REL);
        return nullptr;
    }
    return tok;
}

void IOAccelGarnetSubmitter::releaseTokenForCall() const {
    __atomic_fetch_sub(&fInFlight, 1, __ATOMIC_ACQ_REL);
}

bool IOAccelGarnetSubmitter::closeSessionOnce() {
    if (!OSCompareAndSwap(1, 0, &fOpened)) {
        return false;
    }
    // Keep token alive during session close; fInFlight prevents releaseTokenOnce()
    // from freeing the underlying IOAccelGarnetNativeClient concurrently.
    __atomic_fetch_add(&fInFlight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&fReleasing, __ATOMIC_SEQ_CST) == 0) {
        void *tok = __atomic_load_n(&fToken, __ATOMIC_ACQUIRE);
        if (tok && gOps && gCtx && garnetaccel::submitter_enabled(gOps)) {
            gOps->submitter_close(gCtx, tok, GARNET_SUBMITTER_CLOSE_SESSION);
        }
    }
    __atomic_fetch_sub(&fInFlight, 1, __ATOMIC_ACQ_REL);
    return true;
}

void IOAccelGarnetSubmitter::releaseTokenOnce() {
    __atomic_store_n(&fOpened, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&fReleasing, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&fInFlight, __ATOMIC_SEQ_CST) > 0) {
        IOSleep(1);
    }
    void *tok = __atomic_exchange_n(&fToken, nullptr, __ATOMIC_ACQ_REL);
    if (tok && gOps && gCtx && garnetaccel::submitter_enabled(gOps)) {
        gOps->submitter_close(gCtx, tok, GARNET_SUBMITTER_CLOSE_RELEASE);
    }
}

bool IOAccelGarnetSubmitter::start(IOService *provider) {
    // Match IOSurfaceRootUserClient: atomic fOpened/fReleasing/fInFlight and delegated
    // per-session locks protect all methods; XNU IOUserClientDefaultLocking would otherwise
    // block IOConnectMapMemory64 behind concurrent TIMELINE_WAIT readers and deadlock.
    setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", kOSBooleanFalse);
    setProperty("IOUserClientDefaultLockingSetProperties", kOSBooleanTrue);

    if (!IOAccelSubmitter2::start(provider)) return false;

    OSNumber *nLast = OSNumber::withNumber(0ull, 64u);
    if (nLast) {
        setProperty("lastSubmittedTime", nLast);
        if (!OSCompareAndSwapPtr(nullptr, nLast, &fLastSubmittedNum)) {
            nLast->release();
        }
    }

    OSNumber *nAccum = OSNumber::withNumber(0ull, 64u);
    if (nAccum) {
        setProperty("accumulatedGPUTime", nAccum);
        if (!OSCompareAndSwapPtr(nullptr, nAccum, &fAccumGpuTimeNum)) {
            nAccum->release();
        }
    }
    return true;
}

bool IOAccelGarnetSubmitter::serializeProperties(OSSerialize *s) const {
    if (!garnet_aux_killed() && gOps && gCtx && garnetaccel::submitter_enabled(gOps)) {
        if (void *tok = acquireTokenForCall()) {
            uint64_t lastSub = 0u, accumNs = 0u;
            if (gOps->get_client_gpu_time(gCtx, tok, &lastSub, &accumNs) == 0) {
                OSNumber *nLast = __atomic_load_n(&fLastSubmittedNum, __ATOMIC_ACQUIRE);
                OSNumber *nAccum = __atomic_load_n(&fAccumGpuTimeNum, __ATOMIC_ACQUIRE);
                if (nLast) nLast->setValue(lastSub);
                if (nAccum) nAccum->setValue(accumNs);
            }
            releaseTokenForCall();
        }
    }
    return IOAccelSubmitter2::serializeProperties(s);
}

IOReturn IOAccelGarnetSubmitter::externalMethod(uint32_t selector,
                                                IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *dispatch,
                                                OSObject *target,
                                                void *reference) {
    if (garnet_aux_killed() || !gOps || !gCtx || !garnetaccel::submitter_enabled(gOps)) {
        return kIOReturnUnsupported;
    }
    void *tok = acquireTokenForCall();
    if (!tok) {
        return kIOReturnNotOpen;
    }
    const IOReturn rc = static_cast<IOReturn>(
        gOps->submitter_external_method(gCtx, tok, selector, args, dispatch, target, reference));
    releaseTokenForCall();
    return rc;
}

IOReturn IOAccelGarnetSubmitter::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                     IOMemoryDescriptor **memory) {
    if (garnet_aux_killed() || !gOps || !gCtx || !garnetaccel::submitter_enabled(gOps)) {
        return kIOReturnUnsupported;
    }
    void *tok = acquireTokenForCall();
    if (!tok) {
        return kIOReturnNotOpen;
    }
    uint32_t opt32 = options ? static_cast<uint32_t>(*options) : 0u;
    void *memOut = nullptr;
    const int32_t rc = gOps->submitter_client_memory(
        gCtx, tok, type, options ? &opt32 : nullptr, &memOut);
    releaseTokenForCall();
    if (options) *options = static_cast<IOOptionBits>(opt32);
    if (memory) *memory = static_cast<IOMemoryDescriptor *>(memOut);
    return static_cast<IOReturn>(rc);
}

IOReturn IOAccelGarnetSubmitter::clientClose() {
    if (closeSessionOnce()) {
        terminate();
    }
    return kIOReturnSuccess;
}

void IOAccelGarnetSubmitter::stop(IOService *provider) {
    closeSessionOnce();
    IOAccelSubmitter2::stop(provider);
}

void IOAccelGarnetSubmitter::free() {
    releaseTokenOnce();
    OSNumber *nLast = __atomic_exchange_n(&fLastSubmittedNum, nullptr, __ATOMIC_ACQ_REL);
    if (nLast) nLast->release();
    OSNumber *nAccum = __atomic_exchange_n(&fAccumGpuTimeNum, nullptr, __ATOMIC_ACQ_REL);
    if (nAccum) nAccum->release();
    IOAccelSubmitter2::free();
}

task *IOAccelGarnetSubmitter::getOwningTask() const {
    return fTask;
}

uint64_t IOAccelGarnetSubmitter::getGPUTask() const {
    return 0u;
}

uint64_t IOAccelGarnetSubmitter::getOwningTaskPid() const {
    return fOwningPid;
}

uint64_t IOAccelGarnetSubmitter::affectedByHardwareReset(bool, unsigned int) {
    return __atomic_load_n(&fAffectedByReset, __ATOMIC_ACQUIRE) ? 1u : 0u;
}

uint64_t IOAccelGarnetSubmitter::shouldHardwareCommandNooped() {
    return 0u;
}

// Display machine, memory map, and secondary framebuffer implementations.
#include "garnet_accel_display_impl.inc"
