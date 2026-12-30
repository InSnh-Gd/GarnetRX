// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Runtime vtable delegates for the 14 IOAcceleratorFamily2 leaf classes when
// GarnetAccel.kext is built with GARNET_BOOTKC_LATEBIND=1. Included inside
// garnetaccel_latebind anonymous namespace in accel_latebind.cpp.

enum AccelClassIdx : uint32_t {
    kClsAccelerator    = 0u,
    kClsEventMachine   = 1u,
    kClsTask           = 2u,
    kClsDisplayMachine = 3u,
    kClsSysMemory      = 4u,
    kClsMemoryMap      = 5u,
    kClsVidMemory      = 6u,
    kClsResource       = 7u,
    kCls2DContext      = 8u,
    kClsSharedUC       = 9u,
    kClsCommandQueue   = 10u,
    kClsDisplayPipe    = 11u,
    kClsStatistics     = 12u,
    kClsSubmitter      = 13u,
    kClsFramebuffer    = 14u,
};

struct LateAccelExtra {
    IOService                       *fDriver;
    void                            *fCtx;
    IOMemoryDescriptor              *fStampMD;
    volatile uint32_t               *fStampVA;
    garnetaccel::AccelLifecycleState fLifecycle;
};

struct LateDisplayPipeExtra {
    volatile uint64_t fLastVrrStampNs;
};

struct LateSubmitterExtra {
    task_t                  fTask;
    uint64_t                fOwningPid;
    void                   *fToken;
    volatile SInt32         fOpened;
    volatile SInt32         fReleasing;
    volatile SInt32         fAffectedByReset;
    mutable volatile SInt32 fInFlight;
    OSNumber               *fLastSubmittedNum;
    OSNumber               *fAccumGpuTimeNum;
};

struct LateFbExtra {
    const GarnetDispOps *fOps;
    IOService           *fNub;
    GarnetDispSnap       fSnap;
    GarnetDispState      fState;
    uint32_t             fIndex;
    uint32_t             fPowerState;
    uint32_t             fConnPower;
    bool                 fHasStateFn;
    bool                 fHasModesFn;
    bool                 fHasCursorFn;
    bool                 fAllow30Bit;
    bool                 fPmRegistered;
    uint64_t             fSyncedPropsGen;
    volatile uint32_t    fStopping;
    uint32_t             fConnectIrqToken;
    uint32_t             fVblIrqToken;
    IOLock              *fCursorLock;
    uint32_t            *fCursorStage;
    volatile uint32_t    fCursorInFlight;
};

struct LateStatsExtra {
    garnetaccel::StatsReportState fReportState;
};

uint32_t extra_bytes_for_class(uint32_t clsIdx) {
    if (clsIdx == kClsAccelerator) return static_cast<uint32_t>(sizeof(LateAccelExtra));
    if (clsIdx == kClsDisplayPipe) return static_cast<uint32_t>(sizeof(LateDisplayPipeExtra));
    if (clsIdx == kClsStatistics)  return static_cast<uint32_t>(sizeof(LateStatsExtra));
    if (clsIdx == kClsSubmitter)   return static_cast<uint32_t>(sizeof(LateSubmitterExtra));
    if (clsIdx == kClsFramebuffer) return static_cast<uint32_t>(sizeof(LateFbExtra));
    return 0u;
}

LateDisplayPipeExtra *pipe_extra(void *self) {
    return reinterpret_cast<LateDisplayPipeExtra *>(
        static_cast<uint8_t *>(self) + gLate.classes[kClsDisplayPipe].extraOff);
}

LateAccelExtra *accel_extra(void *self) {
    return reinterpret_cast<LateAccelExtra *>(
        static_cast<uint8_t *>(self) + gLate.classes[kClsAccelerator].extraOff);
}

LateSubmitterExtra *sub_extra(void *self) {
    return reinterpret_cast<LateSubmitterExtra *>(
        static_cast<uint8_t *>(self) + gLate.classes[kClsSubmitter].extraOff);
}

const LateSubmitterExtra *sub_extra_const(const void *self) {
    return reinterpret_cast<const LateSubmitterExtra *>(
        static_cast<const uint8_t *>(self) + gLate.classes[kClsSubmitter].extraOff);
}

LateFbExtra *fb_extra(void *self) {
    return reinterpret_cast<LateFbExtra *>(
        static_cast<uint8_t *>(self) + gLate.classes[kClsFramebuffer].extraOff);
}

LateStatsExtra *stats_extra(void *self) {
    return reinterpret_cast<LateStatsExtra *>(
        static_cast<uint8_t *>(self) + gLate.classes[kClsStatistics].extraOff);
}

bool late_aux_killed() {
    return !aux_killswitch_allows();
}

bool late_ioreport_killed() {
    return !ioreport_killswitch_allows();
}

void late_trace(uint32_t ev, uint64_t a, uint64_t b) {
    const GarnetMetalOps *ops = gLate.ops;
    if (ops && ops->trace) ops->trace(ev, a, b);
}

bool late_vhook(uint32_t vcCls, uint32_t canonicalSlot, void *self,
                const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    const GarnetMetalOps *ops = gLate.ops;
    void *ctx = gLate.ctx;
    if (!ops || !ctx || !garnetaccel::cap_has(ops, GARNET_CAP_VHOOK) || !ops->vhook) {
        return false;
    }
    return ops->vhook(ctx, vcCls, canonicalSlot, self, args, nargs, ret) == 1;
}

bool late_disphook(uint32_t vcCls, uint32_t canonicalSlot, void *self,
                   const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    const GarnetMetalOps *ops = gLate.ops;
    void *ctx = gLate.ctx;
    if (!ctx || !garnetaccel::disp_enabled(ops)) return false;
    return ops->disp_hook(ctx, vcCls, canonicalSlot, self, args, nargs, ret) == 1;
}

uint32_t late_factory_mask() {
    const GarnetMetalOps *ops = gLate.ops;
    void *ctx = gLate.ctx;
    if (!ops || !ctx || !ops->factory_mask) return 0u;
    return ops->factory_mask(ctx);
}

uintptr_t parent_slot_fn(uint32_t clsIdx, uint16_t slot) {
    const LateClassSlot &cs = gLate.classes[clsIdx];
    if (!cs.parentVt || slot >= cs.nSlots) return 0u;
    return cs.parentVt[kVtableHeaderPtrs + slot];
}

OSObject *late_alloc_instance(const OSMetaClass *meta, uint32_t clsIdx) {
    if (!__atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE) ||
        clsIdx >= kAccelClassCount || !meta) {
        return nullptr;
    }
    const LateClassSlot &cs = gLate.classes[clsIdx];
    if (!cs.parentC2 || !cs.parentVt || cs.instanceBytes < cs.parentSize || cs.instanceBytes == 0u) {
        return nullptr;
    }
    void *mem = garnetaccel_osobject_new(cs.instanceBytes);
    if (!mem) return nullptr;
    bzero(mem, cs.instanceBytes);
    cs.parentC2(mem, meta);
    if (*reinterpret_cast<const uintptr_t **>(mem) != (cs.parentVt + kVtableHeaderPtrs)) {
        if (cs.parentD2) cs.parentD2(mem);
        garnetaccel_osobject_delete(mem, cs.instanceBytes);
        return nullptr;
    }
    *reinterpret_cast<uintptr_t **>(mem) = const_cast<uintptr_t *>(cs.leafVt + kVtableHeaderPtrs);
    if (clsIdx == kClsFramebuffer) {
        LateFbExtra *fe = fb_extra(mem);
        fe->fPowerState = 2u;
        fe->fConnPower = 1u;
    }
    meta->instanceConstructed();
    return reinterpret_cast<OSObject *>(mem);
}

OSObject *alloc_leaf(uint32_t clsIdx) {
    if (clsIdx >= kAccelClassCount || !gLate.classes[clsIdx].leafMeta) return nullptr;
    return gLate.classes[clsIdx].leafMeta->alloc();
}

template <uint32_t C>
void late_cls_d1(void *self) {
    if (gLate.classes[C].parentD2) gLate.classes[C].parentD2(self);
}

template <uint32_t C>
void late_cls_d0(void *self) {
    late_cls_d1<C>(self);
    garnetaccel_osobject_delete(self, gLate.classes[C].instanceBytes);
}

template <uint32_t C>
const OSMetaClass *late_cls_get_metaclass(const void *) {
    return gLate.classes[C].leafMeta;
}

// ---- GarnetTask helper ----

bool late_task_setup(OSObject *taskObj, void *accelSelf, uint32_t kind) {
    if (late_aux_killed() || !taskObj || !accelSelf || !gLate.ops || !gLate.ctx || !gLate.taskInitFn) {
        return false;
    }
    uint64_t size = 0u, reserve = 0u;
    const int rc = gLate.ops->task_window(gLate.ctx, kind, &size, &reserve);
    late_trace(GARNET_TR_TASK, kind, size);
    if (rc != 0 || !garnetaccel::task_window_ok(size, reserve)) return false;

    IORangeAllocator *ra = IORangeAllocator::withRange(size - 1ull, 0x1000u, 0x400u, 0u);
    if (!ra) return false;
    if (reserve != 0u && !ra->allocateRange(0u, reserve)) {
        ra->release();
        return false;
    }
    IORangeAllocator *ioRa = ra;
    const bool ok = gLate.taskInitFn(taskObj, accelSelf, 1u, &ioRa);
    if (ioRa) ioRa->release();
    return ok;
}

