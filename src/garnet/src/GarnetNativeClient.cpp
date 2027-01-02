// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetNativeClient.cpp: IOAccelGarnetNativeClient implementing the 'GRNT'
// (ABI 1.16 + 1.17) user-client transport: open admission policy, route/role
// selector filtering, canonical APP selector remapping (30->3, 31->21, 39->27),
// declarative wire-shape enforcement for selectors 0..45, delegated
// IOAccelSubmitter2 support, and cache-coherent BAR0/GTT memory mapping.

#include "GarnetNativeClient.hpp"

#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSBoolean.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kauth.h>
#include <sys/proc.h>

#include "GarnetAccelLink.hpp"
#include "GarnetAppKey.h"
#include "GarnetDriver.hpp"
#include "amd/garnet_trace_ring.hpp"
#include "webkit_mmap_hook.hpp"
#include "amd/amdgpu_log.h"
#include "amd/garnet_multisession_pure.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_disp.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1c.h"
#include "dcn/dcn.hpp"

#define super IOUserClient

OSDefineMetaClassAndStructors(IOAccelGarnetNativeClient, IOUserClient)

namespace {

using namespace rdna4native::policy;

enum ClientRole : uint32_t {
    kRoleNone         = 0u,
    kRoleAdmin        = 1u,
    kRoleWindowServer = 2u,
    kRoleApp          = 3u,
    kRoleVideoHelper  = 4u,
};

volatile UInt32 gWsBootLatch = kLatchUnset;

// Post-close GPU-time cache keyed by client pointer (preserves final accumulated GPU time
// and last submission timestamp after closeSession() without extending GarnetNativeClient.hpp).
struct ClosedGpuTimeEntry {
    const IOAccelGarnetNativeClient *client;
    uint64_t                         lastSubAbs;
    uint64_t                         accumGpuNs;
};

IOLock            *gGpuTimeCacheLock = nullptr;
ClosedGpuTimeEntry gGpuTimeCache[amdgpu::kMaxSessions] {};

void ensure_gpu_time_cache_lock() {
    if (__atomic_load_n(&gGpuTimeCacheLock, __ATOMIC_ACQUIRE)) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, reinterpret_cast<void *volatile *>(&gGpuTimeCacheLock))) {
        IOLockFree(l);
    }
}

void gpu_time_cache_store(const IOAccelGarnetNativeClient *client, uint64_t lastSub, uint64_t accumNs) {
    ensure_gpu_time_cache_lock();
    if (!gGpuTimeCacheLock || !client) return;
    IOLockLock(gGpuTimeCacheLock);
    uint32_t freeIdx = amdgpu::kMaxSessions;
    for (uint32_t i = 0u; i < amdgpu::kMaxSessions; ++i) {
        if (gGpuTimeCache[i].client == client) {
            gGpuTimeCache[i].lastSubAbs = lastSub;
            gGpuTimeCache[i].accumGpuNs = accumNs;
            IOLockUnlock(gGpuTimeCacheLock);
            return;
        }
        if (freeIdx == amdgpu::kMaxSessions && gGpuTimeCache[i].client == nullptr) {
            freeIdx = i;
        }
    }
    if (freeIdx < amdgpu::kMaxSessions) {
        gGpuTimeCache[freeIdx].client     = client;
        gGpuTimeCache[freeIdx].lastSubAbs = lastSub;
        gGpuTimeCache[freeIdx].accumGpuNs = accumNs;
    }
    IOLockUnlock(gGpuTimeCacheLock);
}

bool gpu_time_cache_load(const IOAccelGarnetNativeClient *client, uint64_t *lastSub, uint64_t *accumNs) {
    if (!gGpuTimeCacheLock || !client) return false;
    IOLockLock(gGpuTimeCacheLock);
    for (uint32_t i = 0u; i < amdgpu::kMaxSessions; ++i) {
        if (gGpuTimeCache[i].client == client) {
            if (lastSub) *lastSub = gGpuTimeCache[i].lastSubAbs;
            if (accumNs) *accumNs = gGpuTimeCache[i].accumGpuNs;
            IOLockUnlock(gGpuTimeCacheLock);
            return true;
        }
    }
    IOLockUnlock(gGpuTimeCacheLock);
    return false;
}

