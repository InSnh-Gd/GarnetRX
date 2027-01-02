// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverCore.cpp: IOKit lifecycle (probe/start/willTerminate/stop/free),
// IORegistry publishing (including NUL-terminated OSData "model"), user-client
// routing (type 0 diagnostic + type 'GRNT' native), callPlatformFunction
// ("garnet.metal.ops"), lockless cached ABI 5 thermal telemetry, and internal
// driver-to-subsystem bridges (GarnetDriverInternal.hpp).

#include "GarnetDriver.hpp"
#include "garnet_vfs_ready.h"

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/version.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <pexpert/i386/boot.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#ifndef FREAD
#define FREAD 0x0001
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0x0100
#endif
#ifndef VNODE_LOOKUP_NOFOLLOW
#define VNODE_LOOKUP_NOFOLLOW 0x01
#endif

#include "GarnetAccelLink.hpp"
#include "GarnetBootSequencer.hpp"
#include "GarnetNativeABI.h"
#include "GarnetNativeClient.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "GarnetSmcOps.h"
#include "GarnetUserClient.hpp"
#include "amd/garnet_display_vm.h"
#include "dcn/dcn_hdr_refwhite.hpp"
#include "amd/garnet_display_vm_pure.h"
#include "garnet_version.h"
#include "syskc_latebind.hpp"
#include "webkit_mmap_hook.hpp"
#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_sysmem.h"
#include "amd/garnet_boot_seq_pure.h"
#include "amd/garnet_dma_mapper.h"
#include "amd/garnet_fan_control.hpp"
#include "amd/garnet_fw_loader_pure.h"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_trace_ring.hpp"
#include "amd/mes_kern_gfx.hpp"
#include "amd/garnet_telemetry.hpp"
#include "amd/gmc_tlb83_pure.h"
#include "amd/native_disp.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1b.h"
#include "amd/native_s1c.h"
#include "amd/sdma_dcc.h"
#include "amd/thm_telemetry_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_hdcp_hw.hpp"
#include "dcn/primary_fb_pure.h"
#include "fw/fw_table.h"

#define super IOService

OSDefineMetaClassAndStructors(GarnetDriver, IOService)

IOLock *gVramMmLock { nullptr };
IOLock *gMmIndexWindowLock { nullptr };

namespace {

IOLock                             *gInstanceRegistryLock { nullptr };
IOLock                             *gWatchdogLock         { nullptr };
IOLock                             *gBootDeadlineLock     { nullptr };
IOLock                             *gIobsdWaitLock        { nullptr };
volatile uint32_t                   gIobsdSignaled        { 0u };
int                                 gIobsdWakeEvent       { 0 };
garnet_inst::GarnetInstanceRegistry gGpuRegistry {};
GarnetDriver                       *gReadyDriver          { nullptr };
uint32_t                            gWatchdogArmedThisBoot { 0u };
uint32_t                            gWatchdogParkedThisBoot { 0u };
uint32_t                            gWatchdogStandby      { 0u };
uint32_t                            gWatchdogBootId       { 0u };
uint32_t                            gWatchdogAccelGate    { static_cast<uint32_t>(WatchdogAccelGate::Pending) };
uint32_t                            gWatchdogArmedCount   { 0u };
uint32_t                            gWatchdogNvramOk      { 0u };
uint32_t                            gWatchdogPersistenceProven { 0u };
char                                gWatchdogCurrentSig[kWatchdogSigMaxLen + 1u] {};

// Hard kernel boot-deadline watchdog: if driver or primary framebuffer start()
// stalls past the deadline, park NVRAM to count=2 and trigger a clean restart.
thread_call_t gBootDeadlineCall     { nullptr };
uint32_t      gBootDeadlineDepth    { 0u };
uint32_t      gBootDeadlinePhase    { kBootPhaseIdle };
uint32_t      gBootDeadlineSec      { kBootDeadlineDefaultSec };
uint32_t      gBootDeadlineBaseMs   { 0u };
bool          gBootDeadlineExplicit { false };
uint32_t      gBootDeadlineInFlight { 0u };
uint32_t      gBootDeadlineTripped  { 0u };

// Per-GPU epoch-gated lockless SMC vtable slots. SMCGarnetGPU never retains
// GarnetDriver; stop() bumps the owning slot's epoch, clears active, and drains
// in-flight callbacks to zero without affecting sibling GPUs.
struct SmcOpsSlot {
    volatile uint32_t epoch        { 0u };
    volatile uint32_t active       { 0u };
    volatile uint32_t inFlight     { 0u };
    volatile uint32_t hasTelemetry { 0u };
    GarnetSmcOpsV2    ops          {};
};

SmcOpsSlot gSmcSlots[garnet_inst::kMaxGarnetGpus] {};

bool smc_ops_enter(void *ctx, uint32_t *outSlot) {
    if (!ctx) return false;
    const uint64_t token = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
    const uint32_t slotIdx = static_cast<uint32_t>(token >> 32u);
    const uint32_t wantEpoch = static_cast<uint32_t>(token & 0xFFFFFFFFull);
    if (slotIdx >= garnet_inst::kMaxGarnetGpus || wantEpoch == 0u) return false;
    SmcOpsSlot &slot = gSmcSlots[slotIdx];
    __atomic_fetch_add(&slot.inFlight, 1u, __ATOMIC_SEQ_CST);
    const bool ok = (__atomic_load_n(&slot.active, __ATOMIC_SEQ_CST) != 0u) &&
                    (__atomic_load_n(&slot.epoch, __ATOMIC_SEQ_CST) == wantEpoch);
    if (!ok) {
        __atomic_fetch_sub(&slot.inFlight, 1u, __ATOMIC_ACQ_REL);
        return false;
    }
    if (outSlot) *outSlot = slotIdx;
    return true;
}

void smc_ops_leave(uint32_t slotIdx) {
    if (slotIdx < garnet_inst::kMaxGarnetGpus) {
        __atomic_fetch_sub(&gSmcSlots[slotIdx].inFlight, 1u, __ATOMIC_ACQ_REL);
    }
}

int32_t smc_ops_read_telemetry(void *ctx, GarnetTelemetryV2 *v2, GarnetTelemetryV3 *v3) {
    if (!v2 && !v3) return static_cast<int32_t>(kIOReturnBadArgument);
    uint32_t slotIdx = garnet_inst::kInvalidGpuIndex;
    if (!smc_ops_enter(ctx, &slotIdx)) return static_cast<int32_t>(kIOReturnNotReady);
    if (__atomic_load_n(&gSmcSlots[slotIdx].hasTelemetry, __ATOMIC_ACQUIRE) == 0u) {
        smc_ops_leave(slotIdx);
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    int32_t r2 = static_cast<int32_t>(kIOReturnNotReady);
    int32_t r3 = static_cast<int32_t>(kIOReturnNotReady);
    if (v2) r2 = amdgpu::telemetry_v2_read(v2);
    if (v3) r3 = amdgpu::telemetry_v3_read(v3);
    smc_ops_leave(slotIdx);
    if ((v2 && r2 == static_cast<int32_t>(kIOReturnSuccess)) ||
        (v3 && r3 == static_cast<int32_t>(kIOReturnSuccess))) {
        return static_cast<int32_t>(kIOReturnSuccess);
    }
    return v2 ? r2 : r3;
}

int32_t smc_ops_read_fan(void *ctx, GarnetFanState *out) {
    if (!out) return static_cast<int32_t>(kIOReturnBadArgument);
    uint32_t slotIdx = garnet_inst::kInvalidGpuIndex;
    if (!smc_ops_enter(ctx, &slotIdx)) return static_cast<int32_t>(kIOReturnNotReady);
    if (__atomic_load_n(&gSmcSlots[slotIdx].hasTelemetry, __ATOMIC_ACQUIRE) == 0u) {
        smc_ops_leave(slotIdx);
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    const int32_t rc = amdgpu::fan_smc_read_state(out);
    smc_ops_leave(slotIdx);
    return rc;
}

int32_t smc_ops_request_fan(void *ctx, uint32_t mode, uint32_t pct, uint32_t source) {
    uint32_t slotIdx = garnet_inst::kInvalidGpuIndex;
    if (!smc_ops_enter(ctx, &slotIdx)) return static_cast<int32_t>(kIOReturnNotReady);
    if (__atomic_load_n(&gSmcSlots[slotIdx].hasTelemetry, __ATOMIC_ACQUIRE) == 0u) {
        smc_ops_leave(slotIdx);
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    const int32_t rc = amdgpu::fan_smc_request_async(mode, pct, source);
    smc_ops_leave(slotIdx);
    return rc;
}

void ensure_lock_once(IOLock **slot) {
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE)) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, slot)) {
        IOLockFree(l);
    }
}

void ensure_driver_locks() {
    ensure_lock_once(&gInstanceRegistryLock);
    ensure_lock_once(&gWatchdogLock);
    ensure_lock_once(&gBootDeadlineLock);
    ensure_lock_once(&gIobsdWaitLock);
    ensure_lock_once(&gVramMmLock);
    ensure_lock_once(&gMmIndexWindowLock);
}

void clear_ready_driver(GarnetDriver *self) {
    if (!gInstanceRegistryLock) {
        if (__atomic_load_n(&gReadyDriver, __ATOMIC_ACQUIRE) == self) {
            __atomic_store_n(&gReadyDriver, nullptr, __ATOMIC_RELEASE);
        }
        return;
    }
    IOLockLock(gInstanceRegistryLock);
    if (gReadyDriver == self) gReadyDriver = nullptr;
    IOLockUnlock(gInstanceRegistryLock);
}

GarnetDriver *primary_driver_unlocked() {
    return static_cast<GarnetDriver *>(gGpuRegistry.primaryDriver());
}

GarnetDriver *retain_active_driver() {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = primary_driver_unlocked();
    if (d) d->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

void release_driver_slot(GarnetDriver *self) {
    if (!self) return;
    if (!gInstanceRegistryLock) {
        if (__atomic_load_n(&gReadyDriver, __ATOMIC_ACQUIRE) == self) {
            __atomic_store_n(&gReadyDriver, nullptr, __ATOMIC_RELEASE);
        }
        (void)gGpuRegistry.releaseDriver(self);
        return;
    }
    IOLockLock(gInstanceRegistryLock);
    if (gReadyDriver == self) gReadyDriver = nullptr;
    (void)gGpuRegistry.releaseDriver(self);
    IOLockUnlock(gInstanceRegistryLock);
}

// Always access IODTNVRAM via IOService properties (never direct IODTNVRAM::sync()
// virtual calls, whose vtable slot differs between MacKernelSDK and macOS 26.x).
IOService *open_nvram_service() {
    OSDictionary *match = IOService::serviceMatching("IODTNVRAM");
    if (!match) return nullptr;
    IOService *nvram = IOService::waitForMatchingService(match, 0);
    match->release();
    return nvram;
}

bool read_watchdog_nvram_count_from(IOService *nvram, uint32_t *outCount) {
    if (outCount) *outCount = 0u;
    if (!nvram) return false;
    OSObject *prop = nvram->copyProperty(GARNET_WATCHDOG_NVRAM_KEY);
    if (!prop) return false;
    uint32_t count = 0u;
    bool parsed = false;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        count = garnet_watchdog_parse_count(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
        parsed = true;
    } else if (OSString *str = OSDynamicCast(OSString, prop)) {
        count = garnet_watchdog_parse_count(
            reinterpret_cast<const uint8_t *>(str->getCStringNoCopy()), str->getLength());
        parsed = true;
    }
    prop->release();
    if (parsed && outCount) *outCount = count;
    return parsed;
}

uint32_t read_watchdog_nvram_count() {
    IOService *nvram = open_nvram_service();
    if (!nvram) return 0u;
    uint32_t count = 0u;
    (void)read_watchdog_nvram_count_from(nvram, &count);
    nvram->release();
    return count;
}

bool write_watchdog_nvram_count(uint32_t count) {
    char buf[8] {};
    const size_t len = garnet_watchdog_format_count(count, buf, sizeof(buf));
    if (len == 0u) return false;
    // Skip redundant SPI flash writes when NVRAM already holds the target count.
    if (count > 0u && read_watchdog_nvram_count() == count) return true;
    IOService *nvram = open_nvram_service();
    if (!nvram) return false;
    bool stored = false;
    if (OSData *data = OSData::withBytes(buf, static_cast<unsigned int>(len))) {
        const bool setOk = nvram->setProperty(GARNET_WATCHDOG_NVRAM_KEY, data);
        data->release();
        bool syncOk = false;
        bool readBackMatch = false;
        if (setOk) {
            syncOk = nvram->setProperty("IONVRAM-SYNCNOW-PROPERTY", GARNET_WATCHDOG_NVRAM_KEY);
            if (!syncOk) {
                uint32_t readBack = 0u;
                readBackMatch = read_watchdog_nvram_count_from(nvram, &readBack) && readBack == count;
            }
        }
        stored = garnet_watchdog_nvram_write_ok(setOk, syncOk, readBackMatch);
    }
    nvram->release();
    return stored;
}

void read_current_os_version(char *out, size_t outCap) {
    if (!out || outCap == 0u) return;
    out[0] = '\0';
    if (IORegistryEntry *root = IORegistryEntry::getRegistryRoot()) {
        if (OSObject *prop = root->copyProperty("OS Build Version")) {
            if (OSString *s = OSDynamicCast(OSString, prop)) {
                const char *cs = s->getCStringNoCopy();
                if (cs && cs[0] != '\0') {
                    strlcpy(out, cs, outCap);
                }
            }
            prop->release();
        }
    }
}

size_t read_watchdog_nvram_sig_from(IOService *nvram, char *out, size_t outCap) {
    if (out && outCap > 0u) out[0] = '\0';
    if (!nvram) return 0u;
    OSObject *prop = nvram->copyProperty(GARNET_WATCHDOG_SIG_NVRAM_KEY);
    if (!prop) return 0u;
    size_t len = 0u;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        len = garnet_watchdog_parse_build_sig(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength(), out, outCap);
    } else if (OSString *str = OSDynamicCast(OSString, prop)) {
        len = garnet_watchdog_parse_build_sig(
            reinterpret_cast<const uint8_t *>(str->getCStringNoCopy()), str->getLength(), out, outCap);
    }
    prop->release();
    return len;
}