// ---- IOAccelGarnetSubmitter ([13]) ----

void *sub_acquire_token(const LateSubmitterExtra *se) {
    __atomic_fetch_add(&se->fInFlight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&se->fReleasing, __ATOMIC_SEQ_CST) != 0 ||
        __atomic_load_n(&se->fOpened, __ATOMIC_ACQUIRE) == 0) {
        __atomic_fetch_sub(&se->fInFlight, 1, __ATOMIC_ACQ_REL);
        return nullptr;
    }
    void *tok = __atomic_load_n(&se->fToken, __ATOMIC_ACQUIRE);
    if (!tok) {
        __atomic_fetch_sub(&se->fInFlight, 1, __ATOMIC_ACQ_REL);
        return nullptr;
    }
    return tok;
}

void sub_release_token_call(const LateSubmitterExtra *se) {
    __atomic_fetch_sub(&se->fInFlight, 1, __ATOMIC_ACQ_REL);
}

bool sub_close_session_once(LateSubmitterExtra *se) {
    if (!OSCompareAndSwap(1, 0, &se->fOpened)) return false;
    __atomic_fetch_add(&se->fInFlight, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&se->fReleasing, __ATOMIC_SEQ_CST) == 0) {
        void *tok = __atomic_load_n(&se->fToken, __ATOMIC_ACQUIRE);
        if (tok && gLate.ops && gLate.ctx && garnetaccel::submitter_enabled(gLate.ops)) {
            gLate.ops->submitter_close(gLate.ctx, tok, GARNET_SUBMITTER_CLOSE_SESSION);
        }
    }
    __atomic_fetch_sub(&se->fInFlight, 1, __ATOMIC_ACQ_REL);
    return true;
}

void sub_release_token_once(LateSubmitterExtra *se) {
    __atomic_store_n(&se->fOpened, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&se->fReleasing, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&se->fInFlight, __ATOMIC_SEQ_CST) > 0) {
        IOSleep(1);
    }
    void *tok = __atomic_exchange_n(&se->fToken, nullptr, __ATOMIC_ACQ_REL);
    if (tok && gLate.ops && gLate.ctx && garnetaccel::submitter_enabled(gLate.ops)) {
        gLate.ops->submitter_close(gLate.ctx, tok, GARNET_SUBMITTER_CLOSE_RELEASE);
    }
}

IOReturn late_sub_open_for_accel(IOService *accelSvc, task_t owningTask,
                                 void *securityID, UInt32 type,
                                 IOUserClient **handlerOut) {
    if (late_aux_killed() || !accelSvc || !handlerOut || !gLate.ops || !gLate.ctx ||
        !garnetaccel::submitter_enabled(gLate.ops)) {
        return kIOReturnUnsupported;
    }
    OSObject *raw = alloc_leaf(kClsSubmitter);
    if (!raw) return kIOReturnNoMemory;
    IOUserClient *sub = reinterpret_cast<IOUserClient *>(raw);

    if (!sub->initWithTask(owningTask, securityID, type)) {
        sub->release();
        return kIOReturnError;
    }

    void *token = nullptr;
    const int32_t openRc = gLate.ops->submitter_open(
        gLate.ctx, accelSvc, owningTask, securityID, type, sub, &token);
    if (openRc != kIOReturnSuccess || !token) {
        sub->release();
        return (openRc != kIOReturnSuccess) ? static_cast<IOReturn>(openRc) : kIOReturnError;
    }

    LateSubmitterExtra *se = sub_extra(sub);
    se->fTask = owningTask;
    const int pid = proc_selfpid();
    se->fOwningPid = (pid > 0) ? static_cast<uint64_t>(pid) : 0u;
    __atomic_store_n(&se->fToken, token, __ATOMIC_RELEASE);
    __atomic_store_n(&se->fOpened, 1, __ATOMIC_RELEASE);

    if (!sub->attach(accelSvc)) {
        sub_close_session_once(se);
        sub_release_token_once(se);
        sub->release();
        return kIOReturnError;
    }
    if (!sub->start(accelSvc)) {
        sub->detach(accelSvc);
        sub_close_session_once(se);
        sub_release_token_once(se);
        sub->release();
        return kIOReturnError;
    }

    *handlerOut = sub;
    return kIOReturnSuccess;
}

bool late_sub_start(void *self, IOService *provider) {
    IOService *svc = reinterpret_cast<IOService *>(self);
    // Match IOSurfaceRootUserClient & GarnetAccel.cpp: atomic fOpened/fReleasing/fInFlight
    // and delegated per-session locks protect all methods; XNU IOUserClientDefaultLocking
    // would otherwise block IOConnectMapMemory64 behind concurrent TIMELINE_WAIT readers.
    svc->setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
    svc->setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", kOSBooleanFalse);
    svc->setProperty("IOUserClientDefaultLockingSetProperties", kOSBooleanTrue);

    using BaseStartFn = bool (*)(void *, IOService *);
    const uintptr_t base = parent_slot_fn(kClsSubmitter, gLate.slots.subStart);
    if (!base || !reinterpret_cast<BaseStartFn>(base)(self, provider)) return false;

    LateSubmitterExtra *se = sub_extra(self);
    if (OSNumber *nLast = OSNumber::withNumber(0ull, 64u)) {
        svc->setProperty("lastSubmittedTime", nLast);
        if (!OSCompareAndSwapPtr(nullptr, nLast, &se->fLastSubmittedNum)) nLast->release();
    }
    if (OSNumber *nAccum = OSNumber::withNumber(0ull, 64u)) {
        svc->setProperty("accumulatedGPUTime", nAccum);
        if (!OSCompareAndSwapPtr(nullptr, nAccum, &se->fAccumGpuTimeNum)) nAccum->release();
    }
    return true;
}

bool late_sub_serialize_props(const void *self, OSSerialize *s) {
    const LateSubmitterExtra *se = sub_extra_const(self);
    if (!late_aux_killed() && gLate.ops && gLate.ctx && garnetaccel::submitter_enabled(gLate.ops)) {
        if (void *tok = sub_acquire_token(se)) {
            uint64_t lastSub = 0u, accumNs = 0u;
            if (gLate.ops->get_client_gpu_time(gLate.ctx, tok, &lastSub, &accumNs) == 0) {
                OSNumber *nLast = __atomic_load_n(&se->fLastSubmittedNum, __ATOMIC_ACQUIRE);
                OSNumber *nAccum = __atomic_load_n(&se->fAccumGpuTimeNum, __ATOMIC_ACQUIRE);
                if (nLast) nLast->setValue(lastSub);
                if (nAccum) nAccum->setValue(accumNs);
            }
            sub_release_token_call(se);
        }
    }
    using BaseSerFn = bool (*)(const void *, OSSerialize *);
    const uintptr_t base = parent_slot_fn(kClsSubmitter, gLate.slots.subSerializeProps);
    return base ? reinterpret_cast<BaseSerFn>(base)(self, s) : false;
}

IOReturn late_sub_external_method(void *self, uint32_t selector,
                                  IOExternalMethodArguments *args,
                                  IOExternalMethodDispatch *dispatch,
                                  OSObject *target, void *reference) {
    if (late_aux_killed() || !gLate.ops || !gLate.ctx || !garnetaccel::submitter_enabled(gLate.ops)) {
        return kIOReturnUnsupported;
    }
    const LateSubmitterExtra *se = sub_extra_const(self);
    void *tok = sub_acquire_token(se);
    if (!tok) return kIOReturnNotOpen;
    const IOReturn rc = static_cast<IOReturn>(
        gLate.ops->submitter_external_method(gLate.ctx, tok, selector, args, dispatch, target, reference));
    sub_release_token_call(se);
    return rc;
}

IOReturn late_sub_client_mem(void *self, UInt32 type, IOOptionBits *options,
                             IOMemoryDescriptor **memory) {
    if (late_aux_killed() || !gLate.ops || !gLate.ctx || !garnetaccel::submitter_enabled(gLate.ops)) {
        return kIOReturnUnsupported;
    }
    const LateSubmitterExtra *se = sub_extra_const(self);
    void *tok = sub_acquire_token(se);
    if (!tok) return kIOReturnNotOpen;
    uint32_t opt32 = options ? static_cast<uint32_t>(*options) : 0u;
    void *memOut = nullptr;
    const int32_t rc = gLate.ops->submitter_client_memory(
        gLate.ctx, tok, type, options ? &opt32 : nullptr, &memOut);
    sub_release_token_call(se);
    if (options) *options = static_cast<IOOptionBits>(opt32);
    if (memory) *memory = static_cast<IOMemoryDescriptor *>(memOut);
    return static_cast<IOReturn>(rc);
}

IOReturn late_sub_client_close(void *self) {
    if (sub_close_session_once(sub_extra(self))) {
        reinterpret_cast<IOService *>(self)->terminate();
    }
    return kIOReturnSuccess;
}