void gpu_time_cache_erase(const IOAccelGarnetNativeClient *client) {
    if (!gGpuTimeCacheLock || !client) return;
    IOLockLock(gGpuTimeCacheLock);
    for (uint32_t i = 0u; i < amdgpu::kMaxSessions; ++i) {
        if (gGpuTimeCache[i].client == client) {
            gGpuTimeCache[i].client     = nullptr;
            gGpuTimeCache[i].lastSubAbs = 0ull;
            gGpuTimeCache[i].accumGpuNs = 0ull;
            break;
        }
    }
    IOLockUnlock(gGpuTimeCacheLock);
}

bool read_session_gpu_time_live(const amdgpu::N1cRef &ref, uint64_t *lastSubOut, uint64_t *accumNsOut) {
    amdgpu::Session *s = amdgpu::session_acquire(ref);
    if (!s) return false;
    const uint64_t lastSub = __atomic_load_n(&s->lastSubmittedAbsTime, __ATOMIC_ACQUIRE);
    const uint64_t accumNs = __atomic_load_n(&s->accumulatedGpuTimeNs, __ATOMIC_ACQUIRE);
    IOLockUnlock(s->lock);
    if (lastSubOut) *lastSubOut = lastSub;
    if (accumNsOut) *accumNsOut = accumNs;
    return true;
}

void ensure_ws_boot_latch() {
    if (__atomic_load_n(&gWsBootLatch, __ATOMIC_ACQUIRE) != kLatchUnset) return;
    uint32_t argVal = 0u;
    const bool present = PE_parse_boot_argn("garnet-metal-ws", &argVal, sizeof(argVal));
    (void)OSCompareAndSwap(kLatchUnset, latch_value(present, argVal), &gWsBootLatch);
}