size_t read_watchdog_nvram_sig(char *out, size_t outCap) {
    if (out && outCap > 0u) out[0] = '\0';
    IOService *nvram = open_nvram_service();
    if (!nvram) return 0u;
    const size_t len = read_watchdog_nvram_sig_from(nvram, out, outCap);
    nvram->release();
    return len;
}

bool write_watchdog_nvram_sig(const char *sig) {
    if (!sig || sig[0] == '\0') return false;
    const size_t len = strlen(sig);
    if (len == 0u || len > kWatchdogSigMaxLen) return false;
    char existing[kWatchdogSigMaxLen + 1u] {};
    if (read_watchdog_nvram_sig(existing, sizeof(existing)) > 0u &&
        !garnet_watchdog_build_sig_changed(existing, sig)) {
        return true;
    }
    IOService *nvram = open_nvram_service();
    if (!nvram) return false;
    bool stored = false;
    if (OSData *data = OSData::withBytes(sig, static_cast<unsigned int>(len))) {
        const bool setOk = nvram->setProperty(GARNET_WATCHDOG_SIG_NVRAM_KEY, data);
        data->release();
        bool syncOk = false;
        bool readBackMatch = false;
        if (setOk) {
            syncOk = nvram->setProperty("IONVRAM-SYNCNOW-PROPERTY", GARNET_WATCHDOG_SIG_NVRAM_KEY);
            if (!syncOk) {
                char readBack[kWatchdogSigMaxLen + 1u] {};
                readBackMatch = read_watchdog_nvram_sig_from(nvram, readBack, sizeof(readBack)) > 0u &&
                                !garnet_watchdog_build_sig_changed(readBack, sig);
            }
        }
        stored = garnet_watchdog_nvram_write_ok(setOk, syncOk, readBackMatch);
    }
    nvram->release();
    return stored;
}

// APFS volume groups synthesize identical va_fsid (st_dev) for both the sealed root
// snapshot and firmlinked Data directories, so compare the underlying mount_t's f_fsid.
bool vnode_mount_id(vnode_t vp, uint64_t *out) {
    mount_t mp = vnode_mount(vp);
    if (!mp) return false;
    if (struct vfsstatfs *sfs = vfs_statfs(mp)) {
        const uint64_t f0 = static_cast<uint32_t>(sfs->f_fsid.val[0]);
        const uint64_t f1 = static_cast<uint32_t>(sfs->f_fsid.val[1]);
        if (f0 != 0ull || f1 != 0ull) {
            *out = (f1 << 32) | f0;
            return true;
        }
    }
    *out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mp));
    return true;
}

bool watchdog_data_volume_ready(vfs_context_t ctx) {
    vnode_t vp = nullptr;
    if (vnode_open(GARNET_WATCHDOG_DATA_PROBE_DIR, FREAD | O_NOFOLLOW, 0,
                   VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return false;
    }
    uint64_t dirFsid = 0ull, rootFsid = 0ull;
    bool known = vnode_mount_id(vp, &dirFsid);
    vnode_close(vp, FREAD, ctx);
    if (vnode_t root = vfs_rootvnode()) {
        known = vnode_mount_id(root, &rootFsid) && known;
        vnode_put(root);
    } else {
        known = false;
    }
    return garnet_watchdog_data_volume_ready(true, known, rootFsid, dirFsid);
}

// Non-blocking symlink-safe kernel VFS read of the emulated-NVRAM disk strike file.
WatchdogDiskStatus read_watchdog_disk_record(WatchdogStrikeRecord *out) {
    *out = WatchdogStrikeRecord {};
    if (!garnet_vfs::root_mounted()) return WatchdogDiskStatus::NotMounted;
    vfs_context_t ctx = vfs_context_current();
    if (!ctx || !watchdog_data_volume_ready(ctx)) return WatchdogDiskStatus::NotMounted;

    const auto openFailure = [](int err) {
        if (err == ENOENT) return WatchdogDiskStatus::Absent;
        return err == ELOOP ? WatchdogDiskStatus::Untrusted : WatchdogDiskStatus::Unreadable;
    };

    vnode_t dirVp = nullptr;
    int err = vnode_open(GARNET_WATCHDOG_DISK_DIR, FREAD | O_NOFOLLOW, 0,
                         VNODE_LOOKUP_NOFOLLOW, &dirVp, ctx);
    if (err != 0 || !dirVp) return openFailure(err);
    struct vnode_attr dirVa {};
    VATTR_INIT(&dirVa);
    VATTR_WANTED(&dirVa, va_uid);
    VATTR_WANTED(&dirVa, va_mode);
    const bool dirAttrs = (vnode_getattr(dirVp, &dirVa, ctx) == 0) &&
                          VATTR_IS_SUPPORTED(&dirVa, va_uid) &&
                          VATTR_IS_SUPPORTED(&dirVa, va_mode);
    const bool dirOk = dirAttrs &&
                       garnet_watchdog_disk_dir_vnode_ok(
                           vnode_isdir(dirVp) != 0,
                           vnode_islnk(dirVp) != 0,
                           static_cast<uint32_t>(dirVa.va_uid),
                           static_cast<uint32_t>(dirVa.va_mode));
    vnode_close(dirVp, FREAD, ctx);
    if (!dirAttrs) return WatchdogDiskStatus::Unreadable;
    if (!dirOk) return WatchdogDiskStatus::Untrusted;

    vnode_t vp = nullptr;
    err = vnode_open(GARNET_WATCHDOG_DISK_STRIKE_PATH, FREAD | O_NOFOLLOW, 0,
                     VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (err != 0 || !vp) return openFailure(err);

    WatchdogDiskStatus status = WatchdogDiskStatus::Unreadable;
    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) == 0 &&
        VATTR_IS_SUPPORTED(&va, va_uid) &&
        VATTR_IS_SUPPORTED(&va, va_mode) &&
        VATTR_IS_SUPPORTED(&va, va_data_size)) {
        if (!garnet_watchdog_disk_strike_vnode_ok(
                vnode_isreg(vp) != 0,
                vnode_islnk(vp) != 0,
                static_cast<uint32_t>(va.va_uid),
                static_cast<uint32_t>(va.va_mode),
                static_cast<uint64_t>(va.va_data_size))) {
            status = WatchdogDiskStatus::Untrusted;
        } else {
            const size_t want = static_cast<size_t>(va.va_data_size);
            uint8_t buf[kWatchdogDiskStrikeMaxBytes] {};
            int resid = 0;
            if (vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf),
                        static_cast<int>(want), 0, UIO_SYSSPACE, 0,
                        vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx)) == 0 &&
                resid >= 0 && static_cast<size_t>(resid) <= want) {
                *out = garnet_watchdog_parse_strike_record(buf, want - static_cast<size_t>(resid));
                status = WatchdogDiskStatus::Present;
            }
        }
    }
    vnode_close(vp, FREAD, ctx);
    return status;
}

// Failed boots before this one, or 0 when the file is absent or cannot be read yet.
uint32_t read_watchdog_disk_strikes(const char *currentSig) {
    WatchdogStrikeRecord rec {};
    (void)read_watchdog_disk_record(&rec);
    return garnet_watchdog_prior_strikes(
        rec, __atomic_load_n(&gWatchdogBootId, __ATOMIC_ACQUIRE), currentSig);
}

// Lets the recovery daemon mark which boot a strike belongs to. Uptime in nanoseconds at
// driver start differs between boots; 0 is reserved for "no id".
void publish_watchdog_boot_id(IOService *owner) {
    uint32_t id = __atomic_load_n(&gWatchdogBootId, __ATOMIC_ACQUIRE);
    if (id == 0u) {
        uint64_t t = 0ull, ns = 0ull;
        clock_get_uptime(&t);
        absolutetime_to_nanoseconds(t, &ns);
        uint32_t fresh = static_cast<uint32_t>(ns) | 1u;
        if (__atomic_compare_exchange_n(&gWatchdogBootId, &id, fresh, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            id = fresh;
        }
    }
    if (owner) {
        char hex[9] {};
        snprintf(hex, sizeof(hex), "%08x", id);
        owner->setProperty("Garnet,WatchdogBootId", hex);
    }
}

bool pci_owns_boot_console(IOPCIDevice *pci) {
    if (!pci) return false;
    IODeviceMemory *bar0 = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0) return false;
    const uint64_t phys = static_cast<uint64_t>(bar0->getPhysicalAddress());
    const uint64_t size = static_cast<uint64_t>(bar0->getLength());
    const PE_Video &v = PE_state.video;
    const rdna4fbprimary::BootConsolePlan plan = rdna4fbprimary::planBootConsole(
        phys, size,
        static_cast<uint64_t>(v.v_baseAddr),
        static_cast<uint32_t>(v.v_width),
        static_cast<uint32_t>(v.v_height),
        static_cast<uint32_t>(v.v_rowBytes));
    return plan.valid && plan.ownsBootConsole;
}

bool sibling_rdna4_owns_boot_console(IOPCIDevice *selfPci) {
    if (!selfPci) return false;
    const uint64_t selfRegId = selfPci->getRegistryEntryID();
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return false;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return false;

    bool foundConsoleSibling = false;
    while (OSObject *obj = it->getNextObject()) {
        IOPCIDevice *cand = OSDynamicCast(IOPCIDevice, obj);
        if (!cand || cand == selfPci) continue;
        if (selfRegId != 0ull && cand->getRegistryEntryID() == selfRegId) continue;
        if (cand->getProperty("Garnet,TeardownQuarantined")) continue;

        const uint32_t vd = cand->configRead32(kIOPCIConfigVendorID);
        const uint16_t vendor = static_cast<uint16_t>(vd & 0xFFFFu);
        if (vendor != 0x1002u) continue;
        const uint16_t device = static_cast<uint16_t>(vd >> 16);
        const uint8_t rev = static_cast<uint8_t>(cand->configRead32(kIOPCIConfigRevisionID) & 0xFFu);
        const amdgpu::AsicInfo *info = amdgpu::asic_from_pci(vendor, device);
        if (!info || amdgpu::asic_is_kicker(device, rev) || !amdgpu::fw_chip_complete(info)) {
            continue;
        }
        if (pci_owns_boot_console(cand)) {
            foundConsoleSibling = true;
            break;
        }
    }
    it->release();
    return foundConsoleSibling;
}

void boot_deadline_callback(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gBootDeadlineInFlight, 1u, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&gBootDeadlineDepth, __ATOMIC_ACQUIRE) != 0u) {
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&gBootDeadlineTripped, &exp, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint32_t phase = __atomic_load_n(&gBootDeadlinePhase, __ATOMIC_ACQUIRE);
            const uint32_t sec   = __atomic_load_n(&gBootDeadlineSec, __ATOMIC_ACQUIRE);
            const char *phaseName = garnet_boot_phase_name(phase);
            kprintf("Garnet: BOOT HANG WATCHDOG TRIPPED at phase=%u (%s) after %us — parking NVRAM\n",
                    phase, phaseName, sec);
            RDNA4LOG("watchdog: BOOT HANG TRIPPED at phase=%u (%s) after %us — parking NVRAM",
                     phase, phaseName, sec);

            const bool parked = garnet_park_boot_watchdog_nvram();
            const bool persistenceProven =
                (__atomic_load_n(&gWatchdogPersistenceProven, __ATOMIC_ACQUIRE) != 0u);

            uint32_t wdArg = 1u;
            const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
            uint32_t rebArg = 1u;
            const bool rebPresent = PE_parse_boot_argn("garnet-boot-hang-reboot", &rebArg, sizeof(rebArg));
            if (!persistenceProven) {
                if (GarnetDriver *drv = retain_active_driver()) {
                    drv->setProperty("Garnet,WatchdogPersistence", "unproven");
                    drv->release();
                }
                kprintf("Garnet: NVRAM persistence unproven across reboot — skipping auto-reboot to prevent boot loop\n");
                RDNA4LOG("watchdog: NVRAM persistence unproven across reboot — skipping auto-reboot");
            } else if (!parked) {
                kprintf("Garnet: failed to verify parked NVRAM watchdog — skipping auto-reboot to prevent boot loop\n");
                RDNA4LOG("watchdog: failed to verify parked NVRAM — skipping auto-reboot");
            } else if (garnet_boot_hang_reboot_allowed(rebPresent, rebArg, wdBypass, persistenceProven)) {
                kprintf("Garnet: triggering safe recovery reboot into parked VESA mode...\n");
                IOSleep(500);
                (void)PEHaltRestart(kPERestartCPU);
            }
        }
    }
    __atomic_fetch_sub(&gBootDeadlineInFlight, 1u, __ATOMIC_ACQ_REL);
}