void late_sub_stop(void *self, IOService *provider) {
    sub_close_session_once(sub_extra(self));
    using BaseStopFn = void (*)(void *, IOService *);
    const uintptr_t base = parent_slot_fn(kClsSubmitter, gLate.slots.subStop);
    if (base) reinterpret_cast<BaseStopFn>(base)(self, provider);
}

void late_sub_free(void *self) {
    LateSubmitterExtra *se = sub_extra(self);
    sub_release_token_once(se);
    if (OSNumber *nLast = __atomic_exchange_n(&se->fLastSubmittedNum, nullptr, __ATOMIC_ACQ_REL)) {
        nLast->release();
    }
    if (OSNumber *nAccum = __atomic_exchange_n(&se->fAccumGpuTimeNum, nullptr, __ATOMIC_ACQ_REL)) {
        nAccum->release();
    }
    using BaseFreeFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsSubmitter, gLate.slots.subFree);
    if (base) reinterpret_cast<BaseFreeFn>(base)(self);
}

task_t   late_sub_get_owning_task(const void *self) { return sub_extra_const(self)->fTask; }
uint64_t late_sub_get_gpu_task(const void *)        { return 0u; }
uint64_t late_sub_get_owning_pid(const void *self)  { return sub_extra_const(self)->fOwningPid; }
uint64_t late_sub_affected_by_reset(void *self, bool, unsigned int) {
    return __atomic_load_n(&sub_extra_const(self)->fAffectedByReset, __ATOMIC_ACQUIRE) ? 1u : 0u;
}
uint64_t late_sub_should_noop(void *)               { return 0u; }

// ---- GarnetAccelerator ([0]) ----

void late_gpu_restart_cb(void *cbCtx, uint32_t ringKind,
                         uint32_t guiltyPid, const char *reason) {
    if (late_aux_killed() || !cbCtx || !gLate.reportGpuRestartFn) return;
    char msg[192] {};
    snprintf(msg, sizeof(msg), "Garnet GPU restart (ring=%s pid=%u): %s",
             garnetaccel::restart_ring_name(ringKind),
             static_cast<unsigned>(guiltyPid),
             reason ? reason : "ring-reset");
    gLate.reportGpuRestartFn(cbCtx, nullptr, msg, ringKind, static_cast<uint64_t>(guiltyPid));
}

void late_accel_teardown(void *self, void *) {
    LateAccelExtra *ae = accel_extra(self);
    ae->fStampMD = nullptr;
    ae->fStampVA = nullptr;
    if (ae->fCtx) {
        void *ctx = ae->fCtx;
        if (garnetaccel::restart_cb_enabled(gLate.ops)) {
            gLate.ops->set_gpu_restart_callback(ctx, nullptr, nullptr);
        }
        ae->fCtx = nullptr;
        if (gLate.ctx == ctx) gLate.ctx = nullptr;
        if (gLate.ops && gLate.ops->device_close) gLate.ops->device_close(ctx);
        late_trace(GARNET_TR_DEVICE_CLOSE, reinterpret_cast<uintptr_t>(ctx), 0u);
    }
}

bool late_accel_configure(void *self, void *pci) {
    if (late_aux_killed() || !gLate.ops) return false;
    LateAccelExtra *ae = accel_extra(self);
    if (ae->fCtx) return true;
    IOService *svc = reinterpret_cast<IOService *>(self);
    void *prov = pci ? pci : static_cast<void *>(svc->getProvider());
    void *ctx = gLate.ops->device_open(self, prov);
    if (!ctx) return false;

    ae->fCtx = ctx;
    gLate.ctx = ctx;
    uint32_t n = 0u;
    ae->fStampMD = static_cast<IOMemoryDescriptor *>(gLate.ops->stamp_memory(ctx, &n));
    ae->fStampVA = gLate.ops->stamp_va(ctx);
    late_trace(GARNET_TR_DEVICE_OPEN, reinterpret_cast<uintptr_t>(ctx),
               reinterpret_cast<uintptr_t>(ae->fStampVA));
    if (!ae->fStampMD || !ae->fStampVA) {
        gLate.ops->device_close(ctx);
        ae->fCtx = nullptr;
        if (gLate.ctx == ctx) gLate.ctx = nullptr;
        ae->fStampMD = nullptr;
        ae->fStampVA = nullptr;
        return false;
    }
    if (garnetaccel::restart_cb_enabled(gLate.ops)) {
        gLate.ops->set_gpu_restart_callback(ctx, &late_gpu_restart_cb, self);
    }
    return true;
}

IOReturn late_accel_submit_swap_copy(void *self, void *ev, void *srcRes, void *dstRes) {
    if (!srcRes || !dstRes) return kIOReturnBadArgument;
    if (srcRes == dstRes) return kIOReturnSuccess;
    if (!late_aux_killed() && gLate.ctx && garnetaccel::swap_copy_enabled(gLate.ops)) {
        return static_cast<IOReturn>(gLate.ops->submit_swap_copy(gLate.ctx, self, ev, srcRes, dstRes));
    }
    return kIOReturnSuccess;
}

// Software state coordination only: never double-quiesce hardware or block under acceleratorLock.
void late_accel_will_sleep(void *self) {
    if (self) {
        LateAccelExtra *ae = accel_extra(self);
        const uint64_t epoch = garnetaccel::accel_on_will_sleep(&ae->fLifecycle);
        if (!late_aux_killed() && gLate.ctx && garnetaccel::lifecycle_enabled(gLate.ops)) {
            gLate.ops->notify_lifecycle(gLate.ctx, GARNET_LIFECYCLE_WILL_SLEEP, epoch, 0ull);
        }
    }
    using BaseFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelWillSleep);
    if (base) reinterpret_cast<BaseFn>(base)(self);
}

void late_accel_did_wake(void *self) {
    using BaseFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelDidWake);
    if (base) reinterpret_cast<BaseFn>(base)(self);
    if (self) {
        LateAccelExtra *ae = accel_extra(self);
        const uint64_t epoch = garnetaccel::accel_on_did_wake(&ae->fLifecycle);
        if (!late_aux_killed() && gLate.ctx && garnetaccel::lifecycle_enabled(gLate.ops)) {
            gLate.ops->notify_lifecycle(gLate.ctx, GARNET_LIFECYCLE_DID_WAKE, epoch, 0ull);
        }
    }
}

void late_accel_describe_allocs(void *self, void *allocInfo) {
    using BaseFn = void (*)(void *, void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelDescribeAllocs);
    if (base) reinterpret_cast<BaseFn>(base)(self, allocInfo);

    if (late_aux_killed() || !allocInfo || !gLate.allocDeclareSysMemFn ||
        !gLate.ctx || !garnetaccel::describe_allocs_enabled(gLate.ops)) {
        return;
    }
    constexpr uint32_t kMaxPids = 24u;
    GarnetAllocEntry entries[kMaxPids] {};
    GarnetAllocSummary summary {};
    uint32_t count = 0u;
    if (gLate.ops->describe_allocations(gLate.ctx, entries, kMaxPids, &count, &summary) != 0) {
        return;
    }
    const uint32_t clamped = (count < kMaxPids) ? count : kMaxPids;
    (void)garnetaccel::emit_driver_allocations(
        entries, clamped, &summary, allocInfo, gLate.allocDeclareSysMemFn);
}

IOService *late_accel_probe(void *self, IOService *provider, SInt32 *score) {
    if (late_aux_killed() || !__atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE)) return nullptr;
    if (!provider || !provider->metaCast("IOPCIDevice")) return nullptr;
    if (gLate.classes[kClsAccelerator].parentSize != kIOGraphicsAccel2VerifiedParentSize ||
        !gLate.initConfigFn) {
        return nullptr;
    }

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

    gLate.initConfigFn(self);
    if (ops->populate_config(static_cast<uint8_t *>(self) + kIOAccelConfigOffset,
                             kIOAccelConfigSize) != 0) {
        drv->release();
        return nullptr;
    }

    LateAccelExtra *ae = accel_extra(self);
    if (ae->fDriver) ae->fDriver->release();
    ae->fDriver = drv;
    gLate.ops = ops;
    late_trace(GARNET_TR_PROBE_OK, static_cast<uint64_t>(ops->abi),
               static_cast<uint64_t>(ops->kext_build));

    using BaseProbeFn = IOService *(*)(void *, IOService *, SInt32 *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelProbe);
    return base ? reinterpret_cast<BaseProbeFn>(base)(self, provider, score) : nullptr;
}