bool classify_caller(task_t task, void *securityID, uint32_t route,
                     uint32_t *outRole, uint64_t *outAppKey) {
    (void)route;
    if (!outRole || !outAppKey) return false;
    *outRole = kRoleNone;
    *outAppKey = 0ull;

    ensure_ws_boot_latch();

    void *credTok = securityID ? securityID : static_cast<void *>(task);
    const bool isAdmin = (IOUserClient::clientHasPrivilege(credTok, kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
    const uint32_t uid = static_cast<uint32_t>(kauth_getuid());
    const bool appsEnabled = amdgpu::n1c_apps_enabled();

    char comm[MAXCOMLEN + 1] {};
    garnet_webkit::current_proc_name(comm, sizeof(comm));

    const bool wsBusy = rdna4native::g2::ws_already_open(
        appsEnabled, amdgpu::n1c_is_open(), amdgpu::n1c_ws_is_open());
    const OpenDecision baseDecision = open_decision(
        isAdmin, uid, latch_is_on(__atomic_load_n(&gWsBootLatch, __ATOMIC_ACQUIRE)), wsBusy);

    if (baseDecision.admit) {
        *outRole = (baseDecision.reason == kReasonAdmin) ? kRoleAdmin : kRoleWindowServer;
        return true;
    }

    // Ordinary apps and VideoToolbox helpers require appsEnabled and uid >= kAppMinUid,
    // and are admitted on both kRouteAccelerator and kRouteBringup (selector_permitted enforces
    // selector_allowed_for_app on both routes).
    bool struck = false, denied = false, strict = false;
    const bool isVideoHelper = video_helper_name(comm);
    bool allowOk = false;
    if (appsEnabled && uid >= kAppMinUid) {
        if (isVideoHelper) {
            if (amdgpu::vcn5::vt_enabled() && !amdgpu::vcn5::vt_proc_denied(comm, false)) {
                allowOk = amdgpu::n1c_app_allowed(comm, &struck, &denied, &strict);
            }
        } else {
            allowOk = amdgpu::n1c_app_allowed(comm, &struck, &denied, &strict);
        }
    }
    const OpenDecision appDecision = app_refine(baseDecision, uid, appsEnabled, allowOk);
    if (!appDecision.admit) return false;

    *outRole = isVideoHelper ? kRoleVideoHelper : kRoleApp;
    *outAppKey = rdna4a_comm_key(comm);
    return true;
}

GarnetDriver *retain_driver_for_provider(IOService *provider, uint32_t route) {
    if (!provider) return nullptr;
    if (GarnetDriver *direct = OSDynamicCast(GarnetDriver, provider)) {
        direct->retain();
        return direct;
    }
    if (route == kRouteAccelerator && provider == garnet_accel_link::accelerator()) {
        if (IOService *parent = provider->getProvider()) {
            const uint64_t regId = parent->getRegistryEntryID();
            if (regId != 0ull) {
                if (IOService *svc = garnet_driver_for_pci_reg_id_retained(regId)) {
                    return static_cast<GarnetDriver *>(svc);
                }
            }
        }
        return static_cast<GarnetDriver *>(garnet_driver_service_retained());
    }
    return nullptr;
}

} // namespace

void IOAccelGarnetNativeClient::latchBootArgs() {
    ensure_ws_boot_latch();
}

IOReturn IOAccelGarnetNativeClient::dispatchAsyncResult64(OSAsyncReference64 reference,
                                                          IOReturn result,
                                                          io_user_reference_t args[],
                                                          UInt32 numArgs) {
    // Finite-queueing drop variant avoids Mach port qlimit kernel overflow on stalled clients.
    return IOUserClient::sendAsyncResult64WithOptions(
        reference, result, args, numArgs, kIOUserNotifyOptionCanDrop);
}

bool IOAccelGarnetNativeClient::openSession(IOService *provider, task_t task,
                                            void *securityID, uint32_t route) {
    if (!provider || !task) return false;
    GarnetDriver *drv = retain_driver_for_provider(provider, route);
    if (!drv) return false;

    const bool providerOk = start_provider_ok(
        static_cast<Route>(route),
        provider == drv,
        provider == garnet_accel_link::accelerator());
    if (!providerOk) {
        drv->release();
        return false;
    }

    uint32_t role = kRoleNone;
    uint64_t appKey = 0ull;
    if (!classify_caller(task, securityID, route, &role, &appKey)) {
        drv->release();
        return false;
    }

    const bool isWs = (role == kRoleWindowServer);
    amdgpu::N1cRef ref {};
    const IOReturn rc = amdgpu::n1c_open(*drv->bringupContext(), isWs, &ref);
    if (rc != kIOReturnSuccess) {
        drv->release();
        return false;
    }
    const uint32_t devIdx = drv->gpuInstanceIndex();
    ref.gpuIndex = (devIdx < garnet_inst::kMaxGarnetGpus) ? devIdx : 0u;

    if (role == kRoleApp || role == kRoleVideoHelper) {
        const IOReturn markRc = amdgpu::n1c_mark_app(ref, appKey);
        if (markRc != kIOReturnSuccess) {
            amdgpu::n1c_close(ref, "app-mark-refused");
            drv->release();
            return false;
        }
    }

    fDriver      = drv; // ownership of retained reference transferred to client
    fDeviceIndex = ref.gpuIndex;
    fTask        = task;
    fRoute       = route;
    fRole        = role;
    fUid         = static_cast<uint32_t>(kauth_getuid());
    fRef         = ref;
    __atomic_store_n(&fHelloDone, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fInFlight, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&fOpen, 1u, __ATOMIC_SEQ_CST);
    return true;
}

bool IOAccelGarnetNativeClient::enterClientOp(amdgpu::N1cRef *outRef) const {
    __atomic_fetch_add(&fInFlight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&fOpen, __ATOMIC_SEQ_CST) == 0u) {
        __atomic_fetch_sub(&fInFlight, 1u, __ATOMIC_ACQ_REL);
        return false;
    }
    if (outRef) *outRef = fRef;
    return true;
}

void IOAccelGarnetNativeClient::leaveClientOp() const {
    __atomic_fetch_sub(&fInFlight, 1u, __ATOMIC_ACQ_REL);
}