void force_cancel_boot_deadline() {
    ensure_driver_locks();
    if (gBootDeadlineLock) IOLockLock(gBootDeadlineLock);
    __atomic_store_n(&gBootDeadlineDepth, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBootDeadlinePhase, kBootPhaseComplete, __ATOMIC_RELEASE);
    if (gBootDeadlineCall) {
        (void)thread_call_cancel(gBootDeadlineCall);
    }
    if (gBootDeadlineLock) IOLockUnlock(gBootDeadlineLock);
}

void free_boot_deadline_call() {
    ensure_driver_locks();
    thread_call_t call = nullptr;
    if (gBootDeadlineLock) IOLockLock(gBootDeadlineLock);
    __atomic_store_n(&gBootDeadlineDepth, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gBootDeadlinePhase, kBootPhaseComplete, __ATOMIC_RELEASE);
    call = gBootDeadlineCall;
    gBootDeadlineCall = nullptr;
    if (call) {
        (void)thread_call_cancel(call);
    }
    if (gBootDeadlineLock) IOLockUnlock(gBootDeadlineLock);

    if (call) {
        for (uint32_t i = 0u; i < 1000u && __atomic_load_n(&gBootDeadlineInFlight, __ATOMIC_ACQUIRE) != 0u; ++i) {
            IOSleep(1);
        }
        if (__atomic_load_n(&gBootDeadlineInFlight, __ATOMIC_ACQUIRE) == 0u) {
            (void)thread_call_free(call);
        }
    }
}

const char *probe_verdict_name(garnetboot::ProbeVerdict v) {
    switch (v) {
    case garnetboot::ProbeVerdict::Admit:               return "admit";
    case garnetboot::ProbeVerdict::KillSwitch:          return "kill-switch";
    case garnetboot::ProbeVerdict::UnsupportedPci:      return "unsupported-pci";
    case garnetboot::ProbeVerdict::KickerSilicon:       return "kicker-silicon";
    case garnetboot::ProbeVerdict::FirmwareIncomplete:  return "firmware-incomplete";
    case garnetboot::ProbeVerdict::WatchdogParked:      return "watchdog-parked";
    case garnetboot::ProbeVerdict::SafeBoot:            return "safe-boot";
    case garnetboot::ProbeVerdict::RecoveryOrInstaller: return "recovery-or-installer";
    }
    return "unknown";
}

uint64_t core_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

} // namespace

// ---- GarnetDriverInternal.hpp per-instance & primary bridges ---------------
amdgpu::BringupContext &garnet_bringup_ctx(void) {
    static amdgpu::BringupContext sEmpty {};
    GarnetDriver *d = nullptr;
    if (gInstanceRegistryLock) {
        IOLockLock(gInstanceRegistryLock);
        d = primary_driver_unlocked();
        IOLockUnlock(gInstanceRegistryLock);
    }
    return d ? *d->bringupContext() : sEmpty;
}

IOService *garnet_driver_pci(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = primary_driver_unlocked();
    IOService *pci = d ? d->pci() : nullptr;
    IOLockUnlock(gInstanceRegistryLock);
    return pci;
}

bool rdna4_console_region(uint64_t *off, uint64_t *len, uint32_t *w, uint32_t *h, uint32_t *rowBytes) {
    GarnetDriver *d = retain_active_driver();
    if (!d) return false;
    const bool ok = d->consoleGeometry(off, len, w, h, rowBytes);
    d->release();
    return ok;
}

bool rdna4_bar0_write_combined(void) {
    GarnetDriver *d = retain_active_driver();
    if (!d) return false;
    const bool ok = d->bar0WriteCombined();
    d->release();
    return ok;
}

bool rdna4_console_write(uint64_t consoleOff, const void *src, size_t len) {
    GarnetDriver *d = retain_active_driver();
    if (!d) return false;
    const bool ok = d->consoleWrite(consoleOff, src, len);
    d->release();
    return ok;
}