bool late_accel_start(void *self, IOService *provider) {
    if (late_aux_killed() || !__atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE)) return false;
    LateAccelExtra *ae = accel_extra(self);
    if (!gLate.ops || !ae->fDriver || !provider || !provider->metaCast("IOPCIDevice") ||
        !garnetaccel::link_usable(gLate.ops)) {
        return false;
    }

    using BaseStartFn = bool (*)(void *, IOService *);
    using BaseStopFn  = void (*)(void *, IOService *);
    const uintptr_t baseStart = parent_slot_fn(kClsAccelerator, gLate.slots.accelStart);
    const bool familyOk = baseStart ? reinterpret_cast<BaseStartFn>(baseStart)(self, provider) : false;
    if (!familyOk) {
        late_trace(GARNET_TR_STARTED, 0u, reinterpret_cast<uintptr_t>(self));
        return false;
    }

    const int32_t preRc = gLate.ops->pre_register(gLate.ctx, self);
    late_trace(GARNET_TR_PRE_REGISTER, static_cast<uint64_t>(static_cast<uint32_t>(preRc)),
               reinterpret_cast<uintptr_t>(self));

    const garnetaccel::StartPlan plan = garnetaccel::start_plan(familyOk, preRc);
    if (plan.unwindFamily) {
        const uintptr_t baseStop = parent_slot_fn(kClsAccelerator, gLate.slots.accelStop);
        if (baseStop) reinterpret_cast<BaseStopFn>(baseStop)(self, provider);
        late_trace(GARNET_TR_STARTED, 0u, reinterpret_cast<uintptr_t>(self));
        return false;
    }
    if (!plan.registerService) {
        late_trace(GARNET_TR_STARTED, 0u, reinterpret_cast<uintptr_t>(self));
        return false;
    }

    IOService *svc = reinterpret_cast<IOService *>(self);
    uint32_t glArg = 1u;
    const bool glPresent = PE_parse_boot_argn("garnet-gl", &glArg, sizeof(glArg));
    if (garnetaccel::gl_enabled(glPresent, glArg)) {
        svc->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
    } else {
        svc->removeProperty("IOGLBundleName");
    }
    const char *iorepStatus = late_ioreport_killed()
        ? "disabled"
        : (gLate.ioreportAvailable ? "active" : "unavailable");
    svc->setProperty("Garnet,IOReport", iorepStatus);
    svc->setProperty("Garnet,DisplayPipeScanout", kOSBooleanTrue);

    svc->registerService();
    late_trace(GARNET_TR_STARTED, 1u, reinterpret_cast<uintptr_t>(self));
    return true;
}

void late_accel_free(void *self) {
    LateAccelExtra *ae = accel_extra(self);
    if (ae->fCtx) late_accel_teardown(self, nullptr);
    if (ae->fDriver) {
        ae->fDriver->release();
        ae->fDriver = nullptr;
    }
    using BaseFreeFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelFree);
    if (base) reinterpret_cast<BaseFreeFn>(base)(self);
}

void late_accel_populate_cfg(void *self, void *cfg) {
    const bool active = !late_aux_killed() && gLate.ops != nullptr && gLate.ops->populate_config != nullptr;
    const int rc = active ? gLate.ops->populate_config(static_cast<uint8_t *>(cfg), 0x90u) : -1;
    late_trace(GARNET_TR_POPULATE, static_cast<uint64_t>(static_cast<int64_t>(rc)), 0u);
    if (!garnetaccel::config_keep(active, rc)) {
        if (cfg) {
            static const char kFallbackName[] = "GarnetAccel";
            const char *name = kFallbackName;
            memcpy(cfg, &name, sizeof(name));
        }
        late_accel_teardown(self, nullptr);
    }
}

IOMemoryDescriptor *late_accel_stamp_mem(void *self, unsigned int *n) {
    if (n) *n = 0u;
    IOMemoryDescriptor *md = accel_extra(self)->fStampMD;
    late_trace(GARNET_TR_STAMP, reinterpret_cast<uintptr_t>(md), 0u);
    return late_aux_killed() ? nullptr : md;
}

OSObject *late_accel_new_em(void *) {
    return late_aux_killed() ? nullptr : alloc_leaf(kClsEventMachine);
}

OSObject *late_accel_new_user_task(void *self) {
    if (late_aux_killed()) return nullptr;
    OSObject *t = alloc_leaf(kClsTask);
    if (!t || !late_task_setup(t, self, 0u)) {
        if (t) t->release();
        return nullptr;
    }
    return t;
}

OSObject *late_accel_new_kern_task(void *self) {
    if (late_aux_killed()) return nullptr;
    OSObject *t = alloc_leaf(kClsTask);
    if (!t || !late_task_setup(t, self, 1u)) {
        if (t) t->release();
        return nullptr;
    }
    return t;
}

OSObject *late_accel_new_disp_machine(void *) {
    late_trace(GARNET_TR_DISPLAY, 0u, 0u);
    return late_aux_killed() ? nullptr : alloc_leaf(kClsDisplayMachine);
}

void *late_accel_new_disp_pipe(void *self) {
    const bool dispOn = !late_aux_killed() && garnetaccel::disp_enabled(gLate.ops);
    OSObject *ours = dispOn ? alloc_leaf(kClsDisplayPipe) : nullptr;
    if (garnetaccel::pipe_choice(dispOn, ours != nullptr) == garnetaccel::kPipeOurs) {
        late_trace(GARNET_TR_DISPPIPE, reinterpret_cast<uintptr_t>(ours), 1u);
        return ours;
    }
    if (ours) ours->release();
    using BaseFn = void *(*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelNewDisplayPipe);
    void *fam = base ? reinterpret_cast<BaseFn>(base)(self) : nullptr;
    late_trace(GARNET_TR_DISPPIPE, reinterpret_cast<uintptr_t>(fam), 0u);
    return fam;
}

void *late_accel_new_shared_uc(void *self) {
    const bool ok = !late_aux_killed() && gLate.ops != nullptr;
    const uint32_t mask = ok ? late_factory_mask() : 0u;
    late_trace(GARNET_TR_FACTORY, GARNET_FACT_SHAREDUC, mask);
    if (garnetaccel::factory_allowed(ok, mask, GARNET_FACT_SHAREDUC)) {
        if (OSObject *uc = alloc_leaf(kClsSharedUC)) return uc;
    }
    using BaseFn = void *(*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelNewSharedUC);
    return base ? reinterpret_cast<BaseFn>(base)(self) : nullptr;
}

void *late_accel_new_cmd_queue(void *self) {
    const bool ok = !late_aux_killed() && gLate.ops != nullptr;
    const uint32_t mask = ok ? late_factory_mask() : 0u;
    late_trace(GARNET_TR_FACTORY, GARNET_FACT_CMDQUEUE, mask);
    if (garnetaccel::factory_allowed(ok, mask, GARNET_FACT_CMDQUEUE)) {
        if (OSObject *q = alloc_leaf(kClsCommandQueue)) return q;
    }
    using BaseFn = void *(*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelNewCommandQueue);
    return base ? reinterpret_cast<BaseFn>(base)(self) : nullptr;
}

void *late_accel_new_statistics(void *self) {
    const bool telemOn = !late_aux_killed() &&
                         (garnetaccel::telemetry_v2_enabled(gLate.ops) ||
                          garnetaccel::telemetry_enabled(gLate.ops));
    OSObject *st = telemOn ? alloc_leaf(kClsStatistics) : nullptr;
    if (garnetaccel::stats_choice(telemOn, st != nullptr) == garnetaccel::kStatsOurs) {
        return st;
    }
    if (st) st->release();
    using BaseFn = void *(*)(void *);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelNewStatistics);
    return base ? reinterpret_cast<BaseFn>(base)(self) : nullptr;
}

OSObject *late_accel_factory_opt(uint32_t factBit, uint32_t clsIdx) {
    const bool ok = !late_aux_killed() && gLate.ops != nullptr;
    const uint32_t mask = ok ? late_factory_mask() : 0u;
    late_trace(GARNET_TR_FACTORY, factBit, mask);
    return garnetaccel::factory_allowed(ok, mask, factBit) ? alloc_leaf(clsIdx) : nullptr;
}

OSObject *late_accel_new_sys_mem(void *)  { return late_accel_factory_opt(GARNET_FACT_SYSMEMORY, kClsSysMemory); }
OSObject *late_accel_new_vid_mem(void *)  { return late_accel_factory_opt(GARNET_FACT_VIDMEMORY, kClsVidMemory); }
OSObject *late_accel_new_resource(void *) { return late_accel_factory_opt(GARNET_FACT_RESOURCE, kClsResource); }
OSObject *late_accel_new_mem_map(void *)  { return late_accel_factory_opt(GARNET_FACT_MEMORYMAP, kClsMemoryMap); }
OSObject *late_accel_new_2d_ctx(void *)   { return late_accel_factory_opt(GARNET_FACT_CTX2D, kCls2DContext); }

void *late_accel_new_gl_ctx(void *)    { late_trace(GARNET_TR_STUB, 324u, 0u); return nullptr; }
void *late_accel_new_cl_ctx(void *)    { late_trace(GARNET_TR_STUB, 325u, 0u); return nullptr; }
void *late_accel_new_surface(void *)   { late_trace(GARNET_TR_STUB, 326u, 0u); return nullptr; }
void *late_accel_new_video_ctx(void *) { late_trace(GARNET_TR_STUB, 328u, 0u); return nullptr; }