void IOAccelGarnetNativeClient::closeSession(const char *how) {
    if (__atomic_exchange_n(&fOpen, 0u, __ATOMIC_SEQ_CST) == 0u) return;
    __atomic_store_n(&fHelloDone, 0u, __ATOMIC_RELEASE);
    const amdgpu::N1cRef ref = fRef;
    uint64_t lastSub = 0ull, accumNs = 0ull;
    if (read_session_gpu_time_live(ref, &lastSub, &accumNs)) {
        gpu_time_cache_store(this, lastSub, accumNs);
    }
    // Wake blocked timeline waiters and drain in-flight externalMethod/memory ops BEFORE
    // unmapping or freeing the session slot so no in-flight op can race with teardown.
    // Bounded drain prevents an indefinitely wedged op from hanging process exit / shutdown.
    amdgpu::n1c_timeline_drain_for_close(ref);
    constexpr uint32_t kCloseSessionDrainCapMs = 5000u;
    uint32_t drainWaitedMs = 0u;
    while (__atomic_load_n(&fInFlight, __ATOMIC_SEQ_CST) != 0u &&
           drainWaitedMs < kCloseSessionDrainCapMs) {
        IOSleep(1);
        ++drainWaitedMs;
    }
    const uint32_t remInFlight = __atomic_load_n(&fInFlight, __ATOMIC_SEQ_CST);
    if (remInFlight != 0u) {
        AMDGPU_LOG("native", "closeSession(%s): drain timed out after %u ms with %u in-flight op(s) remaining (role=%u uid=%u)",
                   how ? how : "unknown", (unsigned)drainWaitedMs, (unsigned)remInFlight,
                   (unsigned)fRole, (unsigned)fUid);
    }
    if (fRole == kRoleAdmin) {
        amdgpu::trace_ring_on_client_close(this);
    }
    rdna4disp_on_ws_client_closed(fRole == kRoleWindowServer);
    IOUserClient *dc = __atomic_exchange_n(&fDelegateClient, nullptr, __ATOMIC_ACQ_REL);
    IOUserClient *ownerUc = dc ? dc : this;
    amdgpu::n1c_unmap_for_close(ref, ownerUc);
    amdgpu::n1c_close(ref, how);
    fRef = amdgpu::N1cRef{};
    if (dc) {
        dc->release();
    }
}

IOAccelGarnetNativeClient *IOAccelGarnetNativeClient::create(IOService *provider, task_t task,
                                                             void *securityID, UInt32 type,
                                                             uint32_t route) {
    if (!provider || !task || type != RDNA4N_UC_TYPE) return nullptr;
    IOAccelGarnetNativeClient *nc = OSTypeAlloc(IOAccelGarnetNativeClient);
    if (!nc) return nullptr;
    if (!nc->initWithTask(task, securityID, type, nullptr)) {
        nc->release();
        return nullptr;
    }
    if (!nc->openSession(provider, task, securityID, route)) {
        nc->release();
        return nullptr;
    }
    if (!nc->attach(provider) || !nc->start(provider)) {
        nc->closeSession("start-failed");
        nc->detach(provider);
        nc->release();
        return nullptr;
    }
    return nc;
}

IOAccelGarnetNativeClient *IOAccelGarnetNativeClient::createDelegated(IOService *provider, task_t task,
                                                                      void *securityID, UInt32 type,
                                                                      IOUserClient *delegateClient) {
    if (!provider || !task || !delegateClient) return nullptr;
    IOAccelGarnetNativeClient *nc = OSTypeAlloc(IOAccelGarnetNativeClient);
    if (!nc) return nullptr;
    if (!nc->initWithTask(task, securityID, type, nullptr)) {
        nc->release();
        return nullptr;
    }
    nc->fDelegated = true;
    delegateClient->retain();
    nc->fDelegateClient = delegateClient;
    if (!nc->openSession(provider, task, securityID, kRouteAccelerator)) {
        nc->release();
        return nullptr;
    }
    return nc;
}

void IOAccelGarnetNativeClient::closeDelegated(bool releaseSelf) {
    closeSession("submitter-close");
    if (releaseSelf) release();
}

bool IOAccelGarnetNativeClient::readGpuTime(uint64_t *lastSubmittedAbsTime,
                                            uint64_t *accumulatedGpuTimeNs) const {
    amdgpu::N1cRef ref {};
    if (enterClientOp(&ref)) {
        uint64_t lastSub = 0ull, gpuNs = 0ull;
        const bool ok = read_session_gpu_time_live(ref, &lastSub, &gpuNs);
        leaveClientOp();
        if (ok) {
            if (lastSubmittedAbsTime) *lastSubmittedAbsTime = lastSub;
            if (accumulatedGpuTimeNs) *accumulatedGpuTimeNs = gpuNs;
            return true;
        }
    }
    uint64_t cachedSub = 0ull, cachedNs = 0ull;
    if (gpu_time_cache_load(this, &cachedSub, &cachedNs)) {
        if (lastSubmittedAbsTime) *lastSubmittedAbsTime = cachedSub;
        if (accumulatedGpuTimeNs) *accumulatedGpuTimeNs = cachedNs;
        return true;
    }
    if (lastSubmittedAbsTime) *lastSubmittedAbsTime = 0ull;
    if (accumulatedGpuTimeNs) *accumulatedGpuTimeNs = 0ull;
    return false;
}