IOService *garnet_driver_service_retained(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = primary_driver_unlocked();
    if (d && d != gReadyDriver) d = nullptr;
    if (d) d->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

bool garnet_arm_boot_watchdog_once(IOService *owner) {
    ensure_driver_locks();
    publish_watchdog_boot_id(owner);
    if (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }

    uint32_t wdArg = 1u;
    const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    uint32_t eagerVal = 0u;
    const bool eagerArg = PE_parse_boot_argn("garnet-watchdog-eager", &eagerVal, sizeof(eagerVal)) && eagerVal != 0u;

    if (gWatchdogLock) IOLockLock(gWatchdogLock);
    if (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u) {
        if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
        return false;
    }
    if (__atomic_load_n(&gWatchdogArmedThisBoot, __ATOMIC_ACQUIRE) == 0u) {
        // Read persisted count & build signature BEFORE any NVRAM write on this boot
        // so cross-reboot persistence proof (P1-2) cannot be fooled by in-RAM IODTNVRAM state.
        const uint32_t stored = read_watchdog_nvram_count();
        char storedSig[kWatchdogSigMaxLen + 1u] {};
        const size_t storedSigLen = read_watchdog_nvram_sig(storedSig, sizeof(storedSig));
        char osVer[32] {};
        read_current_os_version(osVer, sizeof(osVer));
        char currentSig[kWatchdogSigMaxLen + 1u] {};
        (void)garnet_watchdog_format_build_sig(osVer, version, GARNET_KEXT_BUILD,
                                               currentSig, sizeof(currentSig));
        const auto *bootArgs = static_cast<const boot_args *>(PE_state.bootArgs);
        (void)garnet_watchdog_append_args_hash(currentSig, sizeof(currentSig),
                                               bootArgs ? bootArgs->CommandLine : nullptr);
        strlcpy(gWatchdogCurrentSig, currentSig, sizeof(gWatchdogCurrentSig));

        const bool persistenceProven =
            garnet_watchdog_persistence_proven(stored, storedSigLen > 0u);
        __atomic_store_n(&gWatchdogPersistenceProven, persistenceProven ? 1u : 0u, __ATOMIC_RELEASE);
        const bool sigChanged = garnet_watchdog_build_sig_changed(storedSig, currentSig);
        const char *persistStr = persistenceProven ? "proven" : "unproven";
        const uint32_t diskStrikes = (!persistenceProven && !wdBypass) ? read_watchdog_disk_strikes(currentSig) : 0u;
        const uint32_t effectiveStored =
            garnet_watchdog_effective_count(stored, persistenceProven, diskStrikes);

        const WatchdogDecisionResult wd = garnet_watchdog_decide(true, wdBypass, effectiveStored);
        if (wd.decision == kWatchdogPark) {
            __atomic_store_n(&gWatchdogParkedThisBoot, 1u, __ATOMIC_RELEASE);
            if (owner) {
                owner->setProperty("Garnet,Watchdog", "parked");
                owner->setProperty("Garnet,WatchdogPersistence", persistStr);
                owner->setProperty("Garnet,WatchdogCount", static_cast<uint64_t>(effectiveStored), 32);
                owner->setProperty("Garnet,WatchdogFailCount", static_cast<uint64_t>(effectiveStored), 32);
                if (currentSig[0] != '\0') owner->setProperty("Garnet,WatchdogBuildSig", currentSig);
            }
            if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
            RDNA4LOG("watchdog: parked before hardware bring-up (persistence=%s nvram=%u diskStrikes=%u)",
                     persistStr, stored, diskStrikes);
            return false;
        }
        if (wd.decision == kWatchdogArm) {
            if (!garnet_watchdog_should_write_on_start(effectiveStored, eagerArg, wdBypass, sigChanged)) {
                __atomic_store_n(&gWatchdogStandby, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gWatchdogArmedCount, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gWatchdogNvramOk, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gWatchdogArmedThisBoot, 1u, __ATOMIC_RELEASE);
                if (owner) {
                    owner->setProperty("Garnet,Watchdog", "standby");
                    owner->setProperty("Garnet,WatchdogPersistence", persistStr);
                    if (currentSig[0] != '\0') owner->setProperty("Garnet,WatchdogBuildSig", currentSig);
                }
                if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
                RDNA4LOG("watchdog: standby (zero-wear NVRAM mode; persistence=%s sig=%s; in-RAM hang deadline active)",
                         persistStr, currentSig);
                return true;
            }
            const bool countOk = write_watchdog_nvram_count(wd.nextCount);
            const bool sigOk = (!sigChanged || currentSig[0] == '\0')
                                   ? true
                                   : write_watchdog_nvram_sig(currentSig);
            const bool ok = countOk && sigOk;
            __atomic_store_n(&gWatchdogStandby, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gWatchdogArmedCount, wd.nextCount, __ATOMIC_RELEASE);
            __atomic_store_n(&gWatchdogNvramOk, ok ? 1u : 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gWatchdogArmedThisBoot, 1u, __ATOMIC_RELEASE);
            if (owner) {
                owner->setProperty("Garnet,Watchdog", ok ? "armed" : "unavailable");
                owner->setProperty("Garnet,WatchdogPersistence", persistStr);
                if (currentSig[0] != '\0') owner->setProperty("Garnet,WatchdogBuildSig", currentSig);
                if (ok) {
                    owner->setProperty("Garnet,WatchdogCount", static_cast<uint64_t>(wd.nextCount), 32);
                    owner->setProperty("Garnet,WatchdogFailCount", static_cast<uint64_t>(wd.nextCount), 32);
                }
            }
            if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
            RDNA4LOG("watchdog: %s for boot %u (persistence=%s sigChanged=%u sig=%s)",
                     ok ? "armed" : "nvram-unavailable", wd.nextCount,
                     persistStr, sigChanged ? 1u : 0u, currentSig);
            return true;
        }
        __atomic_store_n(&gWatchdogArmedThisBoot, 1u, __ATOMIC_RELEASE);
        if (owner) {
            if (wd.decision == kWatchdogBypassed) {
                owner->setProperty("Garnet,Watchdog", "bypassed");
            }
            owner->setProperty("Garnet,WatchdogPersistence", persistStr);
            if (currentSig[0] != '\0') owner->setProperty("Garnet,WatchdogBuildSig", currentSig);
        }
        if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
        return true;
    }
    const bool standby = (__atomic_load_n(&gWatchdogStandby, __ATOMIC_ACQUIRE) != 0u);
    const bool ok = (__atomic_load_n(&gWatchdogNvramOk, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t cnt = __atomic_load_n(&gWatchdogArmedCount, __ATOMIC_ACQUIRE);
    const bool parked = (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u);
    const bool persistenceProven = (__atomic_load_n(&gWatchdogPersistenceProven, __ATOMIC_ACQUIRE) != 0u);
    char sigSnap[kWatchdogSigMaxLen + 1u] {};
    strlcpy(sigSnap, gWatchdogCurrentSig, sizeof(sigSnap));
    if (gWatchdogLock) IOLockUnlock(gWatchdogLock);

    if (parked) return false;
    if (owner) {
        owner->setProperty("Garnet,WatchdogPersistence", persistenceProven ? "proven" : "unproven");
        if (sigSnap[0] != '\0') owner->setProperty("Garnet,WatchdogBuildSig", sigSnap);
        const uint32_t gate = __atomic_load_n(&gWatchdogAccelGate, __ATOMIC_ACQUIRE);
        if (wdBypass) {
            owner->setProperty("Garnet,Watchdog", "bypassed");
        } else if (gate == static_cast<uint32_t>(WatchdogAccelGate::Parked) ||
                   gate == static_cast<uint32_t>(WatchdogAccelGate::TimedOut)) {
            owner->setProperty("Garnet,Watchdog", "parked");
        } else if (standby) {
            owner->setProperty("Garnet,Watchdog", "standby");
        } else {
            owner->setProperty("Garnet,Watchdog", ok ? "armed" : "unavailable");
            if (ok && cnt > 0u) {
                owner->setProperty("Garnet,WatchdogCount", static_cast<uint64_t>(cnt), 32);
                owner->setProperty("Garnet,WatchdogFailCount", static_cast<uint64_t>(cnt), 32);
            }
        }
    }
    return true;
}

bool garnet_recheck_boot_watchdog_after_mount(IOService *owner) {
    ensure_driver_locks();
    if (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }

    uint32_t wdArg = 1u;
    const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    if (wdBypass) {
        return true;
    }
    // Also called when the PSP is brought up again after sleep. The boot decision is final by then,
    // and refusing here would take the display away from a boot that only lost acceleration.
    if (__atomic_load_n(&gWatchdogAccelGate, __ATOMIC_ACQUIRE) !=
        static_cast<uint32_t>(WatchdogAccelGate::Pending)) {
        return true;
    }

    if (gWatchdogLock) IOLockLock(gWatchdogLock);
    if (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u) {
        if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
        return false;
    }
    const bool persistenceProven = (__atomic_load_n(&gWatchdogPersistenceProven, __ATOMIC_ACQUIRE) != 0u);
    if (persistenceProven) {
        if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
        return true;
    }
    char sigSnap[kWatchdogSigMaxLen + 1u] {};
    strlcpy(sigSnap, gWatchdogCurrentSig, sizeof(sigSnap));
    if (gWatchdogLock) IOLockUnlock(gWatchdogLock);

    // Read disk strikes outside gWatchdogLock. With embedded firmware nothing is mounted yet and
    // this reads 0; garnet_watchdog_accel_gate_poll() decides later. Otherwise park before any
    // PSP/GMC/SMU/MES/SDMA/VCN/DCN/Metal bring-up if >= threshold.
    const uint32_t diskStrikes = read_watchdog_disk_strikes(sigSnap);
    if (!garnet_watchdog_should_park_after_mount(false, false, diskStrikes)) {
        return true;
    }

    if (gWatchdogLock) IOLockLock(gWatchdogLock);
    __atomic_store_n(&gWatchdogParkedThisBoot, 1u, __ATOMIC_RELEASE);
    if (gWatchdogLock) IOLockUnlock(gWatchdogLock);

    if (owner) {
        owner->setProperty("Garnet,Watchdog", "parked");
        owner->setProperty("Garnet,WatchdogPersistence", "unproven");
        owner->setProperty("Garnet,WatchdogCount", static_cast<uint64_t>(diskStrikes), 32);
        owner->setProperty("Garnet,WatchdogFailCount", static_cast<uint64_t>(diskStrikes), 32);
        if (sigSnap[0] != '\0') owner->setProperty("Garnet,WatchdogBuildSig", sigSnap);
    }
    RDNA4LOG("watchdog: parked after rootfs mount before PSP/GPU bring-up (diskStrikes=%u)", diskStrikes);
    return false;
}

bool garnet_watchdog_accel_gate_open(void) {
    return __atomic_load_n(&gWatchdogAccelGate, __ATOMIC_ACQUIRE) ==
           static_cast<uint32_t>(WatchdogAccelGate::Open);
}

WatchdogAccelGate garnet_watchdog_accel_gate_poll(IOService *owner, uint32_t waitedMs, uint32_t budgetMs) {
    const auto settled = static_cast<WatchdogAccelGate>(
        __atomic_load_n(&gWatchdogAccelGate, __ATOMIC_ACQUIRE));
    if (settled != WatchdogAccelGate::Pending) return settled;

    uint32_t wdArg = 1u;
    const bool bypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    const bool proven = (__atomic_load_n(&gWatchdogPersistenceProven, __ATOMIC_ACQUIRE) != 0u);
    WatchdogDiskStatus status = WatchdogDiskStatus::NotMounted;
    uint32_t prior = 0u;
    if (!proven && !bypass) {
        char sigSnap[kWatchdogSigMaxLen + 1u] {};
        if (gWatchdogLock) IOLockLock(gWatchdogLock);
        strlcpy(sigSnap, gWatchdogCurrentSig, sizeof(sigSnap));
        if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
        WatchdogStrikeRecord rec {};
        status = read_watchdog_disk_record(&rec);
        prior = garnet_watchdog_prior_strikes(
            rec, __atomic_load_n(&gWatchdogBootId, __ATOMIC_ACQUIRE), sigSnap);
    }
    const WatchdogAccelGate gate =
        garnet_watchdog_accel_gate_step(proven, bypass, status, prior, waitedMs, budgetMs);
    const char *gateName = garnet_watchdog_accel_gate_name(gate);
    if (gate == WatchdogAccelGate::Pending) {
        if (owner && waitedMs == 0u) owner->setProperty("Garnet,WatchdogGate", gateName);
        return gate;
    }
    __atomic_store_n(&gWatchdogAccelGate, static_cast<uint32_t>(gate), __ATOMIC_RELEASE);

    const char *source = proven ? "nvram" : (bypass ? "bypass" : garnet_watchdog_disk_status_name(status));
    if (owner) {
        // gWatchdogParkedThisBoot stays clear: it would make the primary framebuffer refuse to start.
        if (gate != WatchdogAccelGate::Open) owner->setProperty("Garnet,Watchdog", "parked");
        if (gate == WatchdogAccelGate::Parked) {
            owner->setProperty("Garnet,WatchdogCount", static_cast<uint64_t>(prior), 32);
            owner->setProperty("Garnet,WatchdogFailCount", static_cast<uint64_t>(prior), 32);
        }
        owner->setProperty("Garnet,WatchdogGateSource", source);
        owner->setProperty("Garnet,WatchdogGateWaitMs", static_cast<uint64_t>(waitedMs), 32);
        owner->setProperty("Garnet,WatchdogGate", gateName);
    }
    RDNA4LOG("watchdog: acceleration gate %s after %u ms (source=%s priorStrikes=%u uptime=%llu ms)",
             gateName, waitedMs, source, prior,
             static_cast<unsigned long long>(core_now_ns() / 1000000ull));
    return gate;
}

bool garnet_park_boot_watchdog_nvram(void) {
    __atomic_store_n(&gWatchdogParkedThisBoot, 1u, __ATOMIC_RELEASE);
    const uint32_t cur = read_watchdog_nvram_count();
    if (cur >= kWatchdogParkThreshold) {
        return true;
    }
    if (!write_watchdog_nvram_count(kWatchdogParkThreshold)) {
        return false;
    }
    return read_watchdog_nvram_count() >= kWatchdogParkThreshold;
}

bool garnet_boot_watchdog_is_parked(uint32_t *outCount) {
    ensure_driver_locks();
    uint32_t wdArg = 1u;
    const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    if (gWatchdogLock) IOLockLock(gWatchdogLock);
    const bool wdParked = (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u);
    const bool wdArmed = !wdParked && (__atomic_load_n(&gWatchdogArmedThisBoot, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t wdCount = wdParked ? kWatchdogParkThreshold : (wdArmed ? 0u : read_watchdog_nvram_count());
    if (gWatchdogLock) IOLockUnlock(gWatchdogLock);
    if (outCount) *outCount = wdCount;
    if (wdBypass) return false;
    return wdParked || wdCount >= kWatchdogParkThreshold;
}

void garnet_boot_deadline_arm(uint32_t phase) {
    ensure_driver_locks();
    uint32_t wdArg = 1u;
    const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    uint32_t secArg = kBootDeadlineDefaultSec;
    const bool secPresent = PE_parse_boot_argn("garnet-boot-timeout", &secArg, sizeof(secArg));
    const uint32_t deadlineMs = garnet_boot_deadline_ms(secPresent, secArg, wdBypass);

    if (gBootDeadlineLock) IOLockLock(gBootDeadlineLock);
    __atomic_store_n(&gBootDeadlinePhase, phase, __ATOMIC_RELEASE);
    const uint32_t prev = __atomic_fetch_add(&gBootDeadlineDepth, 1u, __ATOMIC_ACQ_REL);
    if (prev == 0u) {
        gBootDeadlineBaseMs = deadlineMs;
        gBootDeadlineExplicit = secPresent;
        if (deadlineMs > 0u) {
            __atomic_store_n(&gBootDeadlineSec, deadlineMs / 1000u, __ATOMIC_RELEASE);
            if (!gBootDeadlineCall) {
                gBootDeadlineCall = thread_call_allocate(&boot_deadline_callback, nullptr);
            }
            if (gBootDeadlineCall) {
                uint64_t deadline = 0ull;
                clock_interval_to_deadline(deadlineMs, kMillisecondScale, &deadline);
                (void)thread_call_enter_delayed(gBootDeadlineCall, deadline);
            }
        }
    }
    if (gBootDeadlineLock) IOLockUnlock(gBootDeadlineLock);
}

static void garnet_boot_deadline_mark(uint32_t phase) {
    __atomic_store_n(&gBootDeadlinePhase, phase, __ATOMIC_RELEASE);
}

uint32_t garnet_boot_deadline_begin_fw_wait(uint32_t defaultBudgetMs) {
    ensure_driver_locks();
    uint32_t budgetMs = (defaultBudgetMs != 0u) ? defaultBudgetMs : garnet_fw::kFwMountWaitBudgetMs;
    if (gBootDeadlineLock) IOLockLock(gBootDeadlineLock);
    if (__atomic_load_n(&gBootDeadlineDepth, __ATOMIC_ACQUIRE) > 0u &&
        __atomic_load_n(&gBootDeadlineTripped, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gBootDeadlinePhase, kBootPhaseFwMount, __ATOMIC_RELEASE);
        const uint32_t baseMs = gBootDeadlineBaseMs;
        const bool explicitArg = gBootDeadlineExplicit;
        const uint32_t policyBudget = garnet_fw::effective_mount_wait_budget_ms(baseMs, explicitArg);
        if (policyBudget < budgetMs) budgetMs = policyBudget;
        const uint32_t extMs = garnet_boot_deadline_with_fw_wait_ms(baseMs, explicitArg, budgetMs);
        if (gBootDeadlineCall && extMs > baseMs) {
            __atomic_store_n(&gBootDeadlineSec, extMs / 1000u, __ATOMIC_RELEASE);
            uint64_t deadline = 0ull;
            clock_interval_to_deadline(extMs, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(gBootDeadlineCall, deadline);
        }
    }
    if (gBootDeadlineLock) IOLockUnlock(gBootDeadlineLock);
    return budgetMs;
}

void garnet_boot_deadline_end_fw_wait(uint32_t nextPhase) {
    ensure_driver_locks();
    if (gBootDeadlineLock) IOLockLock(gBootDeadlineLock);
    if (__atomic_load_n(&gBootDeadlineDepth, __ATOMIC_ACQUIRE) > 0u &&
        __atomic_load_n(&gBootDeadlineTripped, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gBootDeadlinePhase, nextPhase, __ATOMIC_RELEASE);
        if (gBootDeadlineCall && gBootDeadlineBaseMs > 0u && !gBootDeadlineExplicit) {
            __atomic_store_n(&gBootDeadlineSec, gBootDeadlineBaseMs / 1000u, __ATOMIC_RELEASE);
            uint64_t deadline = 0ull;
            clock_interval_to_deadline(gBootDeadlineBaseMs, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(gBootDeadlineCall, deadline);
        }
    }
    if (gBootDeadlineLock) IOLockUnlock(gBootDeadlineLock);
}

void garnet_boot_deadline_disarm(void) {
    ensure_driver_locks();
    if (gBootDeadlineLock) IOLockLock(gBootDeadlineLock);
    const uint32_t cur = __atomic_load_n(&gBootDeadlineDepth, __ATOMIC_ACQUIRE);
    if (cur > 0u) {
        __atomic_store_n(&gBootDeadlineDepth, cur - 1u, __ATOMIC_RELEASE);
        if (cur == 1u) {
            __atomic_store_n(&gBootDeadlinePhase, kBootPhaseComplete, __ATOMIC_RELEASE);
            if (gBootDeadlineCall) {
                (void)thread_call_cancel(gBootDeadlineCall);
            }
        }
    }
    if (gBootDeadlineLock) IOLockUnlock(gBootDeadlineLock);
}

IOService *garnet_driver_for_pci_reg_id_retained(uint64_t pciRegId) {
    if (!gInstanceRegistryLock || pciRegId == 0ull) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    GarnetDriver *d = static_cast<GarnetDriver *>(gGpuRegistry.driverForPciRegId(pciRegId));
    if (d && d != gReadyDriver) d = nullptr;
    if (d) d->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return d;
}

bool garnet_registry_claim_primary_fb(uint64_t pciRegId, IOService *fb, uint32_t *outIdx) {
    ensure_driver_locks();
    if (!gInstanceRegistryLock || !fb || pciRegId == 0ull) return false;
    IOPCIDevice *fbPci = OSDynamicCast(IOPCIDevice, fb->getProvider());
    const bool selfOwnsConsole = fbPci ? pci_owns_boot_console(fbPci) : false;
    const bool sibConsole = (fbPci && !selfOwnsConsole) ? sibling_rdna4_owns_boot_console(fbPci) : false;

    IOLockLock(gInstanceRegistryLock);
    // Fail-closed single-active-GPU gate with console-owner preference (P1-4):
    // allow FB to join its already-claimed PCI device or claim slot 0, but yield
    // to an unclaimed sibling RDNA4 device that owns the boot console.
    const bool alreadyClaimedForSelf =
        (gGpuRegistry.findByPciRegId(pciRegId) != garnet_inst::kInvalidGpuIndex);
    const bool otherGpuActive =
        (gGpuRegistry.occupiedSlotCount() != 0u) && !alreadyClaimedForSelf;
    const garnetboot::SingleGpuClaimVerdict verdict = garnetboot::single_gpu_claim_decide(
        otherGpuActive,
        selfOwnsConsole || alreadyClaimedForSelf,
        sibConsole);
    const bool ok = (verdict == garnetboot::SingleGpuClaimVerdict::Admit) &&
                    gGpuRegistry.claimPrimaryFb(pciRegId, fb, outIdx);
    IOLockUnlock(gInstanceRegistryLock);
    if (verdict == garnetboot::SingleGpuClaimVerdict::YieldToConsoleSibling) {
        RDNA4LOG("primary-fb: yielding non-console RDNA4 regId=%#llx to boot-console RDNA4 sibling",
                 static_cast<unsigned long long>(pciRegId));
    }
    return ok;
}

void garnet_registry_release_primary_fb(IOService *fb) {
    if (!fb) return;
    if (!gInstanceRegistryLock) {
        (void)gGpuRegistry.releasePrimaryFb(fb);
        return;
    }
    IOLockLock(gInstanceRegistryLock);
    (void)gGpuRegistry.releasePrimaryFb(fb);
    IOLockUnlock(gInstanceRegistryLock);
}

IOService *garnet_registry_primary_fb_retained(void) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    IOService *fb = static_cast<IOService *>(gGpuRegistry.primaryFb());
    if (fb) fb->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return fb;
}

IOService *garnet_registry_primary_fb_for_pci_retained(uint64_t pciRegId) {
    if (!gInstanceRegistryLock || pciRegId == 0ull) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    IOService *fb = static_cast<IOService *>(gGpuRegistry.primaryFbForPciRegId(pciRegId));
    if (fb) fb->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return fb;
}

IOService *garnet_registry_primary_fb_for_index_retained(uint32_t gpuIdx) {
    if (!gInstanceRegistryLock) return nullptr;
    IOLockLock(gInstanceRegistryLock);
    IOService *fb = static_cast<IOService *>(gGpuRegistry.primaryFbAt(gpuIdx));
    if (fb) fb->retain();
    IOLockUnlock(gInstanceRegistryLock);
    return fb;
}

bool garnet_registry_attach_dcn(uint32_t gpuIdx, void *dcnState) {
    if (!gInstanceRegistryLock) return false;
    IOLockLock(gInstanceRegistryLock);
    const bool ok = gGpuRegistry.attachDcnState(gpuIdx, dcnState);
    IOLockUnlock(gInstanceRegistryLock);
    return ok;
}

bool garnet_probe_admit_pci(IOPCIDevice *pci, const char *who,
                            const amdgpu::AsicInfo **outAsic,
                            uint16_t *outDevice, uint8_t *outRev) {
    if (!pci) return false;
    const uint32_t vd = pci->configRead32(kIOPCIConfigVendorID);
    const uint16_t vendor = static_cast<uint16_t>(vd & 0xFFFFu);
    const uint16_t device = static_cast<uint16_t>(vd >> 16);
    const uint8_t rev = static_cast<uint8_t>(pci->configRead32(kIOPCIConfigRevisionID) & 0xFFu);
    if (vendor != 0x1002u) return false;
    const amdgpu::AsicInfo *info = amdgpu::asic_from_pci(vendor, device);

    uint32_t garnetArg = 1u;
    const bool garnetPresent = PE_parse_boot_argn("garnet", &garnetArg, sizeof(garnetArg));
    // Non-Garnet XNU boot-args use named constants (matching GarnetPrimaryFbCore.cpp)
    // so bootargs_alias_test validates every Garnet boot-arg literal has a legacy alias.
    static constexpr char kSafeBootArg[]      = "-x";
    static constexpr char kRp0BootArg[]       = "rp0";
    static constexpr char kRootDmgArg[]       = "root-dmg";
    static constexpr char kAuthRootDmgArg[]   = "auth-root-dmg";
    static constexpr char kContainerDmgArg[]  = "container-dmg";
    uint32_t safeFlag = 0u;
    const bool safeBoot = PE_parse_boot_argn(kSafeBootArg, &safeFlag, sizeof(safeFlag));
    uint32_t rpFlag = 0u;
    char dmgTmp[16] {};
    const bool recoveryOrInstaller =
        PE_parse_boot_argn(kRp0BootArg, &rpFlag, sizeof(rpFlag)) ||
        PE_parse_boot_argn(kRp0BootArg, dmgTmp, sizeof(dmgTmp)) ||
        PE_parse_boot_argn(kRootDmgArg, dmgTmp, sizeof(dmgTmp)) ||
        PE_parse_boot_argn(kAuthRootDmgArg, dmgTmp, sizeof(dmgTmp)) ||
        PE_parse_boot_argn(kContainerDmgArg, dmgTmp, sizeof(dmgTmp));
    uint32_t safeOptInArg = 0u;
    const bool safeOptInPresent = PE_parse_boot_argn("garnet-safe", &safeOptInArg, sizeof(safeOptInArg));
    const bool garnetSafeOptIn = garnetboot::safe_opt_in_enabled(safeOptInPresent, safeOptInArg);

    uint32_t wdArg = 1u;
    const bool wdBypass = PE_parse_boot_argn("garnet-watchdog", &wdArg, sizeof(wdArg)) && wdArg == 0u;
    const bool wdParked = (__atomic_load_n(&gWatchdogParkedThisBoot, __ATOMIC_ACQUIRE) != 0u);
    const bool wdArmed = !wdParked && (__atomic_load_n(&gWatchdogArmedThisBoot, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t wdCount = wdParked ? kWatchdogParkThreshold : (wdArmed ? 0u : read_watchdog_nvram_count());

    const garnetboot::ProbeGateIn gateIn {
        garnetPresent,
        garnetArg,
        info != nullptr,
        amdgpu::asic_is_kicker(device, rev),
        info ? amdgpu::fw_chip_complete(info) : false,
        wdBypass,
        wdArmed,
        wdCount,
        safeBoot,
        recoveryOrInstaller,
        garnetSafeOptIn,
    };
    const garnetboot::ProbeVerdict verdict = garnetboot::probe_gate(gateIn);
    if (verdict != garnetboot::ProbeVerdict::Admit) {
        if (info || verdict != garnetboot::ProbeVerdict::UnsupportedPci) {
            RDNA4LOG("%s: declined PCI 1002:%04x rev 0x%02x (%s, watchdog=%u)",
                     who ? who : "probe", device, rev, probe_verdict_name(verdict), wdCount);
        }
        return false;
    }

    if (outAsic) *outAsic = info;
    if (outDevice) *outDevice = device;
    if (outRev) *outRev = rev;
    const char *cardName = amdgpu::asic_pci_name_rev(info, device, rev);
    RDNA4LOG("%s: admitted PCI 1002:%04x rev 0x%02x (%s)",
             who ? who : "probe", device, rev, cardName ? cardName : "RDNA4");
    return true;
}

bool rdna4_vram_read_mm(uint64_t vramOffset, uint32_t *dst, uint32_t dwords) {
    GarnetDriver *d = retain_active_driver();
    if (!d) return false;
    const bool ok = d->vramReadMM(vramOffset, dst, dwords);
    d->release();
    return ok;
}

bool rdna4_vram_write_mm(uint64_t vramOffset, const uint32_t *src, uint32_t dwords) {
    GarnetDriver *d = retain_active_driver();
    if (!d) return false;
    const bool ok = d->vramWriteMM(vramOffset, src, dwords);
    d->release();
    return ok;
}

static volatile uint32_t gSdmaDccDefaultDone { 0u };
static bool gSdmaDccCaptured { false };
static uint32_t gSdmaDccRestore { 0u };
static bool gSdma1DccCaptured { false };
static uint32_t gSdma1DccRestore { 0u };

void rdna4_sdmadcc_reset(void) {
    __atomic_store_n(&gSdmaDccDefaultDone, 0u, __ATOMIC_RELEASE);
}

void rdna4_sdmadcc_default(void) {
    if (__atomic_load_n(&gSdmaDccDefaultDone, __ATOMIC_ACQUIRE) != 0u) {
        RDNA4LOG("sdmadcc: DEFAULT already handled for current hardware epoch - no second write");
        return;
    }
    uint32_t ba = 1u;
    const bool present = PE_parse_boot_argn("garnet-sdmadcc", &ba, sizeof(ba));
    if (!rdna4_sdma_dcc_default_on(present, ba)) {
        __atomic_store_n(&gSdmaDccDefaultDone, 1u, __ATOMIC_RELEASE);
        RDNA4LOG("sdmadcc: DEFAULT SKIPPED - garnet-sdmadcc=0");
        return;
    }
    GarnetDriver *d = retain_active_driver();
    if (!d || !d->deviceContext() || !d->deviceContext()->rmmio) {
        if (d) d->release();
        RDNA4LOG("sdmadcc: DEFAULT SKIPPED - no DeviceContext");
        return;
    }
    auto &dev = *d->deviceContext();
    if (!dev.ip.isResolved(amdgpu::IPBlock::GC, 0)) {
        d->release();
        RDNA4LOG("sdmadcc: DEFAULT SKIPPED - GC BASE_IDX 0 did not resolve");
        return;
    }
    {
        amdgpu::ScopedGfxOffGuard gfxGuard(dev);
        if (!gfxGuard.ok()) {
            RDNA4LOG("sdmadcc: DEFAULT SKIPPED - GFXOFF guard failed (0x%x)", gfxGuard.status());
        } else {
            const uint32_t gcBase0 = dev.ip.getBase(amdgpu::IPBlock::GC, 0);
            const uint32_t reg0 = gcBase0 + RDNA4_SDMA0_DCC_CNTL_OFF;
            const uint32_t before = d->mmioRead32(reg0);
            uint32_t sdma0Ok = 0u;
            if (before != 0xFFFFFFFFu) {
                if (!gSdmaDccCaptured) {
                    gSdmaDccRestore = before;
                    gSdmaDccCaptured = true;
                }
                const uint32_t target = rdna4_sdma_dcc_cleared(before);
                d->mmioWrite32(reg0, target);
                sdma0Ok = 1u;
                const uint32_t rb0 = d->mmioRead32(reg0);
                RDNA4LOG("sdmadcc: DEFAULT SDMA0_DCC_CNTL %#010x -> %#010x (mask %#x), read back %#010x %s",
                         before, target, (unsigned)RDNA4_DCC_NOPTE_COMP_EN_MASK, rb0,
                         (rb0 == target) ? "MATCH" : "MISMATCH");
            }
            const bool hasSdma1 = dev.ip.isResolved(amdgpu::IPBlock::SDMA1);
            uint32_t sdma1Ok = 0u;
            if (hasSdma1) {
                const uint32_t reg1 = gcBase0 + RDNA4_SDMA1_DCC_CNTL_OFF;
                const uint32_t before1 = d->mmioRead32(reg1);
                if (before1 != 0xFFFFFFFFu) {
                    if (!gSdma1DccCaptured) {
                        gSdma1DccRestore = before1;
                        gSdma1DccCaptured = true;
                    }
                    const uint32_t target1 = rdna4_sdma_dcc_cleared(before1);
                    d->mmioWrite32(reg1, target1);
                    sdma1Ok = 1u;
                    const uint32_t rb1 = d->mmioRead32(reg1);
                    RDNA4LOG("sdmadcc: DEFAULT SDMA1_DCC_CNTL %#010x -> %#010x (mask %#x), read back %#010x %s",
                             before1, target1, (unsigned)RDNA4_DCC_NOPTE_COMP_EN_MASK, rb1,
                             (rb1 == target1) ? "MATCH" : "MISMATCH");
                }
            }
            if (rdna4_sdma_dcc_all_applied(sdma0Ok, hasSdma1 ? 1u : 0u, sdma1Ok) != 0u) {
                __atomic_store_n(&gSdmaDccDefaultDone, 1u, __ATOMIC_RELEASE);
            }
        }
    }
    d->release();
}

// ---- GarnetDriver IOKit lifecycle ------------------------------------------
IOService *GarnetDriver::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (!garnet_probe_admit_pci(pci, "GarnetDriver::probe", &asicInfo, &pciDeviceId, &pciRevId)) {
        garnet_latebind::release_boot_fb_hold_for_pci(pci, /*triggerRematch=*/true);
        return nullptr;
    }
    pciVendor = 0x1002u;
    if (score) *score = garnetboot::probe_score_for_console(10000, pci_owns_boot_console(pci));
    return this;
}

bool GarnetDriver::start(IOService *provider) {
    if (!super::start(provider)) return false;
    IOPCIDevice *provPci = OSDynamicCast(IOPCIDevice, provider);
    auto releaseBootHoldOnFail = [&]() {
        if (provPci) {
            garnet_latebind::release_boot_fb_hold_for_pci(provPci, /*triggerRematch=*/true);
        }
    };
    if (provider && provider->getProperty("Garnet,TeardownQuarantined")) {
        RDNA4LOG("start: refusing quarantined PCI provider — cold reset required");
        releaseBootHoldOnFail();
        return false;
    }
    ensure_driver_locks();
    if (!gInstanceRegistryLock || !gWatchdogLock || !gBootDeadlineLock ||
        !gVramMmLock || !gMmIndexWindowLock) {
        releaseBootHoldOnFail();
        return false;
    }

    pciDevice = provPci;
    if (!pciDevice) return false;
    if (!garnet_probe_admit_pci(pciDevice, "GarnetDriver::start", &asicInfo, &pciDeviceId, &pciRevId)) {
        releaseBootHoldOnFail();
        return false;
    }
    pciVendor = 0x1002u;
    const uint64_t regId = pciDevice->getRegistryEntryID()
                               ? pciDevice->getRegistryEntryID()
                               : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pciDevice));

    // Bounded registry claim with fail-closed single-active-GPU admission gate
    // and console-owner preference (P1-4): yield a non-console RDNA4 GPU when an
    // unclaimed sibling RDNA4 IOPCIDevice owns PE_state.video.
    {
        const bool selfOwnsConsole = pci_owns_boot_console(pciDevice);
        const bool sibConsole = !selfOwnsConsole && sibling_rdna4_owns_boot_console(pciDevice);
        uint32_t claimedIdx = garnet_inst::kInvalidGpuIndex;
        garnetboot::SingleGpuClaimVerdict claimVerdict = garnetboot::SingleGpuClaimVerdict::DeclineOtherActive;
        bool claimed = false;

        IOLockLock(gInstanceRegistryLock);
        const bool otherGpuActive =
            (gGpuRegistry.activeDriverCount() != 0u) ||
            ((gGpuRegistry.occupiedSlotCount() != 0u) &&
             (gGpuRegistry.findByPciRegId(regId) == garnet_inst::kInvalidGpuIndex));
        claimVerdict = garnetboot::single_gpu_claim_decide(otherGpuActive, selfOwnsConsole, sibConsole);
        if (claimVerdict == garnetboot::SingleGpuClaimVerdict::Admit) {
            claimed = gGpuRegistry.claimDriver(
                regId, pciVendor, pciDeviceId, pciRevId, this, &bringup, asicInfo, &claimedIdx);
        }
        IOLockUnlock(gInstanceRegistryLock);
        if (!claimed) {
            if (claimVerdict == garnetboot::SingleGpuClaimVerdict::YieldToConsoleSibling) {
                RDNA4LOG("start: yielding non-console RDNA4 GPU 1002:%04x rev 0x%02x (regId=%#llx) to boot-console RDNA4 sibling",
                         pciDeviceId, pciRevId, static_cast<unsigned long long>(regId));
            } else {
                RDNA4LOG("start: declining secondary RDNA4 GPU 1002:%04x rev 0x%02x (active GPU gate / duplicate regId=%#llx)",
                         pciDeviceId, pciRevId, static_cast<unsigned long long>(regId));
            }
            releaseBootHoldOnFail();
            return false;
        }
        gpuIndex = claimedIdx;
        pciRegistryEntryId = regId;
        pciBdf = (static_cast<uint32_t>(pciDevice->getBusNumber()) << 16u) |
                 (static_cast<uint32_t>(pciDevice->getDeviceNumber()) << 8u) |
                 static_cast<uint32_t>(pciDevice->getFunctionNumber());
    }

    if (!amdgpu::asic_is_selected() || gpuIndex == 0u) {
        amdgpu::asic_select(asicInfo);
    }
    amdgpu::sysmem_ramtop_init();

    // Arm the NVRAM boot-failure watchdog and hard boot-hang deadline BEFORE
    // touching IOMapper::checkForSystemMapper() or GPU MMIO/BARs so any early
    // AppleVTD / system-mapper stall is still covered by recovery safeguards.
    if (!garnet_arm_boot_watchdog_once(this)) {
        RDNA4LOG("start: parked by boot watchdog before hardware bring-up");
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        releaseBootHoldOnFail();
        return false;
    }
    garnet_boot_deadline_arm(kBootPhaseDriverStart);

    // Bind device-level AppleVTD IOMapper (PCI Function 0) before any DMA allocation.
    // Fails closed if garnet-iommu=0 is set while macOS AppleVTD is active.
    const kern_return_t iommuKr = amdgpu::dma_mapper_init(pciDevice);
    setProperty("Garnet,IommuActive", amdgpu::dma_mapper_is_active());
    setProperty("Garnet,IommuDomainBound", amdgpu::dma_mapper_is_domain_bound());
    setProperty("Garnet,IommuMapperName", amdgpu::dma_mapper_name());
    setProperty("Garnet,IommuStatus", garnet_dma::mapper_mode_name(amdgpu::dma_mapper_mode()));
    if (iommuKr != kIOReturnSuccess) {
        RDNA4LOG("start: AppleVTD IOMapper init refused (kr=0x%x) — failing closed", (unsigned)iommuKr);
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }

    displayPeerLock = IOLockAlloc();
    pmLock          = IOLockAlloc();
    if (!displayPeerLock || !pmLock) {
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        releaseBootHoldOnFail();
        return false;
    }

    if (!amdgpu::gTlb83Lock) amdgpu::gTlb83Lock = IOLockAlloc();
    uint32_t tlb83Arg = 1u;
    (void)PE_parse_boot_argn("garnet-tlb83", &tlb83Arg, sizeof(tlb83Arg));
    __atomic_store_n(&amdgpu::gTlb83On,
                     rdna4_tlb83_boot_mode(amdgpu::gTlb83Lock != nullptr, tlb83Arg),
                     __ATOMIC_RELEASE);

    // Restore IA32_PAT PA6=WC (when garnet-pat-wc=1) BEFORE mapping WC BAR0.
    configurePatWcIfRequested();

    pciDevice->setMemoryEnable(true);
    pciDevice->setBusMasterEnable(true);

    // Publish NUL-terminated OSData "model" on provider so About This Mac /
    // Metal / System Information display the real GPU name.
    const char *cardName = amdgpu::asic_pci_name_rev(asicInfo, pciDeviceId, pciRevId);
    char modelBuf[64] {};
    if (cardName && strncmp(cardName, "AMD", 3) != 0) {
        snprintf(modelBuf, sizeof(modelBuf), "AMD Radeon %s", cardName);
    } else {
        strlcpy(modelBuf, cardName ? cardName : "AMD Radeon RX 9000 Series", sizeof(modelBuf));
    }
    if (OSData *modelData = OSData::withBytes(modelBuf, static_cast<unsigned int>(strlen(modelBuf) + 1u))) {
        pciDevice->setProperty("model", modelData);
        setProperty("model", modelData);
        modelData->release();
    }
    setProperty("Garnet,Version", GARNET_KEXT_VERSION_STR);
    setProperty("Garnet,Build", static_cast<uint64_t>(GARNET_KEXT_BUILD), 32);
    if (asicInfo) {
        setProperty("ASIC,Family", asicInfo->family);
        setProperty("ASIC,FirmwareEmbedded", amdgpu::fw_chip_complete(asicInfo));
    }
    setProperty("PCI,RevisionID", static_cast<uint64_t>(pciRevId), 8);
    setProperty("Garnet,GpuIndex", static_cast<uint64_t>(gpuIndex), 32);

    publishDisplayPeer(rdna4peer::kStateStarting);

    const uint64_t tBootStart = core_now_ns();
    garnet_boot_deadline_mark(kBootPhaseMapBars);
    if (!mapBars()) {
        RDNA4LOG("start: BAR mapping failed");
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }

    locateBootFramebuffer();
    latchHostRamTopAndPciBars();
    enablePcieAtomicReq();
    loadVfctAndAtomBoard();
    const uint64_t tAfterBars = core_now_ns();

    garnet_boot_deadline_mark(kBootPhaseIpDiscovery);
    if (!loadIpDiscovery()) {
        RDNA4LOG("start: IP discovery failed");
        unmapBars();
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }
    const uint64_t tAfterDisc = core_now_ns();

    // Verify BAR0 aperture vs MM_INDEX/MM_DATA BEFORE staging PSP firmware or initializing VRAM pools.
    garnet_boot_deadline_mark(kBootPhaseVerifyBar0);
    bar0Verified = verifyBar0VsMmWindow();
    setProperty("Garnet,ApertureCheck", bar0Verified ? "match" : "mismatch");
    if (!bar0Verified) {
        RDNA4LOG("start: BAR0 vs MM window verification failed — dropping BAR0 and aborting bringup");
        amdgpu::n1c_latch_bar0_conflict(true);
        bar0Phys = 0ull;
        bar0Limit = 0ull;
        vramBase = 0ull;
        unmapBars();
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }
    const uint64_t tAfterBar0 = core_now_ns();

    // Install WebKit/VT executable-mmap MACF allowlist hook before long hardware
    // init (PSP/bring-up/DCN) so early com.apple.WebKit.GPU launches never race it.
    garnet_boot_deadline_mark(kBootPhaseWebkit);
    garnet_webkit::install(this);

    // Arm deterministic BootKC IOBSD resource-matching notification so deferred
    // VFS work (webkit_mmap_hook, external firmware VFS loader, watchdog strikes)
    // triggers immediately when bsd_init() publishes IOBSD and mounts root.
    setupIobsdNotifier();

    garnet_boot_deadline_mark(kBootPhaseStagePsp);
    pspSosAlive = stagePSP();
    if (garnet_boot_watchdog_is_parked()) {
        RDNA4LOG("start: parked by post-mount boot watchdog before PSP/GPU/DCN bring-up");
        teardownIobsdNotifier();
        garnet_webkit::uninstall();
        unmapBars();
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }
    if (!firmwareReady) {
        RDNA4LOG("start: firmware unavailable — aborting bringup fail-closed");
        setProperty("Garnet,StartAbort", "firmware-unavailable");
        teardownIobsdNotifier();
        garnet_webkit::uninstall();
        unmapBars();
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }
    const uint64_t tAfterPsp = core_now_ns();

    if (!assembleDeviceContext()) {
        RDNA4LOG("start: assembleDeviceContext failed");
        teardownIobsdNotifier();
        garnet_webkit::uninstall();
        unmapBars();
        garnet_boot_deadline_disarm();
        amdgpu::dma_mapper_teardown();
        release_driver_slot(this);
        gpuIndex = garnet_inst::kInvalidGpuIndex;
        garnet_boot_cancel(this);
        releaseBootHoldOnFail();
        return false;
    }

    // Arm MSI interrupts before bringing up IH / CP / MES / VCN.
    (void)setupInterrupts();

    // Register sleep/wake interest BEFORE runStages() so bringup.gfxOffSleepObserved
    // is observed by apply_cg_and_gfxoff() (prevents garnet-gfxoff=1 staying blocked).
    garnet_boot_deadline_mark(kBootPhasePmInit);
    initPowerManagement();

    // Run full hardware bring-up ladder and boot VM self-test.
    garnet_boot_deadline_mark(kBootPhaseRunStages);
    runStages();
    publishInterruptCounters();
    const uint64_t tAfterStages = core_now_ns();

    // Initialize lockless ABI 5 thermal telemetry + ABI 6 async SMU/THM telemetry v2.
    telemThmBaseDw = devCtx.ip.isResolved(amdgpu::IPBlock::THM, 0)
                         ? devCtx.ip.getBase(amdgpu::IPBlock::THM, 0) : 0u;
    __atomic_store_n(&telemReady, (telemThmBaseDw != 0u && mmioBase != nullptr) ? 1u : 0u, __ATOMIC_RELEASE);
    amdgpu::telemetry_v2_init(devCtx, bringup.smu, telemThmBaseDw, bar5Size);
    amdgpu::telemetry_v2_sync_vram(&bringup);
    amdgpu::fan_init(this, devCtx, bringup.smu);
    smcOpsActivate();

    garnet_boot_deadline_mark(kBootPhaseDcnAttach);
    rdna4dcn::hdrRefWhiteInitBootArgs();
    rdna4dcn::hdrRefWhitePublishDriverSummary(this);
    rdna4dcn::attach(this);
    garnet::dcn::sharedDisplayHdcpController().attachDriver(this);

    // Mark display peer READY BEFORE exposing gReadyDriver so primary-fb / DDC-AUX
    // callers observing gReadyDriver immediately see an active display-peer gate.
    publishDisplayPeer(rdna4peer::kStateReady);

    // Publish ready singleton ONLY after hardware bring-up, DCN attach, and READY peer gate.
    IOLockLock(gInstanceRegistryLock);
    gReadyDriver = this;
    IOLockUnlock(gInstanceRegistryLock);

    // Opt-in MMHUB/DCN VMID 15 HUBP silicon probe (garnet-vmid15-probe=1).
    // Runs strictly after publishDisplayPeer(READY), gReadyDriver publication,
    // and rdna4dcn::bind(this) so MMHUB, display peer leases, and DCN HUBP/OTG
    // handles are all armed before probing.
    if (bringup.reached >= amdgpu::BringupStage::GMCInit) {
        uint32_t vmidProbeArg = 0u;
        const bool vmidProbePresent = PE_parse_boot_argn("garnet-vmid15-probe", &vmidProbeArg, sizeof(vmidProbeArg));
        if (garnetdispvm::probe_boot_arg_enabled(vmidProbePresent, vmidProbeArg)) {
            if (rdna4dcn::bind(this) == 0u) {
                const auto probeRes = amdgpu::run_mmhub_vmid15_probe(bringup);
                char probeBuf[160];
                snprintf(probeBuf, sizeof(probeBuf), "%s:%s:pf=0x%x:dcnvf=0x%x:uf=0x%x",
                         probeRes.passed ? "PASS" : "FAIL",
                         probeRes.reason ? probeRes.reason : "unknown",
                         probeRes.mmhubFaultStatus, probeRes.dcnVmFaultStatus, probeRes.hubpUnderflow);
                setProperty("Garnet,Vmid15Probe", probeBuf);
            } else {
                setProperty("Garnet,Vmid15Probe", "FAIL:dcn-bind-failed:pf=0x0:dcnvf=0x0:uf=0x0");
            }
        }
    }

    // Run optional DAL DMUB handoff (garnet-dmcub-fw=1) and populate the read-only
    // PMFW clock snapshot on default boots whenever SMU is online.
    rdna4dcn::handoffDalDmub(this);
    if (devCtx.smuOnline) {
        (void)rdna4dcn::dcn_dal_refresh_clock_snapshot(this, nullptr);
    }
    const uint64_t tAfterDcn = core_now_ns();

    // Retry WebKit/VT hook if early BootKC start ran before root VFS mounted.
    garnet_boot_deadline_mark(kBootPhaseWebkit);
    garnet_webkit::retry_deferred(this);

    // Optional BootKC latebind (no-op when GARNET_BOOTKC_LATEBIND=0).
    (void)garnet_latebind::on_driver_ready(this);
    setProperty("Garnet,BootKCLateBind", garnet_latebind::runtime_status_string());

    // Power management & S3 / Runtime PM controller.
    garnet_boot_deadline_mark(kBootPhasePmInit);
    initPowerManagement();

    // P0-2: Wire late-display HPD callback and DCN discovery display-candidate state
    // BEFORE notifying PrimaryFB and launching the boot sequencer so unlit-GOP /
    // non-console GPUs with a connected monitor arm display cleanly and headless
    // boots promote on first HPD connect.
    garnet_primary_fb_set_late_display_callback(&garnet_boot_note_hpd_display_available);
    {
        bool anyLitOtg = false;
        uint32_t hpdSenseMask = 0u;
        const bool hasDispCandidate =
            rdna4dcn::dcn_has_lit_otg_or_hpd(this, &anyLitOtg, &hpdSenseMask);
        noteDisplayCandidate(hasDispCandidate);
        setProperty("Garnet,DisplayCandidate", hasDispCandidate);
        setProperty("Garnet,DisplayLitOtg", anyLitOtg);
        setProperty("Garnet,DisplayHpdMask", static_cast<uint64_t>(hpdSenseMask), 32);
    }

    // Notify primary framebuffer BEFORE registerService() so hardware cursor, live EDID,
    // and VBL IRQ are armed before WindowServer unblocks.
    garnet_boot_deadline_mark(kBootPhaseFbNotify);
    garnet_primary_fb_notify_driver_ready(this);

    // Hold WindowServer busy right before registerService() until GarnetAccelerator links or caps at 15 s (AuxKC) / 45 s (BootKC).
    garnet_boot_hold(this);
    registerService();
    const uint64_t tBootDone = core_now_ns();

    auto deltaMs = [](uint64_t a, uint64_t b) -> uint32_t {
        return (b >= a) ? static_cast<uint32_t>((b - a) / 1000000ull) : 0u;
    };
    garnet_boot_deadline_disarm();
    RDNA4LOG("start: ready (build %u, vram %u MiB, stage %s) boot_ms total=%u bars=%u disc=%u bar0=%u psp=%u stages=%u dcn=%u fb=%u",
             GARNET_KEXT_BUILD, vramMB, amdgpu::stage_name(bringup.reached),
             deltaMs(tBootStart, tBootDone),
             deltaMs(tBootStart, tAfterBars),
             deltaMs(tAfterBars, tAfterDisc),
             deltaMs(tAfterDisc, tAfterBar0),
             deltaMs(tAfterBar0, tAfterPsp),
             deltaMs(tAfterPsp, tAfterStages),
             deltaMs(tAfterStages, tAfterDcn),
             deltaMs(tAfterDcn, tBootDone));

    // Launch asynchronous boot sequencer to link GarnetAccelerator.
    garnet_boot_run(this);
    return true;
}

bool GarnetDriver::willTerminate(IOService *provider, IOOptionBits options) {
    isStopping = true;
    smcOpsQuiesceAndDrain();
    clear_ready_driver(this);
    force_cancel_boot_deadline();
    garnet_boot_cancel(this);
    publishDisplayPeer(rdna4peer::kStateStopping);
    return super::willTerminate(provider, options);
}

void GarnetDriver::stop(IOService *provider) {
    isStopping = true;
    smcOpsQuiesceAndDrain();
    clear_ready_driver(this);
    garnet_primary_fb_set_late_display_callback(nullptr);
    free_boot_deadline_call();
    garnet_boot_cancel(this);
    publishDisplayPeer(rdna4peer::kStateStopping);

    // Detect surprise Thunderbolt/eGPU hot-unplug (PCI vendor reads 0xFFFF) so
    // teardown skips hardware MMIO register polling that would stall for seconds.
    const bool linkAlive = pciDevice && (pciDevice->configRead16(kIOPCIConfigVendorID) != 0xFFFFu);

    if (linkAlive && devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
        amdgpu::fan_restore_auto();
    }
    amdgpu::fan_teardown();

    quiesceThermalTelemetry();
    amdgpu::telemetry_v2_teardown();
    amdgpu::gfx_off_set_telemetry_cb(nullptr, nullptr);
    amdgpu::gfx_off_set_transition_cb(nullptr, nullptr);
    amdgpu::gfx_off_set_activity_hooks(nullptr, nullptr, nullptr, nullptr);
    rdna4_sdmadcc_reset();
    teardownPowerManagement();

    // Disarm FAMS2 and discard any staged S3 eviction buffers before tearing down engines.
    garnet_primary_fb_disarm_fams2_for_sleep(this);
    amdgpu::n1c_s3_discard_evicted();

    amdgpu::smu_idle_dpm_stop(/*unclampGfxclk=*/false);
    if (linkAlive && devCtx.smuOnline && !devCtx.graphicsPowerQuarantined()) {
        (void)amdgpu::smu_teardown_unclamp_gfxclk(devCtx, bringup.smu);
    }

    // Disarm and drain MSI interrupts BEFORE tearing down n1c, VCN5, or DCN handlers.
    teardownInterrupts();

    garnet_accel_link::shutdown(this);
    amdgpu::mes_kern_gfx_shutdown(bringup);
    amdgpu::n1c_sdma_user_shutdown(bringup);
    amdgpu::n1c_shutdown();
    amdgpu::n1c_timeline_shutdown(bringup);
    amdgpu::trace_ring_teardown();
    if (linkAlive) {
        (void)amdgpu::vcn5::teardown(bringup);
    }
    rdna4dcn::primaryVblShutdown();
    rdna4dcn::primaryHpdShutdown();
    rdna4dcn::dmubHandoffShutdown();
    garnet::dcn::sharedDisplayHdcpController().detachDriver();
    rdna4dcn::detach(this);

    const bool leasesDrained = waitForDisplayLeasesAndReleasePrimary();
    publishDisplayPeer(rdna4peer::kStateStopped);

    teardownIobsdNotifier();
    garnet_latebind::on_driver_stop();
    garnet_webkit::uninstall();

    const kern_return_t tdKr = linkAlive
        ? (leasesDrained ? amdgpu::bringup_teardown(bringup) : kIOReturnBusy)
        : kIOReturnSuccess;
    if (leasesDrained && tdKr == kIOReturnSuccess) {
        amdgpu::dma_mapper_teardown();
        if (linkAlive) {
            restorePcieAtomicReq();
        }
        unmapBars();
    } else {
        if (provider) provider->setProperty("Garnet,TeardownQuarantined", true);
        setProperty("Garnet,TeardownQuarantined", true);
        retain();
        RDNA4LOG("stop: teardown incomplete (leasesDrained=%u kr=0x%x) — quarantined, retaining BAR mappings",
                 leasesDrained ? 1u : 0u, (unsigned)tdKr);
    }

    amdgpu::ip_dispatch_unregister_gpu(engineHandle);
    bringup.v030IpDispatchActive = false;
    bringup.v030IpOps = garnet::v030::ResolvedIpOps {};
    release_driver_slot(this);
    gpuIndex = garnet_inst::kInvalidGpuIndex;

    super::stop(provider);
}

void GarnetDriver::free(void) {
    teardownIobsdNotifier();
    garnet_primary_fb_set_late_display_callback(nullptr);
    amdgpu::ip_dispatch_unregister_gpu(engineHandle);
    bringup.v030IpDispatchActive = false;
    bringup.v030IpOps = garnet::v030::ResolvedIpOps {};
    release_driver_slot(this);
    gpuIndex = garnet_inst::kInvalidGpuIndex;
    amdgpu::fw_release_runtime();
    if (discBuf) {
        IOFree(discBuf, discBufSize);
        discBuf = nullptr;
        discBufSize = 0u;
    }
    if (vfctCopy) {
        IOFree(vfctCopy, vfctSize);
        vfctCopy = nullptr;
        vfctSize = 0u;
    }
    if (displayPeerLock) { IOLockFree(displayPeerLock); displayPeerLock = nullptr; }
    if (pmLock)          { IOLockFree(pmLock);          pmLock = nullptr; }
    super::free();
}

// ---- User-client & platform-function dispatch ------------------------------
IOReturn GarnetDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                     OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (isStopping) return kIOReturnNotReady;

    if (type == RDNA4N_UC_TYPE) {
        IOAccelGarnetNativeClient *nc = IOAccelGarnetNativeClient::create(
            this, owningTask, securityID, type, rdna4native::policy::kRouteBringup);
        if (!nc) return kIOReturnNotPrivileged;
        *handler = nc;
        return kIOReturnSuccess;
    }

    if (type == 0u || type == RDNA4_UC_TYPE_TELEMETRY) {
        const bool readOnly = (type == RDNA4_UC_TYPE_TELEMETRY);
        GarnetUserClient *uc = GarnetUserClient::withDriver(this, owningTask, readOnly);
        if (!uc) return kIOReturnNotPrivileged;
        if (!uc->attach(this) || !uc->start(this)) {
            uc->detach(this);
            uc->release();
            return kIOReturnError;
        }
        *handler = uc;
        return kIOReturnSuccess;
    }

    (void)properties;
    return kIOReturnUnsupported;
}

void GarnetDriver::smcOpsActivate() {
    const uint32_t slotIdx = (gpuIndex < garnet_inst::kMaxGarnetGpus) ? gpuIndex : 0u;
    SmcOpsSlot &slot = gSmcSlots[slotIdx];
    uint32_t nextEpoch = __atomic_add_fetch(&slot.epoch, 1u, __ATOMIC_SEQ_CST);
    if (nextEpoch == 0u) {
        nextEpoch = __atomic_add_fetch(&slot.epoch, 1u, __ATOMIC_SEQ_CST);
    }
    const uint64_t token = (static_cast<uint64_t>(slotIdx) << 32u) | static_cast<uint64_t>(nextEpoch);
    slot.ops.v1.magic          = GARNET_SMC_OPS_MAGIC;
    slot.ops.v1.version        = GARNET_SMC_OPS_VERSION_V2;
    slot.ops.v1.struct_size    = static_cast<uint32_t>(sizeof(GarnetSmcOpsV2));
    slot.ops.v1.flags          = 0u;
    slot.ops.v1.ctx            = reinterpret_cast<void *>(static_cast<uintptr_t>(token));
    slot.ops.v1.read_telemetry = &smc_ops_read_telemetry;
    slot.ops.v1.read_fan       = &smc_ops_read_fan;
    slot.ops.v1.request_fan    = &smc_ops_request_fan;
    slot.ops.gpu_index         = slotIdx;
    slot.ops.pci_bdf           = pciBdf;
    // Primary GPU owns global telemetry/fan modules; secondary slots fail closed until per-GPU telemetry attaches.
    __atomic_store_n(&slot.hasTelemetry, (slotIdx == 0u) ? 1u : 0u, __ATOMIC_RELEASE);
    smcSlotIndex = slotIdx;
    __atomic_store_n(&slot.active, 1u, __ATOMIC_SEQ_CST);
}

void GarnetDriver::smcOpsQuiesceAndDrain() {
    const uint32_t slotIdx = (smcSlotIndex < garnet_inst::kMaxGarnetGpus) ? smcSlotIndex : gpuIndex;
    if (slotIdx >= garnet_inst::kMaxGarnetGpus) return;
    SmcOpsSlot &slot = gSmcSlots[slotIdx];
    __atomic_store_n(&slot.active, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&slot.hasTelemetry, 0u, __ATOMIC_SEQ_CST);
    (void)__atomic_add_fetch(&slot.epoch, 1u, __ATOMIC_SEQ_CST);
    for (uint32_t ms = 0u; ms < 2000u; ++ms) {
        if (__atomic_load_n(&slot.inFlight, __ATOMIC_SEQ_CST) == 0u) break;
        IOSleep(1);
    }
    smcSlotIndex = garnet_inst::kInvalidGpuIndex;
}

IOReturn GarnetDriver::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                            void *param1, void *param2, void *param3, void *param4) {
    if (functionName && strcmp(functionName->getCStringNoCopy(), GARNET_METAL_FN_SYMBOL) == 0) {
        if (!param1) return kIOReturnBadArgument;
        *static_cast<const GarnetMetalOps **>(param1) = garnet_accel_link::ops();
        return kIOReturnSuccess;
    }
    if (functionName && strcmp(functionName->getCStringNoCopy(), GARNET_SMC_FN_SYMBOL) == 0) {
        if (!param1) return kIOReturnBadArgument;
        const uint32_t slotIdx = smcSlotIndex;
        if (isStopping || slotIdx >= garnet_inst::kMaxGarnetGpus ||
            __atomic_load_n(&gSmcSlots[slotIdx].active, __ATOMIC_ACQUIRE) == 0u) {
            return kIOReturnNotReady;
        }
        *static_cast<const GarnetSmcOpsV1 **>(param1) = &gSmcSlots[slotIdx].ops.v1;
        return kIOReturnSuccess;
    }
    return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// ---- Console geometry, VFCT, AtomBIOS accessors ----------------------------
bool GarnetDriver::consoleGeometry(uint64_t *off, uint64_t *len,
                                   uint32_t *w, uint32_t *h, uint32_t *row) const {
    if (bootFbPhys == 0ull || bar0Phys == 0ull || bootFbPhys < bar0Phys) return false;
    uint32_t curW = 0u, curH = 0u, curRow = 0u;
    bool coherent = false;
    for (uint32_t tries = 0u; tries < 64u; ++tries) {
        const uint32_t s0 = __atomic_load_n(&bootFbSeq, __ATOMIC_ACQUIRE);
        if ((s0 & 1u) != 0u) continue;
        curW   = __atomic_load_n(&bootFbWidth, __ATOMIC_RELAXED);
        curH   = __atomic_load_n(&bootFbHeight, __ATOMIC_RELAXED);
        curRow = __atomic_load_n(&bootFbRowBytes, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&bootFbSeq, __ATOMIC_RELAXED) == s0) {
            coherent = true;
            break;
        }
    }
    if (!coherent || curW == 0u || curH == 0u || curRow == 0u) return false;
    const uint64_t rel = bootFbPhys - bar0Phys;
    // Exact active pixel surface bytes (rowBytes * height) required by rdna4primary::valid(),
    // while bootFbSize may include full-BAR linear aperture headroom below vramBase.
    const uint64_t fbBytes = static_cast<uint64_t>(curRow) * static_cast<uint64_t>(curH);
    if (fbBytes == 0ull || (bootFbSize != 0ull && fbBytes > bootFbSize)) return false;
    if (rel > bar0Size || fbBytes > bar0Size - rel) return false;
    if (off) *off = rel;
    if (len) *len = fbBytes;
    if (w)   *w   = curW;
    if (h)   *h   = curH;
    if (row) *row = curRow;
    return true;
}

bool GarnetDriver::updateConsoleGeometry(uint32_t newW, uint32_t newH, uint32_t newRow) {
    if (bootFbPhys == 0ull || bar0Phys == 0ull || bootFbPhys < bar0Phys) return false;
    if (newW == 0u || newH == 0u || static_cast<uint64_t>(newRow) < static_cast<uint64_t>(newW) * 4ull) {
        return false;
    }
    const uint64_t rel = bootFbPhys - bar0Phys;
    const uint64_t fbBytes = static_cast<uint64_t>(newRow) * static_cast<uint64_t>(newH);
    if (fbBytes == 0ull || (bootFbSize != 0ull && fbBytes > bootFbSize)) return false;
    if (rel > bar0Size || fbBytes > bar0Size - rel) return false;
    if (vramBase != 0ull && (rel > vramBase || fbBytes > vramBase - rel)) return false;

    const uint32_t seq = __atomic_load_n(&bootFbSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&bootFbSeq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&bootFbWidth, newW, __ATOMIC_RELAXED);
    __atomic_store_n(&bootFbHeight, newH, __ATOMIC_RELAXED);
    __atomic_store_n(&bootFbRowBytes, newRow, __ATOMIC_RELAXED);
    __atomic_store_n(&bootFbSeq, seq + 2u, __ATOMIC_RELEASE);
    return true;
}

bool GarnetDriver::validatedVfctRom(const uint8_t **outData, uint32_t *outSize) const {
    if (!vfctCopy || vfctSize == 0u) return false;
    if (outData) *outData = vfctCopy;
    if (outSize) *outSize = static_cast<uint32_t>(vfctSize);
    return true;
}

bool GarnetDriver::validatedAtomBoard(rdna4atom::Board *out) const {
    if (!atomBoardOk || !out) return false;
    *out = atomBoard;
    return true;
}

// ---- Lockless cached ABI 5 thermal telemetry (>= 2 s rate limit, 0 SMU RPCs) -
IOReturn GarnetDriver::readThermalTelemetry(int32_t *tempC, uint32_t *fanRpm, uint32_t *validMask) {
    if (!tempC || !fanRpm || !validMask) return kIOReturnBadArgument;
    *tempC = 0;
    *fanRpm = 0u;
    *validMask = 0u;

    if (__atomic_load_n(&telemReady, __ATOMIC_SEQ_CST) == 0u || !mmioBase || telemThmBaseDw == 0u) {
        return kIOReturnNotReady;
    }
    if (devCtx.graphicsPowerQuarantined() || amdgpu::n1c_hung() || s3SuspendedOrQuarantined()) {
        return kIOReturnNotReady;
    }

    const uint64_t nowNs = core_now_ns();
    constexpr uint64_t kCacheTtlNs = 2000000000ull; // >= 2 s rate limit
    const uint64_t prevNs = __atomic_load_n(&telemLastNs, __ATOMIC_ACQUIRE);

    if (prevNs == 0ull || nowNs < prevNs || (nowNs - prevNs) >= kCacheTtlNs) {
        uint32_t exp = 0u;
        if (__atomic_compare_exchange_n(&telemRefreshing, &exp, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (__atomic_load_n(&telemReady, __ATOMIC_SEQ_CST) != 0u &&
                !devCtx.graphicsPowerQuarantined() && !s3SuspendedOrQuarantined()) {
                uint32_t tempOff = 0u, tachOff = 0u;
                if (garnetthm::reg_byte_offset(telemThmBaseDw, amdgpu::THMRegs::TCON_CUR_TMP, bar5Size, &tempOff) &&
                    garnetthm::reg_byte_offset(telemThmBaseDw, amdgpu::THMRegs::CG_TACH_STATUS, bar5Size, &tachOff)) {
                    const uint32_t rawT = mmioBase[tempOff >> 2];
                    const uint32_t rawF = mmioBase[tachOff >> 2];
                    int32_t t = 0;
                    uint32_t f = 0u;
                    uint32_t mask = 0u;
                    if (garnetthm::decode_temp_c(rawT, &t)) {
                        __atomic_store_n(&telemTempC, t, __ATOMIC_RELAXED);
                        mask |= GARNET_TELEM_TEMP;
                    }
                    if (garnetthm::decode_fan_rpm(rawF, &f)) {
                        __atomic_store_n(&telemFanRpm, f, __ATOMIC_RELAXED);
                        mask |= GARNET_TELEM_FAN;
                    }
                    __atomic_store_n(&telemValidMask, mask, __ATOMIC_RELEASE);
                    __atomic_store_n(&telemLastNs, nowNs, __ATOMIC_RELEASE);
                }
            }
            __atomic_store_n(&telemRefreshing, 0u, __ATOMIC_RELEASE);
        }
    }

    const uint32_t mask = __atomic_load_n(&telemValidMask, __ATOMIC_ACQUIRE);
    if (mask == 0u) return kIOReturnNotReady;
    *tempC = __atomic_load_n(&telemTempC, __ATOMIC_RELAXED);
    *fanRpm = __atomic_load_n(&telemFanRpm, __ATOMIC_RELAXED);
    *validMask = mask;
    return kIOReturnSuccess;
}

void GarnetDriver::quiesceThermalTelemetry() {
    __atomic_store_n(&telemReady, 0u, __ATOMIC_SEQ_CST);
    uint32_t spins = 0u;
    while (__atomic_load_n(&telemRefreshing, __ATOMIC_SEQ_CST) != 0u) {
        if (spins++ < 100u) IODelay(10);
        else IOSleep(1);
    }
}

// ---- BootKC deterministic IOBSD deferred-VFS notification ------------------
namespace garnet_vfs {

void notify_iobsd_published() {
    __atomic_store_n(&gIobsdSignaled, 1u, __ATOMIC_RELEASE);
    if (gIobsdWaitLock) {
        IOLockLock(gIobsdWaitLock);
        IOLockWakeup(gIobsdWaitLock, &gIobsdWakeEvent, /*oneThread=*/false);
        IOLockUnlock(gIobsdWaitLock);
    }
}

void wait_iobsd_or_sleep_ms(uint32_t ms) {
    if (ms == 0u) return;
    if (__atomic_load_n(&gIobsdSignaled, __ATOMIC_ACQUIRE) != 0u || !gIobsdWaitLock) {
        IOSleep(ms);
        return;
    }
    AbsoluteTime deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    IOLockLock(gIobsdWaitLock);
    if (__atomic_load_n(&gIobsdSignaled, __ATOMIC_ACQUIRE) == 0u) {
        (void)IOLockSleepDeadline(gIobsdWaitLock, &gIobsdWakeEvent, deadline, THREAD_UNINT);
    }
    IOLockUnlock(gIobsdWaitLock);
}

} // namespace garnet_vfs

bool GarnetDriver::iobsdMatchingTrampoline(void *target, void *, IOService *, IONotifier *) {
    auto *self = static_cast<GarnetDriver *>(target);
    garnet_vfs::notify_iobsd_published();
    if (!self) return true;
    if (self->iobsdVfsGate.on_iobsd_published()) {
        self->scheduleIobsdDeferredCall(0u);
    }
    return true;
}

void GarnetDriver::iobsdDeferredCallTrampoline(thread_call_param_t p0, thread_call_param_t) {
    auto *self = static_cast<GarnetDriver *>(p0);
    if (self) self->handleIobsdDeferredVfs();
}

void GarnetDriver::scheduleIobsdDeferredCall(uint32_t delayMs) {
    if (iobsdVfsGate.is_stopping()) return;
    thread_call_t call = __atomic_load_n(&iobsdDeferredCall, __ATOMIC_ACQUIRE);
    if (!call) return;
    if (__atomic_exchange_n(&iobsdCallPending, 1u, __ATOMIC_SEQ_CST) != 0u) return;
    if (iobsdVfsGate.is_stopping()) {
        __atomic_store_n(&iobsdCallPending, 0u, __ATOMIC_RELEASE);
        return;
    }
    if (delayMs > 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
        (void)thread_call_enter_delayed(call, deadline);
    } else {
        (void)thread_call_enter(call);
    }
}

void GarnetDriver::handleIobsdDeferredVfs() {
    if (!iobsdVfsGate.enter_dispatch()) {
        __atomic_store_n(&iobsdCallPending, 0u, __ATOMIC_RELEASE);
        return;
    }
    const auto act = iobsdVfsGate.try_claim_once(garnet_vfs::root_mounted());
    if (act == garnet_vfs::DeferredVfsAction::kRunOnce) {
        garnet_webkit::retry_deferred(this);
        setProperty("Garnet,IobsdVfsReady", true);
        RDNA4LOG("vfs: IOBSD published and root mounted — deferred BootKC VFS work triggered");
        __atomic_store_n(&iobsdCallPending, 0u, __ATOMIC_RELEASE);
    } else if (act == garnet_vfs::DeferredVfsAction::kDeferUntilRootMounted) {
        thread_call_t call = __atomic_load_n(&iobsdDeferredCall, __ATOMIC_ACQUIRE);
        if (call && !iobsdVfsGate.is_stopping()) {
            AbsoluteTime deadline = 0;
            clock_interval_to_deadline(50u, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(call, deadline);
        } else {
            __atomic_store_n(&iobsdCallPending, 0u, __ATOMIC_RELEASE);
        }
    } else {
        __atomic_store_n(&iobsdCallPending, 0u, __ATOMIC_RELEASE);
    }
    iobsdVfsGate.leave_dispatch();
}

void GarnetDriver::setupIobsdNotifier() {
    ensure_driver_locks();
    if (isStopping) return;
    iobsdVfsGate.reset();
    if (!iobsdVfsGate.mark_notifier_armed()) return;

    if (!__atomic_load_n(&iobsdDeferredCall, __ATOMIC_ACQUIRE)) {
        thread_call_t call = thread_call_allocate(&GarnetDriver::iobsdDeferredCallTrampoline, this);
        if (!call) {
            (void)iobsdVfsGate.begin_teardown();
            return;
        }
        __atomic_store_n(&iobsdDeferredCall, call, __ATOMIC_RELEASE);
    }

    OSDictionary *matching = IOService::resourceMatching("IOBSD");
    if (!matching) {
        teardownIobsdNotifier();
        return;
    }
    IONotifier *notifier = IOService::addMatchingNotification(
        gIOPublishNotification, matching,
        &GarnetDriver::iobsdMatchingTrampoline, this, nullptr, 0);
    matching->release();
    if (!notifier) {
        teardownIobsdNotifier();
        return;
    }
    __atomic_store_n(&iobsdNotifier, notifier, __ATOMIC_RELEASE);
    if (iobsdVfsGate.is_stopping()) {
        if (IONotifier *stale = __atomic_exchange_n(&iobsdNotifier, nullptr, __ATOMIC_ACQ_REL)) {
            stale->remove();
        }
    }
}

void GarnetDriver::teardownIobsdNotifier() {
    (void)iobsdVfsGate.begin_teardown();
    if (IONotifier *n = __atomic_exchange_n(&iobsdNotifier, nullptr, __ATOMIC_ACQ_REL)) {
        // IONotifier::remove() synchronously unregisters and releases its +1 retain.
        n->remove();
    }
    thread_call_t call = __atomic_load_n(&iobsdDeferredCall, __ATOMIC_ACQUIRE);
    if (call) {
        for (uint32_t spins = 0u; spins < 2000u; ++spins) {
            if (thread_call_cancel(call)) {
                __atomic_store_n(&iobsdCallPending, 0u, __ATOMIC_RELEASE);
            }
            if (__atomic_load_n(&iobsdCallPending, __ATOMIC_ACQUIRE) == 0u &&
                !iobsdVfsGate.has_in_flight()) {
                break;
            }
            IOSleep(1);
        }
        (void)thread_call_cancel(call);
        __atomic_store_n(&iobsdDeferredCall, nullptr, __ATOMIC_RELEASE);
        thread_call_free(call);
    }
}