IOReturn late_accel_new_uc4(void *self, task_t owningTask, void *securityID,
                            UInt32 type, IOUserClient **handler) {
    LateAccelExtra *ae = accel_extra(self);
    const garnetaccel::NucPlan plan = garnetaccel::nuc_plan(
        type,
        !late_aux_killed(),
        __atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE),
        gLate.ops,
        ae->fCtx != nullptr);

    if (plan == garnetaccel::kNucFamily) {
        using BaseFn = IOReturn (*)(void *, task_t, void *, UInt32, IOUserClient **);
        const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelNewUC4);
        return base ? reinterpret_cast<BaseFn>(base)(self, owningTask, securityID, type, handler)
                    : kIOReturnUnsupported;
    }
    if (plan == garnetaccel::kNucUnsupported) {
        late_trace(GARNET_TR_NATIVE_OPEN, static_cast<uint32_t>(kIOReturnUnsupported), 0u);
        return kIOReturnUnsupported;
    }
    if (!handler) return kIOReturnBadArgument;

    *handler = nullptr;
    IOUserClient *uc = nullptr;
    int32_t rc = kIOReturnUnsupported;
    IOService *accelSvc = reinterpret_cast<IOService *>(self);
    if (garnetaccel::submitter_enabled(gLate.ops)) {
        rc = late_sub_open_for_accel(accelSvc, owningTask, securityID, type, &uc);
    } else {
        void *rawUc = nullptr;
        rc = gLate.ops->native_open(ae->fCtx, accelSvc, owningTask, securityID, type, &rawUc);
        uc = static_cast<IOUserClient *>(rawUc);
    }

    const int32_t outRc = garnetaccel::nuc_result(rc, uc != nullptr);
    if (outRc != garnetaccel::kIoSuccess && uc) {
        uc->release();
        uc = nullptr;
    }
    *handler = uc;
    late_trace(GARNET_TR_NATIVE_OPEN, static_cast<uint32_t>(outRc), reinterpret_cast<uintptr_t>(uc));
    return static_cast<IOReturn>(outRc);
}

IOReturn late_accel_new_uc5(void *self, task_t owningTask, void *securityID,
                            UInt32 type, OSDictionary *properties, IOUserClient **handler) {
    if (type == GARNET_METAL_UC_GARNETN) {
        return late_accel_new_uc4(self, owningTask, securityID, type, handler);
    }
    using BaseFn = IOReturn (*)(void *, task_t, void *, UInt32, OSDictionary *, IOUserClient **);
    const uintptr_t base = parent_slot_fn(kClsAccelerator, gLate.slots.accelNewUC5);
    return base ? reinterpret_cast<BaseFn>(base)(self, owningTask, securityID, type, properties, handler)
                : kIOReturnUnsupported;
}

// ---- GarnetEventMachine ([1]) ----

bool late_em_init(void *self, OSObject *accelObj, unsigned int a, int b) {
    if (late_aux_killed()) return false;
    using BaseInitFn = bool (*)(void *, OSObject *, unsigned int, int);
    const uintptr_t base = parent_slot_fn(kClsEventMachine, gLate.slots.emInit);
    const bool superOk = base ? reinterpret_cast<BaseInitFn>(base)(self, accelObj, a, b) : false;

    const OSMetaClass *accMeta = gLate.classes[kClsAccelerator].leafMeta;
    OSObject *ga = (accelObj && accMeta)
        ? reinterpret_cast<OSObject *>(OSMetaClassBase::safeMetaCast(accelObj, accMeta))
        : nullptr;
    volatile uint32_t *stamp = ga ? accel_extra(ga)->fStampVA : nullptr;

    const garnetaccel::EmInitPlan plan = garnetaccel::em_init_plan(superOk, stamp != nullptr);
    late_trace(GARNET_TR_EM_INIT, plan.ok ? 1u : 0u, reinterpret_cast<uintptr_t>(stamp));
    if (!plan.ok) return false;

    using SetStampFn = void (*)(void *, volatile uint32_t *);
    const uintptr_t setStamp = parent_slot_fn(kClsEventMachine, gLate.slots.emSetStampBase);
    if (!setStamp) return false;
    reinterpret_cast<SetStampFn>(setStamp)(self, stamp);
    return true;
}

uint64_t late_em_event_timeout(void *self, int ch) {
    if (!late_aux_killed()) {
        uint64_t args[1] = { static_cast<uint64_t>(ch) };
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_EVENTMACHINE, 68u, self, args, 1u, &rv)) return rv;
    }
    using BaseFn = uint64_t (*)(void *, int);
    const uintptr_t base = parent_slot_fn(kClsEventMachine, gLate.slots.emEventTimeout);
    return base ? reinterpret_cast<BaseFn>(base)(self, ch) : 0u;
}

void late_em_enable_irq(void *self, int ch) {
    if (late_aux_killed()) return;
    uint64_t args[1] = { static_cast<uint64_t>(ch) };
    uint64_t rv = 0u;
    (void)late_vhook(GARNET_VC_EVENTMACHINE, 72u, self, args, 1u, &rv);
}

void late_em_disable_irq(void *self, int ch) {
    if (late_aux_killed()) return;
    uint64_t args[1] = { static_cast<uint64_t>(ch) };
    uint64_t rv = 0u;
    (void)late_vhook(GARNET_VC_EVENTMACHINE, 73u, self, args, 1u, &rv);
}

void late_em_write_stamp(void *self, int ch, void *cmdRec, unsigned int v) {
    if (late_aux_killed()) return;
    uint64_t args[3] = {
        static_cast<uint64_t>(ch),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(cmdRec)),
        static_cast<uint64_t>(v),
    };
    uint64_t rv = 0u;
    (void)late_vhook(GARNET_VC_EVENTMACHINE, 84u, self, args, 3u, &rv);
}

void late_em_prepare_barrier(void *self, void *barRec) {
    if (late_aux_killed()) return;
    uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(barRec)) };
    uint64_t rv = 0u;
    (void)late_vhook(GARNET_VC_EVENTMACHINE, 85u, self, args, 1u, &rv);
}

bool late_em_complete_barrier(void *self, void *barRec) {
    if (late_aux_killed()) return true;
    uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(barRec)) };
    uint64_t rv = 0u;
    if (late_vhook(GARNET_VC_EVENTMACHINE, 86u, self, args, 1u, &rv)) {
        return static_cast<bool>(rv);
    }
    return true;
}

void late_em_write_barrier_elem(void *self, void *barRec, int ch, unsigned int v) {
    if (late_aux_killed()) return;
    uint64_t args[3] = {
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(barRec)),
        static_cast<uint64_t>(ch),
        static_cast<uint64_t>(v),
    };
    uint64_t rv = 0u;
    (void)late_vhook(GARNET_VC_EVENTMACHINE, 87u, self, args, 3u, &rv);
}

// ---- GarnetDisplayMachine ([3]), GarnetMemoryMap ([5]), GarnetVidMemory ([6]),
//      GarnetResource ([7]), Garnet2DContext ([8]), GarnetSharedUserClient ([9]),
//      GarnetCommandQueue ([10]), GarnetDisplayPipe ([11]), GarnetStatistics ([12]) ----

bool late_dm_will_change(void *) {
    const uint64_t epoch = garnetaccel::dm_on_mode_will_change(&gLate.dmLifecycle);
    if (!late_aux_killed() && gLate.ctx && garnetaccel::lifecycle_enabled(gLate.ops)) {
        gLate.ops->notify_lifecycle(gLate.ctx, GARNET_LIFECYCLE_MODE_WILL_CHG, epoch, 0ull);
    }
    return true;
}

bool late_dm_did_change(void *) {
    const uint64_t epoch = garnetaccel::dm_on_mode_did_change(&gLate.dmLifecycle);
    if (!late_aux_killed() && gLate.ctx && garnetaccel::lifecycle_enabled(gLate.ops)) {
        gLate.ops->notify_lifecycle(gLate.ctx, GARNET_LIFECYCLE_MODE_DID_CHG, epoch, 0ull);
    }
    return true;
}

bool late_mm_dispatch(uint32_t op, void *self) {
    const bool ok = !late_aux_killed() && gLate.ops != nullptr && gLate.ctx != nullptr;
    const bool haveHook = ok && gLate.ops->mm_hook != nullptr;
    const int rc = haveHook ? gLate.ops->mm_hook(gLate.ctx, op, self) : -1;
    late_trace(GARNET_TR_MM, op, static_cast<uint64_t>(static_cast<int64_t>(rc)));
    return garnetaccel::mm_result(ok, haveHook, rc);
}

void late_mm_free(void *self) {
    (void)late_mm_dispatch(GARNET_MM_FREE, self);
    using BaseFreeFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsMemoryMap, gLate.slots.mmFree);
    if (base) reinterpret_cast<BaseFreeFn>(base)(self);
}

bool late_mm_commit(void *self)  { return late_mm_dispatch(GARNET_MM_COMMIT, self); }
bool late_mm_release(void *self) { return late_mm_dispatch(GARNET_MM_RELEASE, self); }
bool late_mm_update(void *self)  { return late_mm_dispatch(GARNET_MM_UPDATE, self); }