bool IOAccelGarnetNativeClient::start(IOService *provider) {
    // Internal fOpen/fInFlight drain and per-session locks serialize teardown and state;
    // disabling XNU IOUserClientDefaultLocking prevents IOConnectMapMemory64 (exclusive
    // RWLock) from blocking behind concurrent TIMELINE_WAIT readers on the same connection.
    setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", kOSBooleanFalse);
    setProperty("IOUserClientDefaultLockingSetProperties", kOSBooleanTrue);
    return super::start(provider);
}

IOReturn IOAccelGarnetNativeClient::clientClose(void) {
    closeSession("clientClose");
    if (!fDelegated) terminate();
    return kIOReturnSuccess;
}

IOReturn IOAccelGarnetNativeClient::clientDied(void) {
    closeSession("clientDied");
    if (!fDelegated) terminate();
    return kIOReturnSuccess;
}

void IOAccelGarnetNativeClient::stop(IOService *provider) {
    closeSession("stop");
    super::stop(provider);
}

void IOAccelGarnetNativeClient::free(void) {
    closeSession("free");
    if (IOUserClient *dc = __atomic_exchange_n(&fDelegateClient, nullptr, __ATOMIC_ACQ_REL)) {
        dc->release();
    }
    gpu_time_cache_erase(this);
    if (fDriver) {
        fDriver->release();
        fDriver = nullptr;
    }
    super::free();
}