void late_vidmem_free(void *self) {
    if (!late_aux_killed()) {
        uint64_t rv = 0u;
        (void)late_vhook(GARNET_VC_VIDMEMORY, 18u, self, nullptr, 0u, &rv);
    }
    using BaseFreeFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsVidMemory, gLate.slots.vmFree);
    if (base) reinterpret_cast<BaseFreeFn>(base)(self);
}

IOReturn late_vidmem_set_purgeable(void *self, unsigned int state, unsigned int *oldState) {
    using BaseFn = IOReturn (*)(void *, unsigned int, unsigned int *);
    const uintptr_t base = parent_slot_fn(kClsVidMemory, gLate.slots.vmSetPurgeable);
    if (!late_aux_killed() && self && gLate.ctx && garnetaccel::purgeable_enabled(gLate.ops)) {
        uint32_t garnetReq = GARNET_PURGE_NONVOLATILE;
        if (garnetaccel::apple_to_garnet_purge_state(state, garnetReq)) {
            void *resPtr = nullptr;
            memcpy(&resPtr, static_cast<const uint8_t *>(self) + garnetaccel::kVidMemResourceOffset,
                   sizeof(resPtr));
            if (resPtr) {
                uint32_t garnetOld = GARNET_PURGE_NONVOLATILE;
                const int32_t rc = gLate.ops->set_resource_purgeable(gLate.ctx, resPtr, garnetReq, &garnetOld);
                if (rc == kIOReturnBusy) {
                    if (oldState) *oldState = garnetaccel::garnet_to_apple_purge_state(garnetOld);
                    return kIOReturnBusy;
                }
                if (rc == kIOReturnSuccess) {
                    unsigned int baseOld = garnetaccel::kApplePurgeNonVolatile;
                    if (base) (void)reinterpret_cast<BaseFn>(base)(self, state, &baseOld);
                    if (oldState) *oldState = garnetaccel::garnet_to_apple_purge_state(garnetOld);
                    return kIOReturnSuccess;
                }
            }
        }
    }
    return base ? reinterpret_cast<BaseFn>(base)(self, state, oldState) : kIOReturnUnsupported;
}

uint64_t late_vidmem_phys_seg(void *self, unsigned long long off, unsigned long long *len) {
    if (late_aux_killed()) return 0u;
    uint64_t args[2] = { static_cast<uint64_t>(off), static_cast<uint64_t>(reinterpret_cast<uintptr_t>(len)) };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_VIDMEMORY, 43u, self, args, 2u, &rv) ? rv : 0u;
}

uint64_t late_vidmem_alloc(void *self) {
    if (late_aux_killed()) return 0u;
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_VIDMEMORY, 61u, self, nullptr, 0u, &rv) ? rv : 0u;
}

uint64_t late_vidmem_dealloc(void *self) {
    if (late_aux_killed()) return 0u;
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_VIDMEMORY, 62u, self, nullptr, 0u, &rv) ? rv : 0u;
}

void late_res_free(void *self) {
    if (!late_aux_killed()) {
        uint64_t rv = 0u;
        (void)late_vhook(GARNET_VC_RESOURCE, 18u, self, nullptr, 0u, &rv);
    }
    using BaseFreeFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsResource, gLate.slots.resFree);
    if (base) reinterpret_cast<BaseFreeFn>(base)(self);
}

uint64_t late_res_initialize(void *self, void *args, unsigned long long argsSize) {
    using BaseInitFn = uint64_t (*)(void *, void *, unsigned long long);
    const uintptr_t base = parent_slot_fn(kClsResource, gLate.slots.resInitialize);
    const uint64_t parentRet = base ? reinterpret_cast<BaseInitFn>(base)(self, args, argsSize) : 0ull;
    if (!late_aux_killed() && (parentRet & 0xFFu) != 0u) {
        uint64_t hargs[3] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(args)),
            static_cast<uint64_t>(argsSize),
            parentRet,
        };
        uint64_t rv = 0u;
        (void)late_vhook(GARNET_VC_RESOURCE, 40u, self, hargs, 3u, &rv);
    }
    return parentRet;
}

uint64_t late_res_prepare(void *self) {
    using BaseFn = uint64_t (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsResource, gLate.slots.resPrepare);
    const uint64_t parentRet = base ? reinterpret_cast<BaseFn>(base)(self) : 0u;
    if (!late_aux_killed()) {
        uint64_t hargs[1] = { parentRet };
        uint64_t rv = 0u;
        (void)late_vhook(GARNET_VC_RESOURCE, 46u, self, hargs, 1u, &rv);
    }
    return parentRet;
}

uint64_t late_res_complete(void *self) {
    if (!late_aux_killed()) {
        uint64_t rv = 0u;
        (void)late_vhook(GARNET_VC_RESOURCE, 47u, self, nullptr, 0u, &rv);
    }
    using BaseFn = uint64_t (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsResource, gLate.slots.resComplete);
    return base ? reinterpret_cast<BaseFn>(base)(self) : 0u;
}

uint64_t late_res_pageon(void *self, void *ev, bool a1, unsigned long long a2) {
    if (!late_aux_killed()) {
        uint64_t hargs[3] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ev)),
            static_cast<uint64_t>(a1),
            static_cast<uint64_t>(a2),
        };
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_RESOURCE, 55u, self, hargs, 3u, &rv)) return rv;
    }
    using BaseFn = uint64_t (*)(void *, void *, bool, unsigned long long);
    const uintptr_t base = parent_slot_fn(kClsResource, gLate.slots.resPageon);
    return base ? reinterpret_cast<BaseFn>(base)(self, ev, a1, a2) : 0u;
}

uint64_t late_res_pageoff(void *self, void *ev, bool a1, bool *a2, unsigned long long a3) {
    if (!late_aux_killed()) {
        uint64_t hargs[4] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ev)),
            static_cast<uint64_t>(a1),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a2)),
            static_cast<uint64_t>(a3),
        };
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_RESOURCE, 57u, self, hargs, 4u, &rv)) return rv;
    }
    using BaseFn = uint64_t (*)(void *, void *, bool, bool *, unsigned long long);
    const uintptr_t base = parent_slot_fn(kClsResource, gLate.slots.resPageoff);
    return base ? reinterpret_cast<BaseFn>(base)(self, ev, a1, a2, a3) : 0u;
}

uint64_t late_res_rebuild_paging(void *self) {
    if (late_aux_killed()) return 0u;
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 58u, self, nullptr, 0u, &rv) ? rv : 0u;
}

uint64_t late_res_level_off(void *self, unsigned char a0, unsigned char a1, int *a2) {
    if (late_aux_killed()) return 0u;
    uint64_t args[3] = { a0, a1, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a2)) };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 60u, self, args, 3u, &rv) ? rv : 0u;
}

uint64_t late_res_backing_off(void *self, unsigned char a0, unsigned char a1, int *a2) {
    if (late_aux_killed()) return 0u;
    uint64_t args[3] = { a0, a1, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a2)) };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 61u, self, args, 3u, &rv) ? rv : 0u;
}

uint64_t late_res_calc_iosurf_vram(void *self, unsigned long long *a0, unsigned long long *a1) {
    if (late_aux_killed()) return 0u;
    uint64_t args[2] = {
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a1)),
    };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 62u, self, args, 2u, &rv) ? rv : 0u;
}

uint64_t late_res_add_aper(void *self) {
    if (late_aux_killed()) return 0u;
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 63u, self, nullptr, 0u, &rv) ? rv : 0u;
}

uint64_t late_res_rem_aper(void *self) {
    if (late_aux_killed()) return 0u;
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 64u, self, nullptr, 0u, &rv) ? rv : 0u;
}

uint64_t late_res_aper_md(void *self, unsigned long long *a0) {
    if (late_aux_killed()) return 0u;
    uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0)) };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_RESOURCE, 65u, self, args, 1u, &rv) ? rv : 0u;
}

uint64_t late_ctx2d_blit_copy(void *self, void *ev, void *src, void *dst, void *rects, unsigned int n) {
    if (late_aux_killed()) return 0u;
    uint64_t args[5] = {
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ev)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(src)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dst)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rects)),
        static_cast<uint64_t>(n),
    };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_CTX2D, 360u, self, args, 5u, &rv) ? rv : 0u;
}

uint64_t late_ctx2d_blit_fill(void *self, void *ev, unsigned int color, void *dst, void *rects, unsigned int n) {
    if (late_aux_killed()) return 0u;
    uint64_t args[5] = {
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ev)),
        static_cast<uint64_t>(color),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(dst)),
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rects)),
        static_cast<uint64_t>(n),
    };
    uint64_t rv = 0u;
    return late_vhook(GARNET_VC_CTX2D, 361u, self, args, 5u, &rv) ? rv : 0u;
}

IOReturn late_shareduc_ext_method(void *self, uint32_t sel, IOExternalMethodArguments *args,
                                  IOExternalMethodDispatch *disp, OSObject *tgt, void *ref) {
    if (!late_aux_killed()) {
        uint64_t hargs[5] = {
            static_cast<uint64_t>(sel),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(args)),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(disp)),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tgt)),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ref)),
        };
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_SHAREDUC, 266u, self, hargs, 5u, &rv)) {
            return static_cast<IOReturn>(rv);
        }
    }
    using BaseFn = IOReturn (*)(void *, uint32_t, IOExternalMethodArguments *,
                                IOExternalMethodDispatch *, OSObject *, void *);
    const uintptr_t base = parent_slot_fn(kClsSharedUC, gLate.slots.sharedUcExtMethod);
    return base ? reinterpret_cast<BaseFn>(base)(self, sel, args, disp, tgt, ref) : kIOReturnUnsupported;
}

template <uint32_t CanonicalSlot, uint16_t AccelResolvedSlots::*SlotMember>
uint64_t late_cmdq_tramp0(const void *self) {
    if (!late_aux_killed()) {
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_CMDQUEUE, CanonicalSlot, const_cast<void *>(self), nullptr, 0u, &rv)) {
            return rv;
        }
    }
    using BaseFn = uint64_t (*)(const void *);
    const uintptr_t base = parent_slot_fn(kClsCommandQueue, gLate.slots.*SlotMember);
    return base ? reinterpret_cast<BaseFn>(base)(self) : 0u;
}

uint64_t late_cmdq_affected_by_reset(void *self, bool a0, unsigned int a1) {
    if (!late_aux_killed()) {
        uint64_t args[2] = { static_cast<uint64_t>(a0), static_cast<uint64_t>(a1) };
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_CMDQUEUE, 303u, self, args, 2u, &rv)) return rv;
    }
    using BaseFn = uint64_t (*)(void *, bool, unsigned int);
    const uintptr_t base = parent_slot_fn(kClsCommandQueue, gLate.slots.cmdqAffectedByReset);
    return base ? reinterpret_cast<BaseFn>(base)(self, a0, a1) : 0u;
}

template <uint32_t CanonicalSlot, uint16_t AccelResolvedSlots::*SlotMember>
uint64_t late_cmdq_tramp3p(void *self, void *a0, const void *a1, const void *a2) {
    if (!late_aux_killed()) {
        uint64_t args[3] = {
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a0)),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a1)),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(a2)),
        };
        uint64_t rv = 0u;
        if (late_vhook(GARNET_VC_CMDQUEUE, CanonicalSlot, self, args, 3u, &rv)) return rv;
    }
    using BaseFn = uint64_t (*)(void *, void *, const void *, const void *);
    const uintptr_t base = parent_slot_fn(kClsCommandQueue, gLate.slots.*SlotMember);
    return base ? reinterpret_cast<BaseFn>(base)(self, a0, a1, a2) : 0u;
}

void *late_pipe_init_fb_res(void *self, unsigned int idx, void *res) {
    if (!late_aux_killed()) {
        uint64_t args[2] = {
            static_cast<uint64_t>(idx),
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(res)),
        };
        uint64_t rv = 0u;
        if (late_disphook(GARNET_VC_DISPLAYPIPE, 267u, self, args, 2u, &rv)) {
            return reinterpret_cast<void *>(static_cast<uintptr_t>(rv));
        }
    }
    using BaseFn = void *(*)(void *, unsigned int, void *);
    const uintptr_t base = parent_slot_fn(kClsDisplayPipe, gLate.slots.pipeInitFbRes);
    return base ? reinterpret_cast<BaseFn>(base)(self, idx, res) : nullptr;
}

IOReturn late_pipe_validate_txn(void *self, void *txn) {
    if (!late_aux_killed()) {
        uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(txn)) };
        uint64_t rv = 0u;
        if (late_disphook(GARNET_VC_DISPLAYPIPE, 276u, self, args, 1u, &rv)) {
            return static_cast<IOReturn>(rv);
        }
    }
    using BaseFn = IOReturn (*)(void *, void *);
    const uintptr_t base = parent_slot_fn(kClsDisplayPipe, gLate.slots.pipeValidateTxn);
    return base ? reinterpret_cast<BaseFn>(base)(self, txn) : kIOReturnBadArgument;
}

void late_pipe_maybe_report_vrr_stamp(void *self) {
    if (!self || late_aux_killed() || !gLate.pipeReportVrrFn ||
        !gLate.ctx || !garnetaccel::vrr_stamp_enabled(gLate.ops)) {
        return;
    }
    const auto *raw = static_cast<const uint8_t *>(self);
    const void *vrrBuf = nullptr;
    const void *vrrClient = nullptr;
    memcpy(&vrrBuf, raw + garnetaccel::kDisplayPipeVrrBufOffset, sizeof(vrrBuf));
    memcpy(&vrrClient, raw + garnetaccel::kDisplayPipeVrrClientOffset, sizeof(vrrClient));
    if (!vrrBuf || !vrrClient) return;

    GarnetVrrStampSnapshot snap {};
    if (gLate.ops->get_vrr_stamp_info(gLate.ctx, self, &snap) != 0) return;
    LateDisplayPipeExtra *pe = pipe_extra(self);
    const uint64_t prevNs = __atomic_load_n(&pe->fLastVrrStampNs, __ATOMIC_ACQUIRE);
    garnetaccel::VrrStampWire wire {};
    if (!garnetaccel::pack_vrr_stamp_wire(&snap, prevNs, &wire)) return;
    __atomic_store_n(&pe->fLastVrrStampNs, wire.lastVblNs, __ATOMIC_RELEASE);
    gLate.pipeReportVrrFn(self, &wire);
}

uint64_t late_pipe_perform_txn(void *self, void *txn) {
    if (!late_aux_killed()) {
        uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(txn)) };
        uint64_t rv = 0u;
        if (late_disphook(GARNET_VC_DISPLAYPIPE, 277u, self, args, 1u, &rv)) {
            late_pipe_maybe_report_vrr_stamp(self);
            return rv;
        }
    }
    using BaseFn = uint64_t (*)(void *, void *);
    const uintptr_t base = parent_slot_fn(kClsDisplayPipe, gLate.slots.pipePerformTxn);
    return base ? reinterpret_cast<BaseFn>(base)(self, txn) : 0u;
}

IOReturn late_pipe_triage(void *self, char **buf, unsigned long long *rem) {
    using BaseFn = IOReturn (*)(void *, char **, unsigned long long *);
    const uintptr_t base = parent_slot_fn(kClsDisplayPipe, gLate.slots.pipeTriage);
    const IOReturn rc = base ? reinterpret_cast<BaseFn>(base)(self, buf, rem) : kIOReturnSuccess;
    if (rc == kIOReturnSuccess && !late_aux_killed() && gLate.ctx &&
        garnetaccel::display_triage_enabled(gLate.ops) && buf && *buf && rem && *rem > 1ull) {
        char triageText[320] {};
        uint32_t outLen = 0u;
        if (gLate.ops->get_display_triage(gLate.ctx, self, triageText, sizeof(triageText), &outLen) == 0 &&
            outLen > 0u) {
            uint64_t rem64 = static_cast<uint64_t>(*rem);
            (void)garnetaccel::triage_append_line(buf, &rem64, triageText);
            *rem = static_cast<unsigned long long>(rem64);
        }
    }
    return rc;
}

bool late_pipe_is_txn_complete(void *self, void *txn) {
    if (!late_aux_killed()) {
        uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(txn)) };
        uint64_t rv = 0u;
        if (late_disphook(GARNET_VC_DISPLAYPIPE, 278u, self, args, 1u, &rv)) {
            return static_cast<bool>(rv);
        }
    }
    using BaseFn = bool (*)(void *, void *);
    const uintptr_t base = parent_slot_fn(kClsDisplayPipe, gLate.slots.pipeIsTxnComplete);
    return base ? reinterpret_cast<BaseFn>(base)(self, txn) : false;
}

IOReturn late_pipe_submit_txn(void *self, void *txn) {
    if (!late_aux_killed()) {
        uint64_t args[1] = { static_cast<uint64_t>(reinterpret_cast<uintptr_t>(txn)) };
        uint64_t rv = 0u;
        if (late_disphook(GARNET_VC_DISPLAYPIPE, 279u, self, args, 1u, &rv)) {
            return static_cast<IOReturn>(rv);
        }
    }
    using BaseFn = IOReturn (*)(void *, void *);
    const uintptr_t base = parent_slot_fn(kClsDisplayPipe, gLate.slots.pipeSubmitTxn);
    return base ? reinterpret_cast<BaseFn>(base)(self, txn) : kIOReturnUnsupported;
}

void late_dict_set_u64(OSDictionary *dict, const char *key, uint64_t value) {
    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(value), 64u);
    if (!num) return;
    dict->setObject(key, num);
    num->release();
}