IOReturn IOAccelGarnetNativeClient::externalMethod(uint32_t rawSelector,
                                                   IOExternalMethodArguments *args,
                                                   IOExternalMethodDispatch *, OSObject *, void *) {
    if (!args) return kIOReturnBadArgument;
    amdgpu::N1cRef ref {};
    if (!enterClientOp(&ref)) return kIOReturnNotOpen;
    struct ClientOpGuard {
        const IOAccelGarnetNativeClient *self;
        ~ClientOpGuard() { self->leaveClientOp(); }
    } opGuard { this };
    if (args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
        return kIOReturnBadArgument;
    }

    if (rawSelector >= RDNA4N_SEL_COUNT_MAX) {
        return kIOReturnUnsupported;
    }

    if (rawSelector == RDNA4N_SEL_PROTECTED_IOSURF_IMPORT) {
        char comm[MAXCOMLEN + 1] {};
        garnet_webkit::current_proc_name(comm, sizeof(comm));
        const uint32_t curUid = static_cast<uint32_t>(kauth_getuid());
        if (!route_valid(fRoute) ||
            fRole != kRoleWindowServer ||
            fUid != kWindowServerUid ||
            !import_caller_ok(current_task(), fTask) ||
            !garnet_ioaccel::protected_iosurface_caller_allowed(curUid, comm)) {
            return kIOReturnNotPrivileged;
        }
    } else {
        const bool isAdmin = (fRole == kRoleAdmin);
        const bool isApp = (fRole == kRoleApp || fRole == kRoleVideoHelper);
        const bool isVideoHelper = (fRole == kRoleVideoHelper);
        if (!selector_permitted(static_cast<Route>(fRoute), isAdmin, isApp, rawSelector, isVideoHelper)) {
            return kIOReturnNotPrivileged;
        }
    }

    const garnet::native_abi::SelectorWireSpec &spec = garnet::native_abi::kSelectorWireTable[rawSelector];
    if (garnet::native_abi::selector_is_retired_unsupported(rawSelector)) {
        return kIOReturnUnsupported;
    }

    const uint32_t sic = args->scalarInputCount;
    const uint32_t soc = args->scalarOutputCount;
    const uint32_t sis = args->structureInputSize;
    const uint32_t sos = args->structureOutputSize;
    const uint64_t si1 = (sic >= 2u && args->scalarInput != nullptr) ? args->scalarInput[1] : 0ull;

    if (!garnet::native_abi::selector_wire_args_ok(
            rawSelector, sic, soc, sis, sos,
            args->structureInput != nullptr,
            args->structureOutput != nullptr,
            args->scalarOutput != nullptr,
            si1)) {
        return kIOReturnBadArgument;
    }
    if (sic > 0u && args->scalarInput == nullptr) {
        return kIOReturnBadArgument;
    }

    if (!spec.active) {
        return kIOReturnUnsupported;
    }

    const uint32_t sel = spec.canonical;
    if (rawSelector != sel) {
        amdgpu::n1c_note_app_sel_alias(rawSelector);
    }

    if (sel != RDNA4N_SEL_HELLO && __atomic_load_n(&fHelloDone, __ATOMIC_ACQUIRE) == 0u) {
        return kIOReturnNotReady;
    }

    switch (sel) {
    case RDNA4N_SEL_HELLO: {
        const IOReturn rc = amdgpu::n1c_hello(
            ref, args->scalarInput[0], args->scalarInput[1], args->scalarOutput);
        if (rc == kIOReturnSuccess) {
            __atomic_store_n(&fHelloDone, 1u, __ATOMIC_RELEASE);
        }
        return rc;
    }

    case RDNA4N_SEL_QUERYINFO: {
        rdna4n_info info {};
        uint64_t chipWords[RDNA4N_CHIP_INFO_WORDS] {};
        uint64_t *chipPtr = (soc == RDNA4N_CHIP_INFO_WORDS) ? chipWords : nullptr;
        const IOReturn rc = amdgpu::n1c_query_info(ref, &info, chipPtr);
        if (rc != kIOReturnSuccess) return rc;
        memcpy(args->structureOutput, &info, sizeof(info));
        args->structureOutputSize = sizeof(info);
        if (chipPtr) {
            for (uint32_t i = 0u; i < RDNA4N_CHIP_INFO_WORDS; ++i) {
                args->scalarOutput[i] = chipWords[i];
            }
        }
        return kIOReturnSuccess;
    }

    case RDNA4N_SEL_READREGS: {
        const uint64_t count = args->scalarInput[1];
        uint32_t regs[16] {};
        const IOReturn rc = amdgpu::n1c_read_regs(
            ref, args->scalarInput[0], count, args->scalarInput[2], regs);
        if (rc != kIOReturnSuccess) return rc;
        const uint32_t outBytes = static_cast<uint32_t>(count) * sizeof(uint32_t);
        memcpy(args->structureOutput, regs, outBytes);
        args->structureOutputSize = outBytes;
        return kIOReturnSuccess;
    }

    case RDNA4N_SEL_BOCREATE: {
        rdna4n_gem_create_in in {};
        memcpy(&in, args->structureInput, sizeof(in));
        return amdgpu::n1c_bo_create(ref, &in, args->scalarOutput);
    }

    case RDNA4N_SEL_BOFREE:
        return amdgpu::n1c_bo_free(ref, args->scalarInput[0]);

    case RDNA4N_SEL_GEMVA: {
        rdna4n_gem_va in {};
        memcpy(&in, args->structureInput, sizeof(in));
        return amdgpu::n1c_gem_va(ref, &in);
    }

    case RDNA4N_SEL_CTX: {
        rdna4n_ctx in {};
        rdna4n_ctx out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_ctx(ref, &in, &out);
        if (rc != kIOReturnSuccess) return rc;
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return kIOReturnSuccess;
    }

    case RDNA4N_SEL_SUBMIT: {
        uint64_t seq = 0ull;
        const IOReturn rc = amdgpu::n1c_submit(ref, args->structureInput, sis, &seq);
        if (rc == kIOReturnSuccess) {
            args->scalarOutput[0] = seq;
        }
        return rc;
    }

    case RDNA4N_SEL_WAITSEQ: {
        uint64_t out3[3] {};
        const uint64_t seq = args->scalarInput[0];
        const IOReturn rc = (garnet_seq_ring_kind(seq) == GARNET_RING_KIND_SDMA)
                                ? amdgpu::n1c_sdma_wait(ref, seq, args->scalarInput[1], out3)
                                : amdgpu::n1c_wait(ref, seq, args->scalarInput[1], out3);
        args->scalarOutput[0] = out3[0];
        args->scalarOutput[1] = out3[1];
        args->scalarOutput[2] = out3[2];
        return rc;
    }

    case RDNA4N_SEL_BO_IMPORT_HOST: {
        if (!import_caller_ok(current_task(), fTask)) {
            return kIOReturnNotPermitted;
        }
        return amdgpu::n1c_bo_import_host(
            ref, fTask,
            args->scalarInput[0], args->scalarInput[1],
            args->scalarInput[2], args->scalarInput[3],
            args->scalarOutput);
    }

    case RDNA4N_SEL_BUFFER_COPY:
    case RDNA4N_SEL_BUFFER_FILL: {
        rdna4n_buffer_op in {};
        memcpy(&in, args->structureInput, sizeof(in));
        uint64_t seq = 0ull;
        const IOReturn rc = amdgpu::n1c_buffer_op(
            ref, &in, sel == RDNA4N_SEL_BUFFER_FILL, &seq);
        if (rc == kIOReturnSuccess) {
            args->scalarOutput[0] = seq;
        }
        return rc;
    }

    case RDNA4N_SEL_QUERY_VIDEO: {
        rdna4n_video_info vi {};
        const IOReturn rc = amdgpu::n1c_query_video(ref, &vi);
        if (rc != kIOReturnSuccess) return rc;
        memcpy(args->structureOutput, &vi, sizeof(vi));
        args->structureOutputSize = sizeof(vi);
        return kIOReturnSuccess;
    }

    case RDNA4N_SEL_QUERY_TIMESTAMP: {
        uint64_t ticks = 0ull;
        const IOReturn rc = amdgpu::n1c_query_timestamp(ref, &ticks);
        if (rc == kIOReturnSuccess) {
            args->scalarOutput[0] = ticks;
        }
        return rc;
    }

    case RDNA4N_SEL_SDMA_RING_ALLOC: {
        rdna4n_sdma_ring_alloc_in in {};
        rdna4n_sdma_ring_alloc_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_sdma_ring_alloc(ref, &in, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_SDMA_RING_FREE:
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        return amdgpu::n1c_sdma_ring_free(ref, static_cast<uint32_t>(args->scalarInput[0]));

    case RDNA4N_SEL_SDMA_SUBMIT: {
        rdna4n_sdma_submit_out out {};
        const IOReturn rc = amdgpu::n1c_sdma_submit(ref, args->structureInput, sis, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_SDMA_QUERY: {
        rdna4n_sdma_query_out out {};
        const IOReturn rc = amdgpu::n1c_sdma_query(ref, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_IOSURF_SHADOW_BIND:
    case RDNA4N_SEL_IOSURF_SHADOW_SEED:
        return kIOReturnUnsupported;

    case RDNA4N_SEL_TIMELINE_CREATE: {
        rdna4n_timeline_create_in in {};
        rdna4n_timeline_create_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_timeline_create(ref, fUid, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_TIMELINE_DESTROY:
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        return amdgpu::n1c_timeline_destroy(ref, static_cast<uint32_t>(args->scalarInput[0]));

    case RDNA4N_SEL_TIMELINE_QUERY:
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        return amdgpu::n1c_timeline_query(
            ref, static_cast<uint32_t>(args->scalarInput[0]), args->scalarOutput);

    case RDNA4N_SEL_TIMELINE_SIGNAL: {
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        uint64_t newVal = 0ull;
        const IOReturn rc = amdgpu::n1c_timeline_signal(
            ref, static_cast<uint32_t>(args->scalarInput[0]), args->scalarInput[1], &newVal);
        if (rc == kIOReturnSuccess) args->scalarOutput[0] = newVal;
        return rc;
    }

    case RDNA4N_SEL_TIMELINE_WAIT: {
        rdna4n_timeline_wait_in in {};
        rdna4n_timeline_wait_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_timeline_wait(ref, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_TIMELINE_WAIT_ASYNC: {
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        if (args->asyncWakePort == MACH_PORT_NULL ||
            args->asyncReference == nullptr ||
            args->asyncReferenceCount < kIOAsyncCalloutCount) {
            return kIOReturnBadArgument;
        }
        // In XNU is_io_connect_async_method(), MIG already holds +1 send right on
        // args->asyncWakePort and populated args->asyncReference[0] with
        // (wakePort | kIOUCAsync64Flag). Ownership transfers to this driver ONLY
        // when externalMethod() returns kIOReturnSuccess; on any error return, MIG
        // releases asyncWakePort itself (so NEVER call releaseAsyncReference64() on error!).
        OSAsyncReference64 rawRef {};
        uint64_t asyncRef[8] {};
        const uint32_t copyN = (args->asyncReferenceCount < kOSAsyncRef64Count)
                                   ? args->asyncReferenceCount
                                   : kOSAsyncRef64Count;
        for (uint32_t i = 0u; i < copyN; ++i) {
            rawRef[i]   = args->asyncReference[i];
            asyncRef[i] = static_cast<uint64_t>(args->asyncReference[i]);
        }
        const uint64_t cbAddr  = asyncRef[kIOAsyncCalloutFuncIndex];
        const uint64_t refcon  = asyncRef[kIOAsyncCalloutRefconIndex];
        const uint64_t portKey = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(args->asyncWakePort));
        bool alreadySignaled = false;
        const IOReturn rc = amdgpu::n1c_timeline_wait_async(
            ref, static_cast<uint32_t>(args->scalarInput[0]),
            args->scalarInput[1], args->scalarInput[2],
            portKey, cbAddr, refcon,
            asyncRef, &alreadySignaled);
        if (rc == kIOReturnSuccess) {
            if (alreadySignaled) {
                // Returning kIOReturnSuccess transfers MIG's +1 send right to us,
                // and no waiter slot was armed, so release our ownership right once.
                (void)IOUserClient::releaseAsyncReference64(rawRef);
            }
            args->scalarOutput[0] = alreadySignaled ? 1ull : 0ull;
        }
        return rc;
    }

    case RDNA4N_SEL_TIMELINE_EXPORT: {
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        uint64_t tok = 0ull;
        const IOReturn rc = amdgpu::n1c_timeline_export(
            ref, static_cast<uint32_t>(args->scalarInput[0]), &tok);
        if (rc == kIOReturnSuccess) args->scalarOutput[0] = tok;
        return rc;
    }

    case RDNA4N_SEL_TIMELINE_IMPORT: {
        const bool isWsOrAdmin = (fRole == kRoleAdmin) ||
                                 (fRole == kRoleWindowServer && fRoute == kRouteBringup);
        return amdgpu::n1c_timeline_import(
            ref, fUid, isWsOrAdmin, args->scalarInput[0], args->scalarOutput);
    }

    case RDNA4N_SEL_SUBMIT_TIMELINE: {
        rdna4n_cs_timeline_out out {};
        const IOReturn rc = amdgpu::n1c_submit_timeline(ref, args->structureInput, sis, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_UMQ_CREATE: {
        rdna4n_umq_create_in in {};
        rdna4n_umq_create_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_umq_create(ref, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_UMQ_DESTROY: {
        if (args->scalarInput[0] > 0xFFFFFFFFull) return kIOReturnBadArgument;
        return amdgpu::n1c_umq_destroy(ref, static_cast<uint32_t>(args->scalarInput[0]));
    }

    case RDNA4N_SEL_TRACE_CTRL: {
        rdna4n_trace_ctrl_in in {};
        rdna4n_trace_ctrl_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::n1c_trace_ctrl(fRole == kRoleAdmin, this, &in, &out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, &out, sizeof(out));
            args->structureOutputSize = sizeof(out);
        }
        return rc;
    }

    case RDNA4N_SEL_TRACE_READ: {
        auto *out = static_cast<rdna4n_trace_read_out *>(IOMalloc(sizeof(rdna4n_trace_read_out)));
        if (!out) return kIOReturnNoMemory;
        const IOReturn rc = amdgpu::n1c_trace_read(fRole == kRoleAdmin, this, out);
        if (rc == kIOReturnSuccess) {
            memcpy(args->structureOutput, out, sizeof(*out));
            args->structureOutputSize = sizeof(*out);
        }
        IOFree(out, sizeof(*out));
        return rc;
    }

    case RDNA4N_SEL_IOACCEL_RES_IMPORT: {
        rdna4n_ioaccel_res_import_in in {};
        rdna4n_ioaccel_res_import_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::ioaccel_res::handle_import(ref, fTask, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_IOACCEL_RES_SYNC_STATE: {
        rdna4n_ioaccel_res_sync_in in {};
        rdna4n_ioaccel_res_sync_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::ioaccel_res::handle_sync_state(ref, fTask, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    case RDNA4N_SEL_PROTECTED_IOSURF_IMPORT: {
        rdna4n_protected_iosurf_import_in in {};
        rdna4n_protected_iosurf_import_out out {};
        memcpy(&in, args->structureInput, sizeof(in));
        const IOReturn rc = amdgpu::ioaccel_res::handle_protected_iosurface_import(
            ref, fTask, &in, &out);
        memcpy(args->structureOutput, &out, sizeof(out));
        args->structureOutputSize = sizeof(out);
        return rc;
    }

    default:
        return kIOReturnUnsupported;
    }
}

IOReturn IOAccelGarnetNativeClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                        IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    *memory = nullptr;
    amdgpu::N1cRef ref {};
    if (!enterClientOp(&ref)) return kIOReturnNotReady;
    if (__atomic_load_n(&fHelloDone, __ATOMIC_ACQUIRE) == 0u) {
        leaveClientOp();
        return kIOReturnNotReady;
    }
    const IOReturn rc = amdgpu::n1c_memory_for_handle(ref, type, options, memory);
    leaveClientOp();
    return rc;
}