void late_stats_write_perf(void *self, OSDictionary *dict, bool reset) {
    using BaseFn = void (*)(void *, OSDictionary *, bool);
    const uintptr_t base = parent_slot_fn(kClsStatistics, gLate.slots.statsWritePerf);
    if (base) reinterpret_cast<BaseFn>(base)(self, dict, reset);

    if (late_aux_killed() || !dict || !gLate.ops || !gLate.ctx) return;

    if (garnetaccel::telemetry_v2_enabled(gLate.ops)) {
        GarnetTelemetryV2 t {};
        if (gLate.ops->get_telemetry_v2(gLate.ctx, &t) == 0 && t.valid_mask != 0u) {
            if (t.valid_mask & GARNET_TELEM2_DEVICE_UTIL) late_dict_set_u64(dict, "Device Utilization %", t.device_util_pct);
            if (t.valid_mask & GARNET_TELEM2_GPU_ACTIVITY) late_dict_set_u64(dict, "GPU Activity(%)", t.gpu_activity_pct);
            if (t.valid_mask & GARNET_TELEM2_CORE_CLOCK) late_dict_set_u64(dict, "Core Clock(MHz)", t.core_clock_mhz);
            if (t.valid_mask & GARNET_TELEM2_MEM_CLOCK) late_dict_set_u64(dict, "Memory Clock(MHz)", t.mem_clock_mhz);
            if (t.valid_mask & GARNET_TELEM2_TEMP) late_dict_set_u64(dict, "Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t.temp_c)));
            if (t.valid_mask & GARNET_TELEM2_TOTAL_POWER) late_dict_set_u64(dict, "Total Power(W)", t.total_power_w);
            if (t.valid_mask & GARNET_TELEM2_FAN_RPM) late_dict_set_u64(dict, "Fan Speed(RPM)", t.fan_rpm);
            if (t.valid_mask & GARNET_TELEM2_FAN_PCT) late_dict_set_u64(dict, "Fan Speed(%)", t.fan_pct);
            if (t.valid_mask & GARNET_TELEM2_VRAM_FREE) late_dict_set_u64(dict, "vramFreeBytes", t.vram_free_bytes);
            if (t.valid_mask & GARNET_TELEM2_VRAM_USED) {
                late_dict_set_u64(dict, "vramUsedBytes", t.vram_used_bytes);
                late_dict_set_u64(dict, "inUseVidMemoryBytes", t.vram_used_bytes);
            }
            if ((t.valid_mask & (GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED)) ==
                (GARNET_TELEM2_VRAM_FREE | GARNET_TELEM2_VRAM_USED)) {
                late_dict_set_u64(dict, "vramTotalBytes", t.vram_used_bytes + t.vram_free_bytes);
            }
            if (t.valid_mask & GARNET_TELEM2_SYS_USED) {
                late_dict_set_u64(dict, "inUseSysMemoryBytes", t.sys_used_bytes);
                late_dict_set_u64(dict, "inUseSystemMemory", t.sys_used_bytes);
            }
        }
        if (garnetaccel::telemetry_v3_enabled(gLate.ops)) {
            GarnetTelemetryV3 t3 {};
            if (gLate.ops->get_telemetry_v3(gLate.ctx, &t3) == 0 && t3.valid_mask != 0u) {
                if (t3.valid_mask & GARNET_TELEM3_HOTSPOT_TEMP)
                    late_dict_set_u64(dict, "Hotspot Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t3.hotspot_temp_c)));
                if (t3.valid_mask & GARNET_TELEM3_VRAM_TEMP)
                    late_dict_set_u64(dict, "VRAM Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t3.vram_temp_c)));
                if (t3.valid_mask & GARNET_TELEM3_VR_TEMP)
                    late_dict_set_u64(dict, "VR Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(t3.vr_temp_c)));
                if (t3.valid_mask & GARNET_TELEM3_SOCKET_POWER)
                    late_dict_set_u64(dict, "Socket Power(W)", t3.socket_power_w);
                if (t3.valid_mask & GARNET_TELEM3_VCN_ACTIVITY)
                    late_dict_set_u64(dict, "VCN Activity(%)", t3.vcn_activity_pct);
                if (t3.valid_mask & GARNET_TELEM3_UCLK_ACTIVITY)
                    late_dict_set_u64(dict, "UCLK Activity(%)", t3.uclk_activity_pct);
                if (t3.valid_mask & GARNET_TELEM3_FCLK)
                    late_dict_set_u64(dict, "FCLK(MHz)", t3.fclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_SOCCLK)
                    late_dict_set_u64(dict, "SOCCLK(MHz)", t3.socclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_DCLK)
                    late_dict_set_u64(dict, "DCLK(MHz)", t3.dclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_VCLK)
                    late_dict_set_u64(dict, "VCLK(MHz)", t3.vclk_mhz);
                if (t3.valid_mask & GARNET_TELEM3_PCIE_LINK) {
                    late_dict_set_u64(dict, "PCIe Gen", t3.pcie_gen);
                    late_dict_set_u64(dict, "PCIe Width", t3.pcie_width);
                }
                if (t3.valid_mask & GARNET_TELEM3_VRAM_LARGEST_FREE)
                    late_dict_set_u64(dict, "vramLargestFreeBytes", t3.vram_largest_free_bytes);
                if (t3.valid_mask & GARNET_TELEM3_GFX_VOLTAGE)
                    late_dict_set_u64(dict, "Core Voltage(mV)", t3.gfx_voltage_mv);
            }
        }
        return;
    }

    if (garnetaccel::telemetry_enabled(gLate.ops)) {
        int32_t tempC = 0;
        uint32_t fanRpm = 0u;
        uint32_t valid = 0u;
        if (gLate.ops->get_telemetry(gLate.ctx, &tempC, &fanRpm, &valid) == 0 && valid != 0u) {
            if (valid & GARNET_TELEM_TEMP) late_dict_set_u64(dict, "Temperature(C)", static_cast<uint64_t>(static_cast<int64_t>(tempC)));
            if (valid & GARNET_TELEM_FAN) late_dict_set_u64(dict, "Fan Speed(RPM)", fanRpm);
        }
    }
}

void late_stats_setup_channels(void *self) {
    using BaseFn = void (*)(void *);
    const uintptr_t base = parent_slot_fn(kClsStatistics, gLate.slots.statsSetupChannels);
    if (base) reinterpret_cast<BaseFn>(base)(self);

    if (!self) return;
    LateStatsExtra *se = stats_extra(self);
    garnetaccel::stats_report_state_init(&se->fReportState);
    if (late_ioreport_killed() || !gLate.ioreportAvailable ||
        !gLate.statsAddChannelFn || !gLate.statsSetChannelValFn) {
        return;
    }

    garnetaccel::stats_register_all_channels(&se->fReportState, self, gLate.statsAddChannelFn);
}

IOReturn late_stats_configure_report(void *self, IOReportChannelList *channels,
                                     IOReportConfigureAction action,
                                     void *result, void *destination) {
    if (!late_ioreport_killed() && gLate.ioreportAvailable && self && channels) {
        LateStatsExtra *se = stats_extra(self);
        if (__atomic_load_n(&se->fReportState.channelsReady, __ATOMIC_ACQUIRE) != 0u) {
            const uint32_t n = (channels->nchannels > garnetaccel::kMaxConfigureChannels)
                ? garnetaccel::kMaxConfigureChannels
                : channels->nchannels;
            for (uint32_t i = 0u; i < n; ++i) {
                garnetaccel::stats_configure_channel(&se->fReportState,
                                                     static_cast<uint32_t>(action),
                                                     channels->channels[i].channel_id);
            }
        }
    }
    using BaseFn = IOReturn (*)(void *, IOReportChannelList *, IOReportConfigureAction, void *, void *);
    const uintptr_t base = parent_slot_fn(kClsStatistics, gLate.slots.statsConfigureReport);
    return base ? reinterpret_cast<BaseFn>(base)(self, channels, action, result, destination)
                : kIOReturnSuccess;
}

IOReturn late_stats_update_report(void *self, IOReportChannelList *channels,
                                  IOReportUpdateAction action,
                                  void *result, void *destination) {
    if (!late_ioreport_killed() && gLate.ioreportAvailable && self &&
        action == kIOReportCopyChannelData &&
        gLate.statsSetChannelValFn && gLate.ops && gLate.ctx &&
        garnetaccel::telemetry_v2_enabled(gLate.ops)) {
        LateStatsExtra *se = stats_extra(self);
        if (__atomic_load_n(&se->fReportState.channelsReady, __ATOMIC_ACQUIRE) != 0u) {
            GarnetTelemetryV2 t2 {};
            const bool v2Ok = (gLate.ops->get_telemetry_v2(gLate.ctx, &t2) == 0 && t2.valid_mask != 0u);
            GarnetTelemetryV3 t3 {};
            const bool v3Ok = garnetaccel::telemetry_v3_enabled(gLate.ops) &&
                              (gLate.ops->get_telemetry_v3(gLate.ctx, &t3) == 0 && t3.valid_mask != 0u);

            const uint64_t nowNs = accel_lb_now_ns();
            garnetaccel::StatsChannelSample sample {};
            garnetaccel::stats_sample_step(&se->fReportState, nowNs,
                                           v2Ok ? &t2 : nullptr,
                                           v3Ok ? &t3 : nullptr,
                                           &sample);
            garnetaccel::stats_emit_sample(&sample, self, gLate.statsSetChannelValFn);
        }
    }
    using BaseFn = IOReturn (*)(void *, IOReportChannelList *, IOReportUpdateAction, void *, void *);
    const uintptr_t base = parent_slot_fn(kClsStatistics, gLate.slots.statsUpdateReport);
    return base ? reinterpret_cast<BaseFn>(base)(self, channels, action, result, destination)
                : kIOReturnSuccess;
}
