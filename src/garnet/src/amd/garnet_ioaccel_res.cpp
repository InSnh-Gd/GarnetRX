// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetResRegistry + refcounted GarnetSharedVramBo + GarnetOffsetProber
// kernel wiring + lock-safe GART-staged SDMA pageon/pageoff + GRNT ABI 2.2
// selectors 59 (IOACCEL_RES_IMPORT) and 60 (IOACCEL_RES_SYNC_STATE).
//
// Lock discipline (docs/INVARIANTS.md):
//   IOSurface::lockSurface -> deviceCacheControl -> pageoff (57) ->
//   gMetaInitLock (one-shot KC/OSMetaClass init; strictly OUTSIDE gResRegLock) ->
//   gResRegLock (leaf, ALWAYS dropped before wire/SDMA/wait/Ranks 0..4) ->
//   IOMemoryDescriptor::prepare (outside all Garnet locks) ->
//   gIoAccelStageLock -> ScopedGfxOffGuard (Rank 0) -> gVmidLock (Rank 2, first-use) ->
//   gSdmaLock (Rank 3) -> gTlbLock (Rank 4).

#include "garnet_ioaccel_res.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/task.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#ifndef FREAD
#define FREAD 0x0001
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0x0100
#endif
#ifndef VNODE_LOOKUP_NOFOLLOW
#define VNODE_LOOKUP_NOFOLLOW 0x0001
#endif

#include "../GarnetMetalOps.h"
#include "../webkit_mmap_hook.hpp"
#include "../webkit_mmap_hook_pure.h"
#include "amdgpu_log.h"
#include "amdgpu_sysmem.h"
#include "garnet_display_vm.h"
#include "native_disp.h"
#include "garnet_display_vm_pure.h"
#include "garnet_ioaccel_offsets_pure.h"
#include "garnet_ioaccel_res_pure.h"
#include "garnet_latch_pure.h"
#include "garnet_submit_internal.hpp"
#include "native_disp_pure.h"

#define IORES_LOG(fmt, ...) AMDGPU_LOG("ioaccel-res", fmt, ##__VA_ARGS__)

// Official com.apple.kpi.bsd anchors used for dual-anchor KASLR slide proof when
// dynamically resolving _pmap_find_phys, _kernel_pmap, and _proc_uniqueid from
// /System/Library/Kernels/kernel (zero hard-linked private/unsupported imports).
extern "C" {
proc_t current_proc(void);
int vn_getpath(vnode_t vp, char *pathbuf, int *len);
}

namespace amdgpu {
namespace ioaccel_res {

namespace {

using namespace garnet_ioaccel;

using garnet_pmap_t  = void *;
using PmapFindPhysFn = uint32_t (*)(garnet_pmap_t pmap, addr64_t va);
using ProcUniqueIdFn = uint64_t (*)(proc_t p);

// Shared by all processes. A surface without an entry has no shared VRAM and is copied on every use.
constexpr uint32_t kResTableCap         = 8192u;
constexpr uint32_t kVmTableCap          = 4096u;
constexpr uint32_t kStageMaxPages       = kPagingStageChunkBytes >> kPageShift; // 4096 pages = 16 MiB
constexpr uint32_t kStageBatchOpsCap    = 256u;
constexpr uint32_t kBar0BounceBytes     = 4096u;
constexpr uint64_t kKernelMinPtr        = 0xFFFFFF7F00000000ull;
constexpr uint64_t kKernelMaxPtr        = 0xFFFFFFFFFFFFF000ull;
constexpr size_t   kKernelHdrReadBytes  = 64u * 1024u;
constexpr size_t   kSysKcHdrReadBytes   = 256u * 1024u;
constexpr size_t   kSubHdrReadBytes     = 32u * 1024u;
constexpr size_t   kSymScanChunkBytes   = 64u * 1024u;
constexpr uint32_t kMaxGetLenCands      = 16u;
constexpr uint32_t kMaxMemVtableSlots   = 128u;
constexpr char     kKernelDiskPath[]    = "/System/Library/Kernels/kernel";
constexpr char     kSysKcDiskPath[]     = "/System/Library/KernelCollections/SystemKernelExtensions.kc";

volatile uint64_t  gImportMismatchLogCount { 0ull };
volatile uint64_t  gVidmemAllocFailLogCount { 0ull };
volatile uint64_t  gVramBoFailLogCount { 0ull };
volatile uint64_t  gResPrepareFailLogCount { 0ull };

inline uint64_t count_diagnostic_log(volatile uint64_t *counter) {
    if (!counter) return 0ull;
    return __atomic_add_fetch(counter, 1ull, __ATOMIC_RELAXED);
}

inline bool diagnostic_log_due(uint64_t seq) {
    return (seq <= 8ull) || ((seq & (seq - 1ull)) == 0ull);
}

inline bool should_log_import_mismatch(uint64_t *outSeq) {
    const uint64_t n = count_diagnostic_log(&gImportMismatchLogCount);
    if (outSeq) *outSeq = n;
    return diagnostic_log_due(n);
}

inline bool should_log_vram_bo_failure(uint64_t *outSeq) {
    const uint64_t n = count_diagnostic_log(&gVramBoFailLogCount);
    if (outSeq) *outSeq = n;
    return diagnostic_log_due(n);
}

inline bool should_log_vidmem_alloc_failure(uint64_t *outSeq) {
    const uint64_t n = count_diagnostic_log(&gVidmemAllocFailLogCount);
    if (outSeq) *outSeq = n;
    return diagnostic_log_due(n);
}

inline bool should_log_res_prepare_failure(uint64_t *outSeq) {
    const uint64_t n = count_diagnostic_log(&gResPrepareFailLogCount);
    if (outSeq) *outSeq = n;
    return diagnostic_log_due(n);
}
constexpr char     kBootKcDiskPath[]    = "/System/Library/KernelCollections/BootKernelExtensions.kc";
constexpr char     kIOAccelBundleId[]   = "com.apple.iokit.IOAcceleratorFamily2";
constexpr char     kIOSurfaceBundleId[] = "com.apple.iokit.IOSurface";

struct GarnetSharedVramBo {
    volatile uint32_t refcnt                 { 0u };
    VRAMAllocation    vram                   {};
    uint64_t          owner_uid              { 0ull };
    int32_t           owner_pid              { 0 };
    int32_t           alloc_pid              { 0 };
    volatile uint32_t session_refcnt         { 0u }; // Active Session::bo[].sharedVramBo aliases
    volatile uint32_t scanout_pin_cnt        { 0u }; // Active DisplayPipe scanout bo_token pins
    uint32_t          active_io_cnt          { 0u }; // In-flight unlocked pageon/pageoff/import I/O (guarded by gResRegLock)
    uint32_t          prepare_depth          { 0u }; // Sum of prepare_depth across gResTable entries (guarded by gResRegLock)
    uint64_t          gpu_mc                 { 0ull };
    uint64_t          size                   { 0ull };
    uint32_t          vram_pitch             { 0u };
    uint32_t          width                  { 0u };
    uint32_t          height                 { 0u };
    uint32_t          surf_bpr               { 0u };
    uint32_t          plane_count            { 0u }; // 0=unknown/unprobed, 1=confirmed single-plane, >1=multi-plane
    uint32_t          iosurface_id           { 0u };
    uint8_t           swizzle_mode           { kSwizzleLinear };
    uint8_t           bpe                    { 4u };
    bool              dcc                    { false };
    uint8_t           dcc_max_block          { kDccMaxBlock256B };
    bool              vis                    { false };
    bool              was_shared             { false };
    bool              vram_valid             { false };
    bool              gpu_dirty              { false };
    uint8_t           purgeable_state        { static_cast<uint8_t>(kPurgeNonVolatile) };
    bool              purged                 { false };
    bool              primary_plane          { false };
    uint32_t          display_index          { PrimarySurfaceSet::kUnknownDisp };
    uint32_t          last_synced_seed       { 0u };
    uint64_t          write_gen              { 0ull };
    volatile uint32_t publish_dirty_inflight { 0u };
    uint64_t          producer_signaled_gen  { 0ull };
    uint64_t          producer_fence_token   { 0ull };
    uint64_t          producer_fence_value   { 0ull };
    uint64_t          producer_session_token { 0ull };
    uint32_t          producer_syncobj_h     { 0u };
    uint64_t          producer_gfx_seq       { 0ull };
    uint64_t          producer_kcq_seq       { 0ull };
    GarnetSharedVramBo *live_prev            { nullptr };
    GarnetSharedVramBo *live_next            { nullptr };
    bool              live_linked            { false };
};

struct GarnetVmEntry {
    bool                inUse    { false };
    void               *vm_self  { nullptr };
    GarnetSharedVramBo *bo       { nullptr };
};

struct GarnetResEntry {
    bool                inUse         { false };
    void               *res_self      { nullptr };
    void               *storage_res   { nullptr }; // Non-null on 0x82 client wrappers pointing to 0xC0 storage resource.
    void               *accel_ptr     { nullptr };
    void               *vm_self       { nullptr };
    void               *sysmem_ptr    { nullptr };
    void               *md_ptr        { nullptr };
    void               *surf_ptr      { nullptr };
    task_t              owner_task    { nullptr };
    uint64_t            vm_len        { 0ull };
    uint64_t            sysmem_len    { 0ull };
    uint64_t            seq           { 0ull };
    uint32_t            resource_id   { 0u };
    uint32_t            iosurface_id  { 0u };
    uint32_t            width         { 0u };
    uint32_t            height        { 0u };
    uint32_t            surf_bpr      { 0u };
    uint32_t            vram_pitch    { 0u };
    uint32_t            plane_count   { 0u }; // 0=unknown/unprobed, 1=confirmed single-plane, >1=multi-plane
    bool                is_multiplane { false };
    uint32_t            prepare_depth { 0u };
    GarnetSharedVramBo *bo            { nullptr };
};

using SurfU64GetterFn       = uint64_t (*)(const void *);
using SurfU32GetterFn       = uint32_t (*)(const void *);
using SurfRootLookupFn      = OSObject *(*)(void *, uint32_t, task_t);
using SurfGetMemDescFn      = IOMemoryDescriptor *(*)(const void *);
using SurfGetPlaneOffsetFn  = uint64_t (*)(const void *, size_t);
using AccelLockFn           = void (*)(void *);
using ResPrepareFn          = bool (*)(void *);
using ResCompleteFn         = void (*)(void *);
using ResDirtyLevelFn       = void (*)(void *, uint32_t, uint32_t);

struct MetaCache {
    volatile uint32_t  inited            { 0u }; // 0=uninited, 1=ready, 2=failed
    const OSMetaClass *sysMem            { nullptr };
    const OSMetaClass *vidMem            { nullptr };
    const OSMetaClass *memDesc           { nullptr };
    const OSMetaClass *ioSurface         { nullptr };
    const OSMetaClass *ioSurfaceRoot     { nullptr };
    const OSMetaClass *res2              { nullptr };
    const OSMetaClass *accel2            { nullptr };
    uint64_t           kernelTextSlide   { 0ull };
    uint64_t           osMetaGetMetaFn   { 0ull };
    uint32_t           memGetLenSlot     { 0u };
    uint64_t           sysMemGetLenFn    { 0ull };
    uint64_t           vidMemGetLenFn    { 0ull };
    uint64_t           accelLockFn       { 0ull };
    uint64_t           accelUnlockFn     { 0ull };
    uint32_t           accelLockOffset   { 0u };
    uint64_t           resPrepareFn      { 0ull };
    uint64_t           resCompleteFn     { 0ull };
    uint64_t           resDirtyLevelFn   { 0ull };
    bool               resLifecycleReady { false };
    uint64_t           surfGetWFn        { 0ull };
    uint64_t           surfGetHFn        { 0ull };
    uint64_t           surfGetBprFn      { 0ull };
    uint64_t           surfGetIdFn         { 0ull };
    uint64_t           surfGetSeedFn       { 0ull };
    uint64_t           surfGetPlaneCountFn { 0ull };
    uint64_t           surfRootLookupFn    { 0ull };
    uint64_t           surfGetMemDescFn    { 0ull };
    uint64_t           surfGetProtOptsFn   { 0ull };
    uint64_t           surfGetPlaneOffFn   { 0ull };
    bool               protSurfFnsReady    { false };
    uint32_t           surfOffW            { 0u };
    uint32_t           surfOffH            { 0u };
    uint32_t           surfOffBpr          { 0u };
    uint32_t           surfOffId           { 0u };
    uint32_t           surfOffPlaneCount   { 0u };
    uint32_t           surfPlaneCountWidth { 0u };
    bool               surfFnsReady        { false };
    bool               surfOffsReady     { false };
    uint32_t           resSize           { 0u };
    uint32_t           vmSize            { 0u };
    uint32_t           smSize            { 0u };
    uint32_t           surfSize          { 0u };
};

// Global state: gMetaInitLock serializes one-shot KC/OSMetaClass initialization
// strictly OUTSIDE gResRegLock; gResRegLock is strictly a leaf metadata lock;
// gGartSlotLock and gIovaCacheLock are leaf metadata locks NEVER held across
// IOMemoryDescriptor::prepare/complete, IODMACommand::prepare/complete, PTE
// writes, TLB flushes, or SDMA copies.
IOLock            *gMetaInitLock      { nullptr };
IOLock            *gResRegLock        { nullptr };
IOLock            *gGartSlotLock      { nullptr };
IOLock            *gIovaCacheLock     { nullptr };
IOLock            *gDccGartLock       { nullptr };
uint64_t           gDccGartBaseMc     { 0ull };
uint64_t           gDccGartBytes      { 0ull };
uint64_t           gDccZeroLinearMc   { 0ull };
SysMem             gDccZeroPage       {};
bool               gDccZeroPteValid   { false };
PmapFindPhysFn     gPmapFindPhysFn      { nullptr };
garnet_pmap_t     *gKernelPmapPtr       { nullptr };
ProcUniqueIdFn     gProcUniqueIdFn      { nullptr };
ProcUniqueIdFn     gProcUniqueIdPending { nullptr };
volatile uint32_t  gBootLatch         { rdna4latch::kLatchUnset };
volatile uint32_t  gFailLogged        { 0u };
volatile uint32_t  gValidLogged       { 0u };
volatile uint32_t  gSurfLogged        { 0u };
volatile uint32_t  gPrimaryLogged     { 0u };
volatile uint32_t  gPrimarySyncLogged { 0u };
MetaCache          gMeta              {};
GarnetOffsetProber gProber            {};
GarnetResEntry    *gResTable          { nullptr };
GarnetVmEntry     *gVmTable           { nullptr };
SlotEnd            gResEnd            {}; // under gResRegLock, like the tables
SlotEnd            gVmEnd             {};
LiveSharedBoList<GarnetSharedVramBo> gLiveSharedBos {};
PrimarySurfaceSet  gPrimarySurfaces   {};
uint64_t           gResSeq            { 0ull };

struct CachedIovaRecord {
    IOMemoryDescriptor *md    { nullptr };
    GarnetDmaMapping    dma   {};
    uint64_t            boKey { 0ull };
    uint64_t            mdKey { 0ull };
    uint64_t            mdLen { 0ull };
    bool                mdPrepared { false };
};

garnet_dma::GartSlotAllocator gGartSlots {};
SDMALinearCopyOp             *gSlotBatchOps[garnet_dma::kGartPagingMaxSlots] {};
garnet_dma::LruIovaCache      gIovaCache {};
bool                          gIovaCacheInited { false };
PureVramRecyclePool           gRecyclePool     {};
PureVramQuarantine            gZeroQuarantine  {};

// Returns monotonic per-process unique ID via dynamically resolved _proc_uniqueid,
// or 0 if unresolved/kernel-task (callers fail closed via !same_proc_uid(), disabling
// unzeroed recycle pooling and never aliasing two zero UIDs).
inline uint64_t current_proc_uid() {
    const ProcUniqueIdFn fn = __atomic_load_n(&gProcUniqueIdFn, __ATOMIC_ACQUIRE);
    if (fn) {
        proc_t p = current_proc();
        return p ? fn(p) : 0ull;
    }
    const ProcUniqueIdFn pending = __atomic_load_n(&gProcUniqueIdPending, __ATOMIC_ACQUIRE);
    if (!pending || proc_selfpid() <= 0) return 0ull;
    proc_t p = current_proc();
    if (!p) return 0ull;
    const uint64_t uid = pending(p);
    if (uid != 0ull) {
        __atomic_store_n(&gProcUniqueIdFn, pending, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gProcUniqueIdPending, static_cast<ProcUniqueIdFn>(nullptr), __ATOMIC_RELEASE);
    return uid;
}

inline bool kptr_ok_u64(uint64_t p) {
    return p >= kKernelMinPtr && p < kKernelMaxPtr;
}

inline bool kptr_aligned(uint64_t p) {
    return kptr_ok_u64(p) && (p & 7ull) == 0ull;
}

inline bool kptr_aligned_ptr(const void *p) {
    return kptr_aligned(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p)));
}

// Verify every 4 KiB page spanned by [addr, addr + len - 1] is currently mapped in
// kernel_pmap before touching it; prevents #PF on sentinels (-1/-8) or guard pages.
bool safe_kv_mapped(uint64_t addr, size_t len) {
    const PmapFindPhysFn fn = __atomic_load_n(&gPmapFindPhysFn, __ATOMIC_ACQUIRE);
    garnet_pmap_t *const pmapPtr = __atomic_load_n(&gKernelPmapPtr, __ATOMIC_ACQUIRE);
    if (!fn || !pmapPtr) return false;
    const garnet_pmap_t pmap = *pmapPtr;
    if (!pmap || len == 0u || len > 0x1000u ||
        addr < kKernelMinPtr || addr >= kKernelMaxPtr ||
        addr > kKernelMaxPtr - static_cast<uint64_t>(len)) {
        return false;
    }
    const uint64_t firstPage = addr & ~0xFFFull;
    const uint64_t lastPage  = (addr + static_cast<uint64_t>(len) - 1ull) & ~0xFFFull;
    for (uint64_t pg = firstPage; ; pg += 0x1000ull) {
        if (fn(pmap, static_cast<addr64_t>(pg)) == 0u) {
            return false;
        }
        if (pg == lastPage) break;
    }
    return true;
}

bool safe_kv_read(uint64_t addr, void *dst, size_t len) {
    if (!dst || !safe_kv_mapped(addr, len)) return false;
    memcpy(dst, reinterpret_cast<const void *>(static_cast<uintptr_t>(addr)), len);
    return true;
}

// Read up to maxLen bytes of a code stub without crossing into an unmapped next page.
size_t read_kv_stub(uint64_t addr, uint8_t *dst, size_t maxLen) {
    if (!dst || maxLen == 0u || maxLen > 0x1000u ||
        addr < kKernelMinPtr || addr >= kKernelMaxPtr) {
        return 0u;
    }
    if (safe_kv_read(addr, dst, maxLen)) return maxLen;
    const size_t pageRem = static_cast<size_t>(0x1000ull - (addr & 0xFFFull));
    const size_t clipped = (pageRem < maxLen) ? pageRem : maxLen;
    if (clipped > 0u && safe_kv_read(addr, dst, clipped)) return clipped;
    return 0u;
}

void ensure_locks() {
    if (!__atomic_load_n(&gMetaInitLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gMetaInitLock)) {
            IOLockFree(l);
        }
    }
    if (!__atomic_load_n(&gResRegLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gResRegLock)) {
            IOLockFree(l);
        }
    }
    if (!__atomic_load_n(&gGartSlotLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gGartSlotLock)) {
            IOLockFree(l);
        }
    }
    if (!__atomic_load_n(&gIovaCacheLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gIovaCacheLock)) {
            IOLockFree(l);
        }
    }
    if (!__atomic_load_n(&gDccGartLock, __ATOMIC_ACQUIRE)) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l, &gDccGartLock)) {
            IOLockFree(l);
        }
    }
}

bool ensure_tables_locked() {
    if (!gResTable) {
        gResTable = static_cast<GarnetResEntry *>(IOMalloc(sizeof(GarnetResEntry) * kResTableCap));
        if (!gResTable) return false;
        bzero(gResTable, sizeof(GarnetResEntry) * kResTableCap);
    }
    if (!gVmTable) {
        gVmTable = static_cast<GarnetVmEntry *>(IOMalloc(sizeof(GarnetVmEntry) * kVmTableCap));
        if (!gVmTable) return false;
        bzero(gVmTable, sizeof(GarnetVmEntry) * kVmTableCap);
    }
    return true;
}

bool boot_enabled() {
    uint32_t v = __atomic_load_n(&gBootLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-ioaccel-res", &arg, sizeof(arg));
        const uint32_t next = ioaccel_res_boot_enabled(present, arg)
                                  ? rdna4latch::kLatchOn
                                  : rdna4latch::kLatchOff;
        __atomic_store_n(&gBootLatch, next, __ATOMIC_RELEASE);
        v = next;
    }
    return v == rdna4latch::kLatchOn;
}

bool can_probe() {
    return ioaccel_res_can_probe(boot_enabled(), n1c_hung(), gProber.get_state());
}

void log_prober_transition(const GarnetOffsetProber &p) {
    if (p.is_failed() && OSCompareAndSwap(0u, 1u, &gFailLogged)) {
        IORES_LOG("offset prober FAIL-CLOSED: field=%s matches=%u (falling back to legacy SysMem shortcut)",
                  probe_field_name(p.fail_field), p.fail_matches);
    } else if (p.is_valid() && OSCompareAndSwap(0u, 1u, &gValidLogged)) {
        IORES_LOG("offset prober VALID: res_sz=0x%x vm_sz=0x%x sm_sz=0x%x surf_sz=0x%x "
                  "sysmem=+0x%x vidmem=+0x%x vm_alt=+0x%x sm_md=+0x%x dc=+0x%x dc_surf=+0x%x "
                  "stor=+0x%x acc=+0x%x vm_res=+0x%x getlen_slot=%u life=%u(lock=+0x%x) seed=%u "
                  "surf_w=+0x%x surf_h=+0x%x surf_bpr=+0x%x surf_id=+0x%x",
                  p.off.res_size, p.off.vm_size, p.off.sm_size, p.off.surf_size,
                  p.off.off_res_sysmem, p.off.off_res_vidmem, p.off.off_res_vidmem_alt,
                  p.off.off_sm_md, p.off.off_res_dc, p.off.off_dc_surf,
                  p.off.off_res_storage, p.off.off_res_accel, p.off.off_vm_res,
                  gMeta.memGetLenSlot, gMeta.resLifecycleReady ? 1u : 0u, gMeta.accelLockOffset,
                  gMeta.surfGetSeedFn ? 1u : 0u,
                  p.off.off_surf_w, p.off.off_surf_h, p.off.off_surf_bpr, p.off.off_surf_id);
    }
    if (p.is_valid() && p.off.has_surf_geom && p.off.has_surf_id &&
        OSCompareAndSwap(0u, 1u, &gSurfLogged)) {
        IORES_LOG("offset prober SURFACE LATCHED: surf_sz=0x%x stor=+0x%x "
                  "surf_w=+0x%x surf_h=+0x%x surf_bpr=+0x%x surf_id=+0x%x",
                  p.off.surf_size, p.off.off_res_storage,
                  p.off.off_surf_w, p.off.off_surf_h, p.off.off_surf_bpr, p.off.off_surf_id);
    }
}

bool read_exact_vnode(vnode_t vp, vfs_context_t ctx, off_t offset, void *buf, size_t len) {
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0u;
    while (done < len) {
        const size_t chunk = (len - done > 0x100000u) ? 0x100000u : (len - done);
        int resid = 0;
        const int err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(dst + done),
                                static_cast<int>(chunk), offset + static_cast<off_t>(done),
                                UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid,
                                vfs_context_proc(ctx));
        if (err != 0) return false;
        const size_t got = chunk - static_cast<size_t>(resid);
        if (got == 0u) return false;
        done += got;
    }
    return true;
}

// Dynamically resolve _pmap_find_phys and _kernel_pmap from /System/Library/Kernels/kernel
// using dual __TEXT anchors (&current_proc, &vn_getpath) plus __DATA anchor (&kernel_task)
// and a live self-check on &gMeta. Eliminates hard-linked com.apple.kpi.unsupported imports.
bool resolve_pmap_symbols_locked() {
    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return false;

    vnode_t vp = nullptr;
    if (vnode_open(kKernelDiskPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        IORES_LOG("pmap dynamic resolve: failed to open %s", kKernelDiskPath);
        return false;
    }

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size) ||
        va.va_data_size < 64ull || va.va_data_size > garnet_webkit::kMaxKernelFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }
    const uint64_t fileSize = va.va_data_size;
    const size_t hdrLen = (fileSize < kKernelHdrReadBytes)
                              ? static_cast<size_t>(fileSize)
                              : kKernelHdrReadBytes;
    auto *hdrBuf = static_cast<uint8_t *>(IOMalloc(hdrLen));
    if (!hdrBuf) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    garnet_webkit::SymtabLayout lay {};
    const bool hdrOk = read_exact_vnode(vp, ctx, 0, hdrBuf, hdrLen) &&
                       garnet_webkit::parse_macho64_symtab(hdrBuf, hdrLen, fileSize, lay);
    IOFree(hdrBuf, hdrLen);
    if (!hdrOk) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    auto *strtab = static_cast<char *>(IOMalloc(lay.strsize));
    auto *symBuf = static_cast<uint8_t *>(IOMalloc(kSymScanChunkBytes));
    if (!strtab || !symBuf) {
        if (strtab) IOFree(strtab, lay.strsize);
        if (symBuf) IOFree(symBuf, kSymScanChunkBytes);
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    uint64_t diskCurProc = 0ull, diskVnGetpath = 0ull, diskKTask = 0ull;
    uint64_t diskPmapFn = 0ull, diskKPmap = 0ull, diskProcUid = 0ull;
    bool ioOk = read_exact_vnode(vp, ctx, static_cast<off_t>(lay.stroff), strtab, lay.strsize);
    const size_t totalSymBytes = static_cast<size_t>(lay.nsyms) * 16u;
    size_t pos = 0u;
    while (ioOk && pos < totalSymBytes) {
        size_t chunk = totalSymBytes - pos;
        if (chunk > kSymScanChunkBytes) chunk = kSymScanChunkBytes;
        chunk &= ~static_cast<size_t>(15u);
        if (chunk == 0u) break;
        if (!read_exact_vnode(vp, ctx, static_cast<off_t>(lay.symoff + pos), symBuf, chunk)) {
            ioOk = false;
            break;
        }
        const size_t count = chunk / 16u;
        for (size_t i = 0u; i < count; ++i) {
            const uint8_t *e = symBuf + i * 16u;
            const uint8_t nType = e[4];
            if ((nType & 0xE0u) != 0u || (nType & 0x0Eu) != 0x0Eu) continue;
            const uint32_t strx = garnet_webkit::read_le32(e);
            if (strx == 0u || strx >= lay.strsize) continue;
            const uint64_t val = garnet_webkit::read_le64(e + 8u);
            if (val == 0ull) continue;
            if (!diskCurProc && garnet_webkit::cstr_equals_bounded(strtab, lay.strsize, strx, "_current_proc")) {
                diskCurProc = val;
            } else if (!diskVnGetpath && garnet_webkit::cstr_equals_bounded(strtab, lay.strsize, strx, "_vn_getpath")) {
                diskVnGetpath = val;
            } else if (!diskKTask && garnet_webkit::cstr_equals_bounded(strtab, lay.strsize, strx, "_kernel_task")) {
                diskKTask = val;
            } else if (!diskPmapFn && garnet_webkit::cstr_equals_bounded(strtab, lay.strsize, strx, "_pmap_find_phys")) {
                diskPmapFn = val;
            } else if (!diskKPmap && garnet_webkit::cstr_equals_bounded(strtab, lay.strsize, strx, "_kernel_pmap")) {
                diskKPmap = val;
            } else if (!diskProcUid && garnet_webkit::cstr_equals_bounded(strtab, lay.strsize, strx, "_proc_uniqueid")) {
                diskProcUid = val;
            }
        }
        pos += chunk;
        if (diskCurProc && diskVnGetpath && diskKTask && diskPmapFn && diskKPmap && diskProcUid) break;
    }

    IOFree(symBuf, kSymScanChunkBytes);
    IOFree(strtab, lay.strsize);
    vnode_close(vp, FREAD, ctx);

    if (!ioOk || !diskCurProc || !diskVnGetpath || !diskKTask || !diskPmapFn || !diskKPmap) {
        IORES_LOG("pmap dynamic resolve: missing kernel symbols");
        return false;
    }

    const uint64_t liveCurProc   = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&current_proc));
    const uint64_t liveVnGetpath = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&vn_getpath));
    const uint64_t liveKTask     = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&kernel_task));
    const uint64_t textSlide1    = liveCurProc - diskCurProc;
    const uint64_t textSlide2    = liveVnGetpath - diskVnGetpath;
    const uint64_t dataSlide     = liveKTask - diskKTask;
    if (textSlide1 != textSlide2 || (textSlide1 & 0xFFFull) != 0ull || (dataSlide & 0xFFFull) != 0ull) {
        IORES_LOG("pmap dynamic resolve: KASLR slide mismatch");
        return false;
    }

    const uint64_t livePmapFnAddr = diskPmapFn + textSlide1;
    const uint64_t liveKPmapAddr  = diskKPmap + dataSlide;
    if (!kptr_ok_u64(livePmapFnAddr) || !kptr_aligned(liveKPmapAddr)) {
        return false;
    }

    auto *const pmapPtr = reinterpret_cast<garnet_pmap_t *>(static_cast<uintptr_t>(liveKPmapAddr));
    const PmapFindPhysFn fn = reinterpret_cast<PmapFindPhysFn>(static_cast<uintptr_t>(livePmapFnAddr));
    const garnet_pmap_t pmapVal = *pmapPtr;
    if (!kptr_aligned_ptr(pmapVal) ||
        fn(pmapVal, static_cast<addr64_t>(reinterpret_cast<uintptr_t>(&gMeta))) == 0u) {
        IORES_LOG("pmap dynamic resolve: live self-check failed");
        return false;
    }

    gMeta.kernelTextSlide = textSlide1;
    __atomic_store_n(&gKernelPmapPtr, pmapPtr, __ATOMIC_RELEASE);
    __atomic_store_n(&gPmapFindPhysFn, fn, __ATOMIC_RELEASE);

    // Optional (non-fatal to pmap resolution): dynamically resolve _proc_uniqueid for
    // monotonic same-owner recycle pooling; if absent or self-check fails, current_proc_uid()
    // stays 0 and every caller fails closed (recycle pool disabled, SDMA zeroing active).
    if (diskProcUid != 0ull) {
        const uint64_t liveProcUidAddr = diskProcUid + textSlide1;
        if (kptr_ok_u64(liveProcUidAddr) &&
            fn(pmapVal, static_cast<addr64_t>(liveProcUidAddr & ~0xFFFull)) != 0u) {
            const ProcUniqueIdFn uidFn = reinterpret_cast<ProcUniqueIdFn>(
                static_cast<uintptr_t>(liveProcUidAddr));
            proc_t curP = current_proc();
            if (curP && proc_selfpid() > 0) {
                if (uidFn(curP) != 0ull) {
                    __atomic_store_n(&gProcUniqueIdFn, uidFn, __ATOMIC_RELEASE);
                } else {
                    IORES_LOG("pmap dynamic resolve: _proc_uniqueid self-check failed (recycle pool disabled)");
                }
            } else {
                // kernproc (pid 0) has p_uniqueid == 0 in XNU; defer live non-zero check
                // to the first userspace caller of current_proc_uid().
                __atomic_store_n(&gProcUniqueIdPending, uidFn, __ATOMIC_RELEASE);
            }
        }
    } else {
        IORES_LOG("pmap dynamic resolve: _proc_uniqueid not found (recycle pool disabled)");
    }
    return true;
}

// Dynamically resolve __ZNK13IOAccelMemory9getLengthEv from SystemKernelExtensions.kc
// and verify the unique matching vtable slot across both IOAccelSysMemory and
// IOAccelVidMemory live vtables (eliminates blind hardcoded vt[36] indirect calls).
__attribute__((noinline))
bool verify_accel_lock_pair_live(const uint64_t *diskLocks, uint32_t lockCount,
                                 const uint64_t *diskUnlocks, uint32_t unlockCount,
                                 uint64_t slide, uint64_t textLo, uint64_t textHi,
                                 uint64_t lbFn, uint64_t ulbFn,
                                 uint64_t *outLockFn, uint64_t *outUnlockFn,
                                 uint32_t *outLockOff) {
    constexpr size_t kProbeBytes = 96u;
    uint8_t lockBuf[kProbeBytes] {};
    uint8_t unlockBuf[kProbeBytes] {};
    auto live_ok = [&](uint64_t diskFn, uint64_t *outFn) {
        if (diskFn == 0ull) return false;
        const uint64_t fn = diskFn + slide;
        if (fn < textLo || fn >= textHi || !kptr_ok_u64(fn) || !safe_kv_mapped(fn, 16u)) return false;
        *outFn = fn;
        return true;
    };
    for (uint32_t li = 0u; li < lockCount; ++li) {
        uint64_t lFn = 0ull;
        if (!live_ok(diskLocks[li], &lFn)) continue;
        const size_t lMax = static_cast<size_t>((textHi - lFn < kProbeBytes) ? (textHi - lFn) : kProbeBytes);
        if (lMax < 32u || !safe_kv_read(lFn, lockBuf, lMax)) continue;
        for (uint32_t ui = 0u; ui < unlockCount; ++ui) {
            uint64_t uFn = 0ull;
            if (!live_ok(diskUnlocks[ui], &uFn)) continue;
            const size_t uMax = static_cast<size_t>((textHi - uFn < kProbeBytes) ? (textHi - uFn) : kProbeBytes);
            if (uMax < 32u || !safe_kv_read(uFn, unlockBuf, uMax)) continue;
            uint32_t off = 0u;
            if (validate_accel_lock_pair(lockBuf, lMax, lFn, unlockBuf, uMax, uFn,
                                         lbFn, ulbFn, &off)) {
                *outLockFn   = lFn;
                *outUnlockFn = uFn;
                *outLockOff  = off;
                return true;
            }
        }
    }
    return false;
}

bool resolve_ioaccel_get_length_locked() {
    if (!gMeta.accel2 || !gMeta.res2) return false;
    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return false;

    vnode_t vp = nullptr;
    if (vnode_open(kSysKcDiskPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        IORES_LOG("getLength resolve: failed to open %s", kSysKcDiskPath);
        return false;
    }

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size) ||
        va.va_data_size < 64ull || va.va_data_size > kMaxSysKcFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }
    const uint64_t fileSize = va.va_data_size;
    const size_t kcHdrLen = (fileSize < kSysKcHdrReadBytes)
                                ? static_cast<size_t>(fileSize)
                                : kSysKcHdrReadBytes;
    auto *kcHdr = static_cast<uint8_t *>(IOMalloc(kcHdrLen));
    if (!kcHdr) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    SysKcSubimageInfo sub {};
    const bool bundleOk = read_exact_vnode(vp, ctx, 0, kcHdr, kcHdrLen) &&
                          find_fileset_bundle(kcHdr, kcHdrLen, fileSize, kIOAccelBundleId,
                                              &sub.vmaddr, &sub.fileoff);
    IOFree(kcHdr, kcHdrLen);
    if (!bundleOk) {
        vnode_close(vp, FREAD, ctx);
        IORES_LOG("getLength resolve: bundle %s not found in SysKC", kIOAccelBundleId);
        return false;
    }

    const uint64_t remBytes = fileSize - sub.fileoff;
    const size_t subHdrLen = (remBytes < kSubHdrReadBytes)
                                 ? static_cast<size_t>(remBytes)
                                 : kSubHdrReadBytes;
    auto *subHdr = static_cast<uint8_t *>(IOMalloc(subHdrLen));
    if (!subHdr) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }
    const bool subOk = read_exact_vnode(vp, ctx, static_cast<off_t>(sub.fileoff), subHdr, subHdrLen) &&
                       parse_fileset_subimage_symtab(subHdr, subHdrLen, fileSize, sub);
    IOFree(subHdr, subHdrLen);
    if (!subOk) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    auto *strtab = static_cast<char *>(IOMalloc(sub.strsize));
    auto *symBuf = static_cast<uint8_t *>(IOMalloc(kSymScanChunkBytes));
    if (!strtab || !symBuf) {
        if (strtab) IOFree(strtab, sub.strsize);
        if (symBuf) IOFree(symBuf, kSymScanChunkBytes);
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    constexpr uint32_t kMaxAccelLockCands = 16u;
    uint64_t diskAccelMeta = 0ull, diskResMeta = 0ull;
    uint64_t diskSmVt = 0ull, diskVmVt = 0ull;
    uint64_t diskLockBusy = 0ull, diskUnlockBusy = 0ull;
    uint64_t diskAccelLocks[kMaxAccelLockCands] {};
    uint64_t diskAccelUnlocks[kMaxAccelLockCands] {};
    uint32_t accelLockCount = 0u, accelUnlockCount = 0u;
    uint64_t diskResPrepare = 0ull, diskResComplete = 0ull, diskResDirtyLevel = 0ull;
    uint64_t diskGetLens[kMaxGetLenCands] {};
    uint32_t getLenCount = 0u;
    bool ioOk = read_exact_vnode(vp, ctx, static_cast<off_t>(sub.stroff), strtab, sub.strsize);
    const size_t totalSymBytes = static_cast<size_t>(sub.nsyms) * 16u;
    size_t pos = 0u;
    while (ioOk && pos < totalSymBytes) {
        size_t chunk = totalSymBytes - pos;
        if (chunk > kSymScanChunkBytes) chunk = kSymScanChunkBytes;
        chunk &= ~static_cast<size_t>(15u);
        if (chunk == 0u) break;
        if (!read_exact_vnode(vp, ctx, static_cast<off_t>(sub.symoff + pos), symBuf, chunk)) {
            ioOk = false;
            break;
        }
        const size_t count = chunk / 16u;
        for (size_t i = 0u; i < count; ++i) {
            const uint8_t *e = symBuf + i * 16u;
            const uint8_t nType = e[4];
            if ((nType & 0xE0u) != 0u || (nType & 0x0Eu) != 0x0Eu) continue;
            const uint32_t strx = garnet_webkit::read_le32(e);
            if (strx == 0u || strx >= sub.strsize) continue;
            const uint64_t val = garnet_webkit::read_le64(e + 8u);
            if (val == 0ull) continue;
            if (!diskAccelMeta && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN22IOGraphicsAccelerator210gMetaClassE")) {
                diskAccelMeta = val;
            } else if (!diskResMeta && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN16IOAccelResource210gMetaClassE")) {
                diskResMeta = val;
            } else if (!diskSmVt && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZTV16IOAccelSysMemory")) {
                diskSmVt = val;
            } else if (!diskVmVt && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZTV16IOAccelVidMemory")) {
                diskVmVt = val;
            } else if (!diskLockBusy && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN22IOGraphicsAccelerator29lock_busyEv")) {
                diskLockBusy = val;
            } else if (!diskUnlockBusy && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN22IOGraphicsAccelerator211unlock_busyEv")) {
                diskUnlockBusy = val;
            } else if (garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN22IOGraphicsAccelerator215acceleratorLockEv")) {
                bool dup = false;
                for (uint32_t j = 0u; j < accelLockCount; ++j) {
                    if (diskAccelLocks[j] == val) { dup = true; break; }
                }
                if (!dup && accelLockCount < kMaxAccelLockCands) {
                    diskAccelLocks[accelLockCount++] = val;
                }
            } else if (garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN22IOGraphicsAccelerator217acceleratorUnlockEv")) {
                bool dup = false;
                for (uint32_t j = 0u; j < accelUnlockCount; ++j) {
                    if (diskAccelUnlocks[j] == val) { dup = true; break; }
                }
                if (!dup && accelUnlockCount < kMaxAccelLockCands) {
                    diskAccelUnlocks[accelUnlockCount++] = val;
                }
            } else if (!diskResPrepare && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN16IOAccelResource27prepareEv")) {
                diskResPrepare = val;
            } else if (!diskResComplete && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN16IOAccelResource28completeEv")) {
                diskResComplete = val;
            } else if (!diskResDirtyLevel && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN16IOAccelResource210dirtyLevelEjj")) {
                diskResDirtyLevel = val;
            } else if (garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK13IOAccelMemory9getLengthEv")) {
                bool dup = false;
                for (uint32_t j = 0u; j < getLenCount; ++j) {
                    if (diskGetLens[j] == val) { dup = true; break; }
                }
                if (!dup && getLenCount < kMaxGetLenCands) {
                    diskGetLens[getLenCount++] = val;
                }
            }
        }
        pos += chunk;
    }

    IOFree(symBuf, kSymScanChunkBytes);
    IOFree(strtab, sub.strsize);
    vnode_close(vp, FREAD, ctx);

    if (!ioOk || !diskAccelMeta || !diskResMeta || !diskSmVt || !diskVmVt || getLenCount == 0u) {
        IORES_LOG("getLength resolve: missing IOAcceleratorFamily2 symbols (cands=%u)", getLenCount);
        return false;
    }

    const uint64_t liveAccelMeta = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gMeta.accel2));
    const uint64_t liveResMeta   = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gMeta.res2));
    const uint64_t slide1        = liveAccelMeta - diskAccelMeta;
    const uint64_t slide2        = liveResMeta - diskResMeta;
    if (slide1 != slide2 || (slide1 & 0xFFFull) != 0ull) {
        IORES_LOG("getLength resolve: IOAcceleratorFamily2 slide mismatch");
        return false;
    }

    const uint64_t textLo = sub.textVm + slide1;
    const uint64_t textHi = textLo + sub.textSize;
    uint64_t liveCands[kMaxGetLenCands] {};
    uint32_t liveCount = 0u;
    for (uint32_t i = 0u; i < getLenCount; ++i) {
        const uint64_t fn = diskGetLens[i] + slide1;
        if (fn >= textLo && fn < textHi && kptr_ok_u64(fn) && safe_kv_mapped(fn, 8u)) {
            liveCands[liveCount++] = fn;
        }
    }
    if (liveCount == 0u) return false;

    struct KvReader {
        bool rd64(uint64_t a, uint64_t *o) const { return o && safe_kv_read(a, o, sizeof(*o)); }
        bool is_kptr(uint64_t p) const { return kptr_aligned(p) && safe_kv_mapped(p, 8u); }
    } kvRd {};

    const uint64_t smVtSlot0 = diskSmVt + slide1 + 16ull;
    const uint64_t vmVtSlot0 = diskVmVt + slide1 + 16ull;
    uint32_t smSlot = 0u, vmSlot = 0u;
    uint64_t smFn = 0ull, vmFn = 0ull;
    const uint32_t smMatches = find_unique_vtable_slot(
        kvRd, smVtSlot0, kMaxMemVtableSlots, liveCands, liveCount, &smSlot, &smFn);
    const uint32_t vmMatches = find_unique_vtable_slot(
        kvRd, vmVtSlot0, kMaxMemVtableSlots, liveCands, liveCount, &vmSlot, &vmFn);
    if (smMatches != 1u || vmMatches != 1u || smSlot == 0u || smSlot != vmSlot) {
        IORES_LOG("getLength resolve: vtable verification failed (sm=%u@%u vm=%u@%u)",
                  smMatches, smSlot, vmMatches, vmSlot);
        return false;
    }

    gMeta.memGetLenSlot  = smSlot;
    gMeta.sysMemGetLenFn = smFn;
    gMeta.vidMemGetLenFn = vmFn;

    auto lifecycle_ok = [&](uint64_t diskFn, uint64_t *outFn) {
        if (diskFn == 0ull) return false;
        const uint64_t fn = diskFn + slide1;
        if (fn < textLo || fn >= textHi || !kptr_ok_u64(fn) || !safe_kv_mapped(fn, 16u)) return false;
        *outFn = fn;
        return true;
    };
    uint64_t lbFn = 0ull, ulbFn = 0ull, prepFn = 0ull, compFn = 0ull, dirtyFn = 0ull;
    if (lifecycle_ok(diskLockBusy, &lbFn) &&
        lifecycle_ok(diskUnlockBusy, &ulbFn) &&
        lifecycle_ok(diskResPrepare, &prepFn) &&
        lifecycle_ok(diskResComplete, &compFn) &&
        lifecycle_ok(diskResDirtyLevel, &dirtyFn)) {
        // Fail closed unless we find a machine-code verified acceleratorLock/acceleratorUnlock pair
        // wrapping IOLockLock/IOLockUnlock + lock_busy/unlock_busy at the exact same IOLock* offset.
        // Never fall back to bare lock_busy()/unlock_busy() (which are non-mutex atomic counters).
        uint64_t verifiedLockFn = 0ull, verifiedUnlockFn = 0ull;
        uint32_t verifiedLockOff = 0u;
        if (verify_accel_lock_pair_live(diskAccelLocks, accelLockCount,
                                        diskAccelUnlocks, accelUnlockCount,
                                        slide1, textLo, textHi, lbFn, ulbFn,
                                        &verifiedLockFn, &verifiedUnlockFn, &verifiedLockOff)) {
            gMeta.accelLockFn       = verifiedLockFn;
            gMeta.accelUnlockFn     = verifiedUnlockFn;
            gMeta.accelLockOffset   = verifiedLockOff;
            gMeta.resPrepareFn      = prepFn;
            gMeta.resCompleteFn     = compFn;
            gMeta.resDirtyLevelFn   = dirtyFn;
            gMeta.resLifecycleReady = true;
        } else {
            IORES_LOG("resLifecycle fail-closed: acceleratorLock/Unlock unverified (lockCands=%u unlockCands=%u)",
                      accelLockCount, accelUnlockCount);
        }
    }
    return true;
}

// Tier 1: Dynamically resolve non-virtual leaf IOSurface getters (getWidth, getHeight,
// getBytesPerRow, getSurfaceID) from BootKernelExtensions.kc (com.apple.iokit.IOSurface)
// without static KPI linkage, verifying KASLR slide against gMeta.ioSurface and
// gMeta.kernelTextSlide. Decodes direct field offsets when stubs are simple leaf loads
// (zero indirect calls under gResRegLock) while keeping validated getter fn pointers as
// fallback for future macOS versions.
bool resolve_bootkc_iosurface_getters_locked() {
    if (!gMeta.ioSurface || !class_size_sane(gMeta.surfSize)) return false;
    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return false;

    vnode_t vp = nullptr;
    if (vnode_open(kBootKcDiskPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        IORES_LOG("iosurface resolve: failed to open %s", kBootKcDiskPath);
        return false;
    }

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size) ||
        va.va_data_size < 64ull || va.va_data_size > kMaxSysKcFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }
    const uint64_t fileSize = va.va_data_size;
    const size_t kcHdrLen = (fileSize < kSysKcHdrReadBytes)
                                ? static_cast<size_t>(fileSize)
                                : kSysKcHdrReadBytes;
    auto *kcHdr = static_cast<uint8_t *>(IOMalloc(kcHdrLen));
    if (!kcHdr) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    SysKcSubimageInfo sub {};
    const bool bundleOk = read_exact_vnode(vp, ctx, 0, kcHdr, kcHdrLen) &&
                          find_fileset_bundle(kcHdr, kcHdrLen, fileSize, kIOSurfaceBundleId,
                                              &sub.vmaddr, &sub.fileoff);
    IOFree(kcHdr, kcHdrLen);
    if (!bundleOk) {
        vnode_close(vp, FREAD, ctx);
        IORES_LOG("iosurface resolve: bundle %s not found in BootKC", kIOSurfaceBundleId);
        return false;
    }

    const uint64_t remBytes = fileSize - sub.fileoff;
    const size_t subHdrLen = (remBytes < kSubHdrReadBytes)
                                 ? static_cast<size_t>(remBytes)
                                 : kSubHdrReadBytes;
    auto *subHdr = static_cast<uint8_t *>(IOMalloc(subHdrLen));
    if (!subHdr) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }
    const bool subOk = read_exact_vnode(vp, ctx, static_cast<off_t>(sub.fileoff), subHdr, subHdrLen) &&
                       parse_fileset_subimage_symtab(subHdr, subHdrLen, fileSize, sub);
    IOFree(subHdr, subHdrLen);
    if (!subOk) {
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    auto *strtab = static_cast<char *>(IOMalloc(sub.strsize));
    auto *symBuf = static_cast<uint8_t *>(IOMalloc(kSymScanChunkBytes));
    if (!strtab || !symBuf) {
        if (strtab) IOFree(strtab, sub.strsize);
        if (symBuf) IOFree(symBuf, kSymScanChunkBytes);
        vnode_close(vp, FREAD, ctx);
        return false;
    }

    uint64_t diskGMeta = 0ull, diskMetaPtr = 0ull, diskGetMeta = 0ull;
    uint64_t diskGetW = 0ull, diskGetH = 0ull, diskGetBpr = 0ull, diskGetId = 0ull, diskGetSeed = 0ull,
             diskGetPlaneCount = 0ull;
    uint64_t diskRootGMeta = 0ull, diskRootLookup = 0ull, diskGetMemDesc = 0ull,
             diskGetProtOpts = 0ull, diskGetPlaneOff = 0ull;
    bool ioOk = read_exact_vnode(vp, ctx, static_cast<off_t>(sub.stroff), strtab, sub.strsize);
    const size_t totalSymBytes = static_cast<size_t>(sub.nsyms) * 16u;
    size_t pos = 0u;
    while (ioOk && pos < totalSymBytes) {
        size_t chunk = totalSymBytes - pos;
        if (chunk > kSymScanChunkBytes) chunk = kSymScanChunkBytes;
        chunk &= ~static_cast<size_t>(15u);
        if (chunk == 0u) break;
        if (!read_exact_vnode(vp, ctx, static_cast<off_t>(sub.symoff + pos), symBuf, chunk)) {
            ioOk = false;
            break;
        }
        const size_t count = chunk / 16u;
        for (size_t i = 0u; i < count; ++i) {
            const uint8_t *e = symBuf + i * 16u;
            const uint8_t nType = e[4];
            if ((nType & 0xE0u) != 0u || (nType & 0x0Eu) != 0x0Eu) continue;
            const uint32_t strx = garnet_webkit::read_le32(e);
            if (strx == 0u || strx >= sub.strsize) continue;
            const uint64_t val = garnet_webkit::read_le64(e + 8u);
            if (val == 0ull) continue;
            if (!diskGMeta && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN9IOSurface10gMetaClassE")) {
                diskGMeta = val;
            } else if (!diskMetaPtr && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN9IOSurface9metaClassE")) {
                diskMetaPtr = val;
            } else if (!diskGetMeta && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface12getMetaClassEv")) {
                diskGetMeta = val;
            } else if (!diskGetW && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface8getWidthEv")) {
                diskGetW = val;
            } else if (!diskGetH && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface9getHeightEv")) {
                diskGetH = val;
            } else if (!diskGetBpr && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface14getBytesPerRowEv")) {
                diskGetBpr = val;
            } else if (!diskGetId && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface12getSurfaceIDEv")) {
                diskGetId = val;
            } else if (!diskGetSeed && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface13getUnlockSeedEv")) {
                diskGetSeed = val;
            } else if (!diskGetPlaneCount && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface13getPlaneCountEv")) {
                diskGetPlaneCount = val;
            } else if (!diskRootGMeta && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN13IOSurfaceRoot10gMetaClassE")) {
                diskRootGMeta = val;
            } else if (!diskRootLookup && garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN13IOSurfaceRoot13lookupSurfaceEjP4task")) {
                diskRootLookup = val;
            } else if (!diskGetMemDesc && (garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface19getMemoryDescriptorEv") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN9IOSurface19getMemoryDescriptorEv"))) {
                diskGetMemDesc = val;
            } else if (!diskGetProtOpts && (garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface20getProtectionOptionsEv") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZN9IOSurface20getProtectionOptionsEv"))) {
                diskGetProtOpts = val;
            } else if (!diskGetPlaneOff && (garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface20getBaseOffsetOfPlaneEj") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface20getBaseOffsetOfPlaneEm") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface16getOffsetOfPlaneEj") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface16getOffsetOfPlaneEm") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface14getPlaneOffsetEj") ||
                    garnet_webkit::cstr_equals_bounded(
                    strtab, sub.strsize, strx, "__ZNK9IOSurface14getPlaneOffsetEm"))) {
                diskGetPlaneOff = val;
            }
        }
        pos += chunk;
        if (diskGMeta && diskMetaPtr && diskGetMeta &&
            diskGetW && diskGetH && diskGetBpr && diskGetId && diskGetSeed && diskGetPlaneCount &&
            diskRootGMeta && diskRootLookup && diskGetMemDesc && diskGetProtOpts && diskGetPlaneOff) {
            break;
        }
    }

    IOFree(symBuf, kSymScanChunkBytes);
    IOFree(strtab, sub.strsize);
    vnode_close(vp, FREAD, ctx);

    if (!ioOk || !diskGMeta || !diskGetMeta || !diskGetW || !diskGetH || !diskGetBpr || !diskGetId) {
        IORES_LOG("iosurface resolve: missing BootKC IOSurface symbols");
        return false;
    }

    const uint64_t liveSurfMeta = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gMeta.ioSurface));
    const uint64_t slide = liveSurfMeta - diskGMeta;
    if ((slide & 0xFFFull) != 0ull) {
        IORES_LOG("iosurface resolve: BootKC slide not page-aligned");
        return false;
    }
    if (diskMetaPtr != 0ull) {
        uint64_t metaPtrVal = 0ull;
        if (!safe_kv_read(diskMetaPtr + slide, &metaPtrVal, sizeof(metaPtrVal)) ||
            metaPtrVal != liveSurfMeta) {
            IORES_LOG("iosurface resolve: metaClass data anchor verification failed");
            return false;
        }
    }

    const uint64_t textLo = sub.textVm + slide;
    const uint64_t textHi = textLo + sub.textSize;
    const uint64_t fnMeta = diskGetMeta + slide;
    const uint64_t fnW    = diskGetW + slide;
    const uint64_t fnH    = diskGetH + slide;
    const uint64_t fnBpr  = diskGetBpr + slide;
    const uint64_t fnId   = diskGetId + slide;
    auto fn_ok = [&](uint64_t fn) {
        return fn >= textLo && fn < textHi && kptr_ok_u64(fn) && safe_kv_mapped(fn, 16u);
    };
    if (!fn_ok(fnMeta) || !fn_ok(fnW) || !fn_ok(fnH) || !fn_ok(fnBpr) || !fn_ok(fnId)) {
        IORES_LOG("iosurface resolve: getter address out of mapped __TEXT bounds");
        return false;
    }
    // Cross-verify __TEXT slide independently via IOSurface::getMetaClass() -> gMetaClass.
    uint8_t metaCode[20] {};
    uint64_t decodedMeta = 0ull;
    bool metaIndirect = false;
    if (!safe_kv_read(fnMeta, metaCode, sizeof(metaCode)) ||
        !decode_x86_get_metaclass_stub(fnMeta, metaCode, sizeof(metaCode), &decodedMeta, &metaIndirect)) {
        IORES_LOG("iosurface resolve: getMetaClass __TEXT anchor decode failed");
        return false;
    }
    if (metaIndirect) {
        if (!safe_kv_read(decodedMeta, &decodedMeta, sizeof(decodedMeta))) return false;
    }
    if (decodedMeta != liveSurfMeta) {
        IORES_LOG("iosurface resolve: getMetaClass __TEXT anchor mismatch");
        return false;
    }

    gMeta.surfGetWFn   = fnW;
    gMeta.surfGetHFn   = fnH;
    gMeta.surfGetBprFn = fnBpr;
    gMeta.surfGetIdFn  = fnId;
    if (diskGetSeed != 0ull) {
        const uint64_t fnSeed = diskGetSeed + slide;
        if (fn_ok(fnSeed)) gMeta.surfGetSeedFn = fnSeed;
    }
    if (diskGetPlaneCount != 0ull) {
        const uint64_t fnPlanes = diskGetPlaneCount + slide;
        if (fn_ok(fnPlanes)) {
            gMeta.surfGetPlaneCountFn = fnPlanes;
            uint8_t cPlanes[16] {};
            uint32_t oPlanes = 0u, bPlanes = 0u;
            if (safe_kv_read(fnPlanes, cPlanes, sizeof(cPlanes)) &&
                decode_x86_this_field_getter(cPlanes, sizeof(cPlanes), &oPlanes, &bPlanes)) {
                gMeta.surfOffPlaneCount   = oPlanes;
                gMeta.surfPlaneCountWidth = bPlanes;
            }
        }
    }
    gMeta.surfFnsReady = true;

    // Verify protected-IOSurface BootKC symbols independently with fail-closed slide +
    // x86-64 prologue verification (never fatal to non-protected ioaccel_res getters).
    if (gMeta.ioSurfaceRoot && diskRootGMeta != 0ull &&
        diskRootLookup != 0ull && diskGetMemDesc != 0ull) {
        const uint64_t liveRootMeta =
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gMeta.ioSurfaceRoot));
        const uint64_t rootSlide = liveRootMeta - diskRootGMeta;
        const uint64_t fnLookup  = diskRootLookup + slide;
        const uint64_t fnGetMd   = diskGetMemDesc + slide;
        uint8_t cLookup[20] {};
        uint8_t cGetMd[20] {};
        if (rootSlide == slide &&
            fn_ok(fnLookup) && fn_ok(fnGetMd) &&
            safe_kv_read(fnLookup, cLookup, sizeof(cLookup)) &&
            safe_kv_read(fnGetMd, cGetMd, sizeof(cGetMd)) &&
            verify_x86_func_prologue(cLookup, sizeof(cLookup), /*allowLeafFieldGetter=*/false) &&
            verify_x86_func_prologue(cGetMd, sizeof(cGetMd), /*allowLeafFieldGetter=*/true,
                                     /*requiredLeafWidthBytes=*/8u)) {
            gMeta.surfRootLookupFn = fnLookup;
            gMeta.surfGetMemDescFn = fnGetMd;
            if (diskGetProtOpts != 0ull) {
                const uint64_t fnProt = diskGetProtOpts + slide;
                uint8_t cProt[20] {};
                if (fn_ok(fnProt) && safe_kv_read(fnProt, cProt, sizeof(cProt)) &&
                    verify_x86_func_prologue(cProt, sizeof(cProt), /*allowLeafFieldGetter=*/true)) {
                    gMeta.surfGetProtOptsFn = fnProt;
                }
            }
            if (diskGetPlaneOff != 0ull) {
                const uint64_t fnPlaneOff = diskGetPlaneOff + slide;
                uint8_t cPlaneOff[20] {};
                if (fn_ok(fnPlaneOff) && safe_kv_read(fnPlaneOff, cPlaneOff, sizeof(cPlaneOff)) &&
                    verify_x86_func_prologue(cPlaneOff, sizeof(cPlaneOff), /*allowLeafFieldGetter=*/false)) {
                    gMeta.surfGetPlaneOffFn = fnPlaneOff;
                }
            }
            gMeta.protSurfFnsReady = true;
        } else {
            IORES_LOG("protected iosurface resolve fail-closed: slideMatch=%u lookupOk=%u mdOk=%u",
                      (rootSlide == slide) ? 1u : 0u, fn_ok(fnLookup) ? 1u : 0u,
                      fn_ok(fnGetMd) ? 1u : 0u);
        }
    } else {
        IORES_LOG("protected iosurface resolve fail-closed: missing BootKC symbols (rootMeta=%u lookup=%u md=%u)",
                  (gMeta.ioSurfaceRoot && diskRootGMeta != 0ull) ? 1u : 0u,
                  (diskRootLookup != 0ull) ? 1u : 0u,
                  (diskGetMemDesc != 0ull) ? 1u : 0u);
    }

    // Decode exact field offsets when getters are simple leaf loads (zero indirect calls under lock).
    uint8_t cW[16] {}, cH[16] {}, cBpr[16] {}, cId[16] {};
    uint32_t oW = 0u, oH = 0u, oBpr = 0u, oId = 0u;
    uint32_t bW = 0u, bH = 0u, bBpr = 0u, bId = 0u;
    if (safe_kv_read(fnW, cW, sizeof(cW)) && safe_kv_read(fnH, cH, sizeof(cH)) &&
        safe_kv_read(fnBpr, cBpr, sizeof(cBpr)) && safe_kv_read(fnId, cId, sizeof(cId)) &&
        decode_x86_this_field_getter(cW, sizeof(cW), &oW, &bW) &&
        decode_x86_this_field_getter(cH, sizeof(cH), &oH, &bH) &&
        decode_x86_this_field_getter(cBpr, sizeof(cBpr), &oBpr, &bBpr) &&
        decode_x86_this_field_getter(cId, sizeof(cId), &oId, &bId)) {
        gMeta.surfOffW      = oW;
        gMeta.surfOffH      = oH;
        gMeta.surfOffBpr    = oBpr;
        gMeta.surfOffId     = oId;
        gMeta.surfOffsReady = true;
    }
    return true;
}

const OSMetaClass *lookup_meta(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    if (!sym) return nullptr;
    const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return mc;
}

// One-shot serialized initialization under gMetaInitLock (strictly OUTSIDE gResRegLock).
// Fails gProber closed cleanly if dynamic pmap or IOAccelMemory::getLength verification fails.
bool ensure_meta_cache() {
    const uint32_t st = __atomic_load_n(&gMeta.inited, __ATOMIC_ACQUIRE);
    if (st == 1u) {
        return gMeta.sysMem && gMeta.vidMem && gMeta.memDesc &&
               gMeta.ioSurface && gMeta.res2 && gMeta.accel2 &&
               gMeta.memGetLenSlot != 0u;
    }
    if (st == 2u) return false;

    ensure_locks();
    if (!gMetaInitLock) return false;

    ProbeField failField = ProbeField::kNone;
    bool ok = false;
    {
        ScopedLock mlk(gMetaInitLock);
        const uint32_t recheck = __atomic_load_n(&gMeta.inited, __ATOMIC_ACQUIRE);
        if (recheck == 1u) {
            return gMeta.sysMem && gMeta.vidMem && gMeta.memDesc &&
                   gMeta.ioSurface && gMeta.res2 && gMeta.accel2 &&
                   gMeta.memGetLenSlot != 0u;
        }
        if (recheck == 2u) return false;

        if (!resolve_pmap_symbols_locked()) {
            failField = ProbeField::kClassSize;
            __atomic_store_n(&gMeta.inited, 2u, __ATOMIC_RELEASE);
        } else {
            const OSMetaClass *sm   = lookup_meta("IOAccelSysMemory");
            const OSMetaClass *vm   = lookup_meta("IOAccelVidMemory");
            const OSMetaClass *md   = lookup_meta("IOMemoryDescriptor");
            const OSMetaClass *surf = lookup_meta("IOSurface");
            const OSMetaClass *r2   = lookup_meta("IOAccelResource2");
            const OSMetaClass *acc  = lookup_meta("IOGraphicsAccelerator2");
            if (!sm || !vm || !md || !surf || !r2 || !acc) {
                return false; // Transient early boot before IOAcceleratorFamily2 registers.
            }
            gMeta.sysMem        = sm;
            gMeta.vidMem        = vm;
            gMeta.memDesc       = md;
            gMeta.ioSurface     = surf;
            gMeta.ioSurfaceRoot = lookup_meta("IOSurfaceRoot");
            gMeta.res2          = r2;
            gMeta.accel2        = acc;
            uint64_t metaVt = 0ull, metaGetFn = 0ull;
            if (safe_kv_read(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(r2)), &metaVt, sizeof(metaVt)) &&
                kptr_aligned(metaVt) &&
                safe_kv_read(metaVt + 7ull * 8ull, &metaGetFn, sizeof(metaGetFn)) &&
                kptr_ok_u64(metaGetFn)) {
                gMeta.osMetaGetMetaFn = metaGetFn;
            }
            gMeta.resSize   = r2->getClassSize();
            gMeta.vmSize    = vm->getClassSize();
            gMeta.smSize    = sm->getClassSize();
            gMeta.surfSize  = surf->getClassSize();

            if (!resolve_ioaccel_get_length_locked()) {
                failField = ProbeField::kGetLength;
                __atomic_store_n(&gMeta.inited, 2u, __ATOMIC_RELEASE);
            } else {
                // Best-effort Tier 1 BootKC IOSurface getter resolution; falls back cleanly
                // to non-poisoning Tier 2 probing if BootKC is unavailable.
                (void)resolve_bootkc_iosurface_getters_locked();
                __atomic_store_n(&gMeta.inited, 1u, __ATOMIC_RELEASE);
                ok = true;
            }
        }
    }

    if (ok && (gMeta.surfOffsReady || gMeta.surfFnsReady) && gResRegLock) {
        ScopedLock lk(gResRegLock);
        bool latched = false;
        if (gMeta.surfOffsReady) {
            latched = gProber.latch_surf_offsets_from_getters(
                gMeta.surfSize, gMeta.surfOffW, gMeta.surfOffH, gMeta.surfOffBpr, gMeta.surfOffId);
        }
        if (!latched && gMeta.surfFnsReady) {
            gProber.mark_surf_getters_available();
        }
    }

    if (!ok && failField != ProbeField::kNone) {
        if (gResRegLock) {
            ScopedLock lk(gResRegLock);
            (void)gProber.fail(failField, 0u);
            log_prober_transition(gProber);
        } else {
            (void)gProber.fail(failField, 0u);
            log_prober_transition(gProber);
        }
    }
    return ok;
}

// Every OSMetaClass subclass in XNU, SysKC, AuxKC, and BootKC (including
// AccelLateMetaClass) inherits OSMetaClass::getMetaClass() at vtable slot 7.
// Matching mcVt[7] == gMeta.osMetaGetMetaFn proves mcAddr is a real OSMetaClass*
// without executing any indirect call.
bool is_known_metaclass_ptr(uint64_t mcAddr) {
    if (!kptr_aligned(mcAddr) || gMeta.osMetaGetMetaFn == 0ull) return false;
    uint64_t mcVt = 0ull;
    if (!safe_kv_read(mcAddr, &mcVt, sizeof(mcVt)) || !kptr_aligned(mcVt)) return false;
    if (mcVt < kKernelMinPtr + 16ull) return false;
    uint64_t hdr[2] {};
    if (!safe_kv_read(mcVt - 16ull, hdr, sizeof(hdr)) || hdr[0] != 0ull || hdr[1] != 0ull) {
        return false;
    }
    uint64_t fn7 = 0ull;
    if (!safe_kv_read(mcVt + 7ull * 8ull, &fn7, sizeof(fn7))) return false;
    return fn7 == gMeta.osMetaGetMetaFn;
}

// Fault-free, zero-indirect-call OSMetaClass type check:
// 1. Validate every accessed page via dynamically resolved pmap_find_phys(*kernel_pmap, page).
// 2. Verify Itanium C++ vtable header (offset_to_top==0, rtti==0).
// 3. Statically decode getMetaClass() x86-64 stub at vt[7] (tolerating optional CET endbr64,
//    1-hop E9 tail-call thunks, and near-page-boundary 8B frameless stubs) without ever
//    executing an indirect call through an unvalidated pointer.
// 4. Verify decoded OSMetaClass* vtable matches Apple/Garnet OSMetaClass before walking
//    the non-virtual OSMetaClass::getSuperClass() chain.
bool safe_is_meta(uint64_t addr, const OSMetaClass *targetMeta) {
    if (!targetMeta || !kptr_aligned(addr)) return false;

    uint64_t vptr = 0ull;
    if (!safe_kv_read(addr, &vptr, sizeof(vptr)) || !kptr_aligned(vptr)) return false;
    if (vptr < kKernelMinPtr + 16ull) return false;

    uint64_t vtHdr[2] {};
    if (!safe_kv_read(vptr - 16ull, vtHdr, sizeof(vtHdr))) return false;
    if (vtHdr[0] != 0ull || vtHdr[1] != 0ull) return false;

    uint64_t getMetaFn = 0ull;
    if (!safe_kv_read(vptr + 7ull * 8ull, &getMetaFn, sizeof(getMetaFn)) ||
        !kptr_ok_u64(getMetaFn)) {
        return false;
    }

    uint64_t fnAddr = getMetaFn;
    uint64_t symAddr = 0ull;
    bool isIndirect = false;
    bool decoded = false;
    for (uint32_t hop = 0u; hop < 2u; ++hop) {
        uint8_t stub[20] {};
        const size_t got = read_kv_stub(fnAddr, stub, sizeof(stub));
        if (got < 5u) return false;
        uint64_t tailTarget = 0ull;
        if (decode_x86_get_metaclass_stub(fnAddr, stub, got, &symAddr, &isIndirect, &tailTarget)) {
            decoded = true;
            break;
        }
        if (hop == 0u && tailTarget != 0ull && kptr_ok_u64(tailTarget)) {
            fnAddr = tailTarget;
            continue;
        }
        return false;
    }
    if (!decoded) return false;

    uint64_t mcAddr = symAddr;
    if (isIndirect) {
        if (!kptr_aligned(symAddr) || !safe_kv_read(symAddr, &mcAddr, sizeof(mcAddr))) {
            return false;
        }
    }
    if (!kptr_aligned(mcAddr)) return false;

    const uint64_t targetAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(targetMeta));
    if (mcAddr == targetAddr) return true;

    for (uint32_t depth = 0u; depth < 16u && kptr_aligned(mcAddr); ++depth) {
        if (mcAddr == targetAddr) return true;
        if (!is_known_metaclass_ptr(mcAddr) || !safe_kv_mapped(mcAddr, sizeof(OSMetaClass))) {
            return false;
        }
        const OSMetaClass *mc = reinterpret_cast<const OSMetaClass *>(static_cast<uintptr_t>(mcAddr));
        const OSMetaClass *sup = mc->getSuperClass();
        mcAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sup));
    }
    return false;
}

struct KernelMetaReader {
    bool rd64(uint64_t addr, uint64_t *out) const {
        return out && safe_kv_read(addr, out, sizeof(*out));
    }
    bool rd32(uint64_t addr, uint32_t *out) const {
        return out && safe_kv_read(addr, out, sizeof(*out));
    }
    bool is_kptr(uint64_t p) const      { return kptr_aligned(p) && safe_kv_mapped(p, 8u); }
    bool is_sysmem(uint64_t p) const    { return safe_is_meta(p, gMeta.sysMem); }
    bool is_vidmem(uint64_t p) const    { return safe_is_meta(p, gMeta.vidMem); }
    bool is_md(uint64_t p) const        { return safe_is_meta(p, gMeta.memDesc); }
    bool is_iosurface(uint64_t p) const { return safe_is_meta(p, gMeta.ioSurface); }
    bool is_resource2(uint64_t p) const { return safe_is_meta(p, gMeta.res2); }
    bool is_accel(uint64_t p) const     { return safe_is_meta(p, gMeta.accel2); }
};

// Tier 1 virtual getter: IOAccelMemory::getLength() at dynamically verified vtable slot.
// AuxKC subclasses (GarnetSysMemory / GarnetVidMemory) populate slot 36 with naked
// forwarder thunks in GarnetAccel.kext, so match either the verified family getter
// directly or a validated IOAccelSysMemory / IOAccelVidMemory OSMetaClass subclass.
uint64_t ioaccel_mem_get_length(void *memObj) {
    if (!kptr_aligned_ptr(memObj) || gMeta.memGetLenSlot == 0u) return 0ull;
    const uint64_t objAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(memObj));
    uint64_t vtAddr = 0ull;
    uint64_t fnAddr = 0ull;
    if (!safe_kv_read(objAddr, &vtAddr, sizeof(vtAddr)) || !kptr_aligned(vtAddr)) return 0ull;
    const uint64_t slotAddr = vtAddr + static_cast<uint64_t>(gMeta.memGetLenSlot) * 8ull;
    if (!safe_kv_read(slotAddr, &fnAddr, sizeof(fnAddr)) || !kptr_ok_u64(fnAddr)) {
        return 0ull;
    }
    using GetLenFn = uint64_t (*)(const void *);
    if (fnAddr == gMeta.sysMemGetLenFn || fnAddr == gMeta.vidMemGetLenFn) {
        return reinterpret_cast<GetLenFn>(static_cast<uintptr_t>(fnAddr))(memObj);
    }
    const bool isSys = safe_is_meta(objAddr, gMeta.sysMem);
    const bool isVid = !isSys && safe_is_meta(objAddr, gMeta.vidMem);
    switch (select_mem_get_length_target(
        fnAddr, gMeta.sysMemGetLenFn, gMeta.vidMemGetLenFn, isSys, isVid)) {
    case MemLenTarget::kCallSlotFn:
        return reinterpret_cast<GetLenFn>(static_cast<uintptr_t>(fnAddr))(memObj);
    case MemLenTarget::kCallSysMemBase:
        return reinterpret_cast<GetLenFn>(static_cast<uintptr_t>(gMeta.sysMemGetLenFn))(memObj);
    case MemLenTarget::kCallVidMemBase:
        return reinterpret_cast<GetLenFn>(static_cast<uintptr_t>(gMeta.vidMemGetLenFn))(memObj);
    case MemLenTarget::kReject:
    default:
        return 0ull;
    }
}

inline void retain_bo(GarnetSharedVramBo *bo) {
    if (bo) __atomic_add_fetch(&bo->refcnt, 1u, __ATOMIC_RELAXED);
}

inline VRAMAllocation to_vram_alloc(const PurePooledVram &p) {
    VRAMAllocation a {};
    a.gpu_va    = p.gpuVa;
    a.cpu_ptr   = reinterpret_cast<void *>(static_cast<uintptr_t>(p.cpuPtr));
    a.size      = p.size;
    a.alignment = p.alignment;
    return a;
}

inline void free_retired_pooled_locked(const PurePooledVram &p) {
    if (!gCtx || p.size == 0ull) return;
    const VRAMAllocation a = to_vram_alloc(p);
    if (p.vis) gCtx->gmc.vram_alloc.free(a);
    else       gCtx->gmc.vram_alloc_hi.free(a);
}

void defer_pooled_list_unlocked(const PurePooledVram *list, uint32_t count) {
    if (!list || count == 0u || n1c_hung() || !gCtx) return;
    for (uint32_t i = 0u; i < count; ++i) {
        if (list[i].size == 0ull) continue;
        vram_reclaim_or_defer(to_vram_alloc(list[i]), !list[i].vis,
                              list[i].retireGfxSeq, list[i].retireKcqSeq, false);
    }
}

void drain_zero_quarantine_locked() {
    if (!gCtx || gZeroQuarantine.count == 0u) return;
    if (n1c_hung()) {
        gZeroQuarantine.discard_on_hang();
        return;
    }
    const auto &sdma = gCtx->sdma.instance[0];
    const bool sdmaClear = !sdma.unresolved_fence && !sdma.dma_unconfirmed;
    if (!sdmaClear) return;
    uint32_t n = 0u;
    PurePooledVram item {};
    while (gZeroQuarantine.pop_one_safe(true, &item)) {
        free_retired_pooled_locked(item);
        ++n;
    }
    if (n > 0u) telemetry_v2_sync_vram(gCtx);
}

void iova_cache_invalidate_bo(uint64_t boKey, bool quarantine);

// Reclaim a detached VRAM allocation strictly outside gResRegLock and Ranks 0..4,
// issuing async GL2 invalidation for GFX12 Inline DCC ranges (quarantining on failure)
// and deferring pool return until in-flight GFX/KCQ work retires.
void reclaim_vram_allocation_unlocked(const VRAMAllocation &vram, bool vis, bool dcc, bool leak) {
    if (leak || n1c_hung() || !gCtx || vram.size == 0ull) return;

    const bool needGl2Inv = dcc || bo_needs_free_gl2_inv(vis, dcc);
    uint64_t invSeq = 0ull;
    bool invOk = true;
    if (needGl2Inv) {
        IOReturn irc = bo_gpu_gl2_inv_async(&invSeq);
        if (irc != kIOReturnSuccess && !n1c_hung() && gCtx->cp.inited) {
            const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
            const uint64_t curKcq = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            if (curGfx > gfx_seq_read()) (void)wait_gfx_seq(curGfx, kWaitCapNs, nullptr);
            if (curKcq > kcq_seq_read()) (void)kcq_wait(curKcq, kWaitCapNs, nullptr);
            irc = bo_gpu_gl2_inv_async(&invSeq);
        }
        if (irc != kIOReturnSuccess) {
            invOk = (!gCtx->cp.inited && !n1c_hung());
        }
    }
    if (!invOk) {
        IORES_LOG("reclaim_vram: DCC GL2 inv failed (%llu KiB at mc %#llx, hung=%u); quarantining",
                  static_cast<unsigned long long>(vram.size >> 10),
                  static_cast<unsigned long long>(vram.gpu_va),
                  n1c_hung() ? 1u : 0u);
        return;
    }
    uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    if (invSeq > gfxE) gfxE = invSeq;
    const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    vram_reclaim_or_defer(vram, !vis, gfxE, kcqE, needGl2Inv && invSeq != 0ull);
}

void release_bo_internal(GarnetSharedVramBo *bo, bool leak) {
    if (!bo) return;
    if (__atomic_sub_fetch(&bo->refcnt, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    // Unlink from the live shared-BO list under leaf gResRegLock before any
    // IOVA/display-VM/VRAM teardown (callers never hold gResRegLock here).
    if (gResRegLock) {
        ScopedLock lk(gResRegLock);
        gLiveSharedBos.unlink(bo);
    }

    // Evict any cached persistent IOVA mapping, warm GART slot, and cached VMID 15
    // display mapping strictly outside gResRegLock and Ranks 0..4 before freeing the BO struct.
    const uint64_t boKey = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bo));
    const bool effLeak = leak || n1c_hung();
    iova_cache_invalidate_bo(boKey, effLeak);
    display_vm_evict_vram_bo(boKey, effLeak);

    if (!leak && !n1c_hung() && gCtx && bo->vram.size != 0ull) {
        // Flush/invalidate GL2 before recycling or reclaiming GFX12 Inline DCC blocks
        // (both visible and hi-pool) so stale compressed GL2 lines can never write back
        // onto reused non-DCC VRAM.
        const bool needGl2Inv = bo->dcc || bo_needs_free_gl2_inv(bo->vis, bo->dcc);
        uint64_t invSeq = 0ull;
        bool invOk = true;
        if (needGl2Inv) {
            IOReturn irc = bo_gpu_gl2_inv_async(&invSeq);
            if (irc != kIOReturnSuccess && !n1c_hung() && gCtx->cp.inited) {
                const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                const uint64_t curKcq = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
                if (curGfx > gfx_seq_read()) (void)wait_gfx_seq(curGfx, kWaitCapNs, nullptr);
                if (curKcq > kcq_seq_read()) (void)kcq_wait(curKcq, kWaitCapNs, nullptr);
                irc = bo_gpu_gl2_inv_async(&invSeq);
            }
            if (irc != kIOReturnSuccess) {
                invOk = (!gCtx->cp.inited && !n1c_hung());
            }
        }
        if (!invOk) {
            IORES_LOG("release_bo: DCC GL2 inv failed (%llu KiB at mc %#llx, hung=%u); quarantining",
                      static_cast<unsigned long long>(bo->vram.size >> 10),
                      static_cast<unsigned long long>(bo->vram.gpu_va),
                      n1c_hung() ? 1u : 0u);
            IOFree(bo, sizeof(GarnetSharedVramBo));
            return;
        }
        uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        if (invSeq > gfxE) gfxE = invSeq;
        const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        if (PureVramRecyclePool::can_pool(bo->owner_uid, bo->owner_pid, bo->vram.size, bo->was_shared) &&
            gVramPoolLock) {
            PurePooledVram entry {};
            entry.gpuVa        = bo->vram.gpu_va;
            entry.cpuPtr       = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bo->vram.cpu_ptr));
            entry.size         = bo->vram.size;
            entry.alignment    = bo->vram.alignment;
            entry.ownerUid     = bo->owner_uid;
            entry.ownerPid     = bo->owner_pid;
            entry.vis          = bo->vis;
            entry.wasShared    = bo->was_shared;
            entry.swizzleMode  = bo->swizzle_mode;
            entry.bpe          = bo->bpe;
            entry.dcc          = bo->dcc;
            entry.width        = bo->width;
            entry.height       = bo->height;
            entry.vramPitch    = bo->vram_pitch;
            entry.retireGfxSeq = gfxE;
            entry.retireKcqSeq = kcqE;

            constexpr size_t kEvictedBytes = sizeof(PurePooledVram) * kVramRecyclePoolCap;
            auto *evicted = static_cast<PurePooledVram *>(IOMalloc(kEvictedBytes));
            if (evicted) {
                bzero(evicted, kEvictedBytes);
                uint32_t nEvicted = 0u;
                uint32_t nDefer = 0u;
                bool pooled = false;
                bool freedAny = false;
                {
                    ScopedLock vp(gVramPoolLock);
                    deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
                    drain_zero_quarantine_locked();
                    if (n1c_hung()) {
                        gRecyclePool.discard_on_hang();
                        gZeroQuarantine.discard_on_hang();
                        IOFree(evicted, kEvictedBytes);
                        IOFree(bo, sizeof(GarnetSharedVramBo));
                        return;
                    }
                    pooled = gRecyclePool.retire_push(entry, evicted, &nEvicted, kVramRecyclePoolCap);
                    const uint64_t gfxR = gfx_seq_read();
                    const uint64_t kcqR = kcq_seq_read();
                    for (uint32_t i = 0u; i < nEvicted; ++i) {
                        if (gfxR >= evicted[i].retireGfxSeq && kcqR >= evicted[i].retireKcqSeq) {
                            free_retired_pooled_locked(evicted[i]);
                            freedAny = true;
                        } else {
                            if (nDefer != i) evicted[nDefer] = evicted[i];
                            ++nDefer;
                        }
                    }
                    if (freedAny) telemetry_v2_sync_vram(gCtx);
                }
                defer_pooled_list_unlocked(evicted, nDefer);
                IOFree(evicted, kEvictedBytes);
                if (pooled) {
                    IOFree(bo, sizeof(GarnetSharedVramBo));
                    return;
                }
            }
        }
        vram_reclaim_or_defer(bo->vram, !bo->vis, gfxE, kcqE, needGl2Inv && invSeq != 0ull);
    } else if (n1c_hung() && gVramPoolLock) {
        ScopedLock vp(gVramPoolLock);
        gRecyclePool.discard_on_hang();
        gZeroQuarantine.discard_on_hang();
    }
    IOFree(bo, sizeof(GarnetSharedVramBo));
}

GarnetVmEntry *find_vm_locked(void *vmSelf) {
    if (!gVmTable || !vmSelf) return nullptr;
    for (uint32_t i = 0u; i < gVmEnd.value; ++i) {
        if (gVmTable[i].inUse && gVmTable[i].vm_self == vmSelf) return &gVmTable[i];
    }
    return nullptr;
}

GarnetResEntry *find_res_locked(void *resSelf) {
    if (!gResTable || !resSelf) return nullptr;
    for (uint32_t i = 0u; i < gResEnd.value; ++i) {
        if (gResTable[i].inUse && gResTable[i].res_self == resSelf) return &gResTable[i];
    }
    return nullptr;
}

void table_usage_locked(uint32_t &vmUsed, uint32_t &resUsed) {
    vmUsed = 0u;
    resUsed = 0u;
    if (gVmTable) {
        for (uint32_t i = 0u; i < gVmEnd.value; ++i) {
            if (gVmTable[i].inUse) ++vmUsed;
        }
    }
    if (gResTable) {
        for (uint32_t i = 0u; i < gResEnd.value; ++i) {
            if (gResTable[i].inUse) ++resUsed;
        }
    }
}

GarnetResEntry *alloc_or_find_res_locked(void *resSelf) {
    if (!ensure_tables_locked() || !resSelf) return nullptr;
    uint32_t slot = gResEnd.value;
    for (uint32_t i = 0u; i < gResEnd.value; ++i) {
        if (gResTable[i].inUse && gResTable[i].res_self == resSelf) return &gResTable[i];
        if (!gResTable[i].inUse && slot == gResEnd.value) slot = i;
    }
    if (slot >= kResTableCap) return nullptr;
    GarnetResEntry *e = &gResTable[slot];
    bzero(e, sizeof(*e));
    e->inUse = true;
    e->res_self = resSelf;
    e->seq = ++gResSeq;
    gResEnd.used(slot);
    return e;
}

// ---- Concurrent Multi-Slot VMID 0 GART + Bounded LRU Persistent IOVA Cache --

volatile uint32_t gGartArenaReady { 0u };

void sync_iova_telemetry_locked(bool holdCacheLock, bool holdSlotLock) {
    uint64_t hits = 0ull, misses = 0ull, evictions = 0ull, cachedBytes = 0ull;
    uint32_t cachedEntries = 0u, slotsTotal = 0u, slotsInUse = 0u;
    if (holdCacheLock) {
        hits          = gIovaCache.hits;
        misses        = gIovaCache.misses;
        evictions     = gIovaCache.evictions;
        cachedBytes   = gIovaCache.usedBytes;
        cachedEntries = gIovaCache.entryCount;
    } else if (gIovaCacheLock) {
        ScopedLock cl(gIovaCacheLock);
        hits          = gIovaCache.hits;
        misses        = gIovaCache.misses;
        evictions     = gIovaCache.evictions;
        cachedBytes   = gIovaCache.usedBytes;
        cachedEntries = gIovaCache.entryCount;
    }
    if (holdSlotLock) {
        slotsTotal = gGartSlots.slotCount;
        slotsInUse = gGartSlots.in_use_count();
    } else if (gGartSlotLock) {
        ScopedLock sl(gGartSlotLock);
        slotsTotal = gGartSlots.slotCount;
        slotsInUse = gGartSlots.in_use_count();
    }
    dma_telemetry_update_cache_stats(hits, misses, evictions, cachedBytes,
                                     cachedEntries, slotsTotal, slotsInUse);
}

void release_cached_iova_record(CachedIovaRecord *rec, bool quarantine) {
    if (!rec) return;
    rec->dma.release(quarantine);
    if (rec->md) {
        if (!quarantine) {
            if (rec->mdPrepared) {
                rec->md->complete(kIODirectionInOut);
            }
            rec->md->release();
        }
        rec->md = nullptr;
    }
    IOFree(rec, sizeof(CachedIovaRecord));
}

struct GartEvictKey {
    uint64_t boKey { 0ull };
    uint64_t mdKey { 0ull };
};

// Overwrite hardware VMID 0 GART PTEs for any paging slots referencing
// keys[0..keyCount-1] with dummyPte (or 0ull if dummy_page_bus == 0) and flush
// GFXHUB VMID 0 TLB strictly BEFORE unmapping the underlying AppleVTD IOVAs.
// Must be called strictly OUTSIDE gResRegLock, gIovaCacheLock, gGartSlotLock,
// and Ranks 0..4. Returns false if GPU is hung, busy-wait times out, or TLB
// flush fails (caller MUST quarantine evicted records rather than unmapping).
bool clear_gart_slots_for_keys(const GartEvictKey *keys, uint32_t keyCount) {
    if (!keys || keyCount == 0u) return true;
    if (!gGartSlotLock || __atomic_load_n(&gGartArenaReady, __ATOMIC_ACQUIRE) == 0u) {
        return true;
    }
    if (n1c_hung()) {
        ScopedLock sl(gGartSlotLock);
        for (uint32_t k = 0u; k < keyCount; ++k) {
            if (keys[k].boKey != 0ull) {
                gGartSlots.invalidate_key(keys[k].boKey);
            }
        }
        return false;
    }

    for (uint32_t attempt = 0u; attempt < 200u; ++attempt) {
        garnet_dma::GartClearSlot claimed[garnet_dma::kGartPagingMaxSlots] {};
        uint32_t nClaimed = 0u;
        bool hadBusy = false;
        {
            ScopedLock sl(gGartSlotLock);
            for (uint32_t k = 0u; k < keyCount; ++k) {
                nClaimed += gGartSlots.claim_slots_for_key(
                    keys[k].boKey, keys[k].mdKey,
                    claimed + nClaimed,
                    garnet_dma::kGartPagingMaxSlots - nClaimed,
                    &hadBusy);
            }
        }

        if (nClaimed > 0u) {
            bool flushOk = false;
            if (gCtx && gCtx->dev && gCtx->gmc.inited && !n1c_hung()) {
                const uint64_t dummyPte = (gCtx->gmc.dummy_page_bus != 0ull)
                                              ? ((gCtx->gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW)
                                              : 0ull;
                bool writesOk = true;
                for (uint32_t i = 0u; i < nClaimed; ++i) {
                    const uint64_t firstPte = (claimed[i].slotMc - gCtx->gmc.gart_start) >> kPageShift;
                    const uint64_t pteByteOff = gCtx->gmc.gart_pt_vram_offset + firstPte * 8ull;
                    const uint64_t spanBytes = static_cast<uint64_t>(claimed[i].pages) * 8ull;
                    if (!bar0_range_ok(*gCtx->dev, pteByteOff, spanBytes)) {
                        writesOk = false;
                        break;
                    }
                    for (uint32_t p = 0u; p < claimed[i].pages; ++p) {
                        WBAR0_64_WC(*gCtx->dev, pteByteOff + static_cast<uint64_t>(p) * 8ull, dummyPte);
                    }
                }
                if (writesOk) {
                    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
                    if (gfxGuard.ok()) {
                        ScopedLock tlb(gTlbLock);
                        storeFence();
                        (void)gmc_hdp_flush(*gCtx->dev);
                        flushOk = (gmc_flush_gpu_tlb_awake(*gCtx->dev, gCtx->gmc,
                                                           gCtx->gmc.gfxhub, 0u, 0u) == kIOReturnSuccess);
                    }
                }
            }
            {
                ScopedLock sl(gGartSlotLock);
                gGartSlots.finish_cleared_slots(claimed, nClaimed, flushOk);
            }
            if (!flushOk) {
                return false;
            }
        }

        if (!hadBusy) {
            return true;
        }
        IOSleep(1);
        if (n1c_hung()) return false;
    }
    return false;
}

void iova_cache_invalidate_bo(uint64_t boKey, bool quarantine) {
    if (boKey == 0ull) return;

    void *firstBatch[16] {};
    uint32_t nFirst = 0u;
    if (gIovaCacheLock) {
        ScopedLock cl(gIovaCacheLock);
        if (gIovaCacheInited) {
            nFirst = gIovaCache.invalidate_bo(boKey, firstBatch, 16u);
        }
    }

    bool tlbOk = false;
    if (quarantine || n1c_hung()) {
        if (gGartSlotLock) {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.invalidate_key(boKey);
        }
    } else {
        const GartEvictKey key { boKey, 0ull };
        tlbOk = clear_gart_slots_for_keys(&key, 1u);
    }

    const bool finalQuarantine = quarantine || !tlbOk || n1c_hung();
    for (uint32_t i = 0u; i < nFirst; ++i) {
        release_cached_iova_record(static_cast<CachedIovaRecord *>(firstBatch[i]), finalQuarantine);
    }

    if (gIovaCacheLock && nFirst == 16u) {
        for (;;) {
            void *more[16] {};
            uint32_t nMore = 0u;
            {
                ScopedLock cl(gIovaCacheLock);
                if (gIovaCacheInited) {
                    nMore = gIovaCache.invalidate_bo(boKey, more, 16u);
                }
            }
            if (nMore == 0u) break;
            for (uint32_t i = 0u; i < nMore; ++i) {
                release_cached_iova_record(static_cast<CachedIovaRecord *>(more[i]), finalQuarantine);
            }
        }
    }
    sync_iova_telemetry_locked(false, false);
}

IOReturn ensure_gart_paging_arena(BringupContext &ctx) {
    if (__atomic_load_n(&gGartArenaReady, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnSuccess;
    }
    if (!ctx.dev || !ctx.gmc.inited || !gGartSlotLock || !gVmidLock) {
        return kIOReturnNotReady;
    }
    ScopedLock vl(gVmidLock);
    if (__atomic_load_n(&gGartArenaReady, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnSuccess;
    }
    if (ctx.gmc.gart_bump_offset < kPage) {
        ctx.gmc.gart_bump_offset = kPage;
    }
    constexpr uint64_t kHeadroomBytes = 64ull << 20; // preserve >= 64 MiB for static rings/fences/UMQ/S3
    const uint64_t remain = (ctx.gmc.gart_size > ctx.gmc.gart_bump_offset)
                                ? (ctx.gmc.gart_size - ctx.gmc.gart_bump_offset)
                                : 0ull;
    const uint64_t usable = (remain > kHeadroomBytes) ? (remain - kHeadroomBytes) : remain;
    uint32_t numSlots = static_cast<uint32_t>(usable / garnet_dma::kGartPagingSlotBytes);
    if (numSlots == 0u) return kIOReturnNoSpace;
    if (numSlots > garnet_dma::kGartPagingMaxSlots) {
        numSlots = garnet_dma::kGartPagingMaxSlots;
    }
    const uint64_t arenaBytes = static_cast<uint64_t>(numSlots) * garnet_dma::kGartPagingSlotBytes;
    const uint64_t baseMc = ctx.gmc.gart_start + ctx.gmc.gart_bump_offset;
    ctx.gmc.gart_bump_offset += arenaBytes;

    // Reserve a dedicated 64 KiB-aligned VMID 0 GART window for GFX12 Inline DCC
    // SDMA7 detile/tile (requires PTE.DCC=1 on the tiled VRAM address) plus a 1 MiB
    // read-only zero linear source window for coherent SDMA7 DCC zeroing, while
    // preserving >= 64 MiB headroom for static rings/fences/UMQ/S3.
    const uint64_t dccOff = align_up_64k(ctx.gmc.gart_bump_offset);
    if (dccOff != 0ull && ctx.gmc.gart_size > dccOff &&
        (ctx.gmc.gart_size - dccOff) >= (kDccGartWindowBytes + kDccZeroLinearBytes + kHeadroomBytes)) {
        gDccGartBaseMc   = ctx.gmc.gart_start + dccOff;
        gDccGartBytes    = kDccGartWindowBytes;
        gDccZeroLinearMc = gDccGartBaseMc + kDccGartWindowBytes;
        ctx.gmc.gart_bump_offset = dccOff + kDccGartWindowBytes + kDccZeroLinearBytes;
    }

    {
        ScopedLock sl(gGartSlotLock);
        if (!gGartSlots.init(baseMc, numSlots, garnet_dma::kGartPagingSlotBytes)) {
            return kIOReturnInternalError;
        }
    }
    __atomic_store_n(&gGartArenaReady, 1u, __ATOMIC_RELEASE);
    IORES_LOG("VMID 0 multi-slot GART paging arena ready: %u x %llu MiB = %llu MiB @ mc %#llx (dcc_win=%llu MiB @ %#llx)",
              numSlots,
              static_cast<unsigned long long>(garnet_dma::kGartPagingSlotBytes >> 20),
              static_cast<unsigned long long>(arenaBytes >> 20),
              static_cast<unsigned long long>(baseMc),
              static_cast<unsigned long long>(gDccGartBytes >> 20),
              static_cast<unsigned long long>(gDccGartBaseMc));
    sync_iova_telemetry_locked(false, false);
    return kIOReturnSuccess;
}

SDMALinearCopyOp *ensure_slot_batch_ops(uint32_t slotIdx) {
    if (slotIdx >= garnet_dma::kGartPagingMaxSlots) return nullptr;
    SDMALinearCopyOp *ops = __atomic_load_n(&gSlotBatchOps[slotIdx], __ATOMIC_ACQUIRE);
    if (ops != nullptr) return ops;
    auto *fresh = static_cast<SDMALinearCopyOp *>(
        IOMalloc(static_cast<size_t>(kStageBatchOpsCap) * sizeof(SDMALinearCopyOp)));
    if (!fresh) return nullptr;
    SDMALinearCopyOp *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gSlotBatchOps[slotIdx], &expected, fresh, false,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        IOFree(fresh, static_cast<size_t>(kStageBatchOpsCap) * sizeof(SDMALinearCopyOp));
        return expected;
    }
    return fresh;
}

struct PagingIovaLease {
    CachedIovaRecord *rec       { nullptr };
    uint32_t          cacheIdx  { garnet_dma::kLruIovaMaxEntries };
    bool              transient { false };
};

IOReturn acquire_paging_iova(uint64_t boKey, IOMemoryDescriptor *md, uint64_t mdLen,
                             PagingIovaLease *outLease) {
    if (!outLease || !md || mdLen == 0ull || !gIovaCacheLock) return kIOReturnBadArgument;
    *outLease = PagingIovaLease {};
    const uint64_t mdKey = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(md));

    // 1. Fast-path bounded LRU cache lookup (zero IOMMU map/unmap on hot surfaces).
    if (boKey != 0ull) {
        ScopedLock cl(gIovaCacheLock);
        if (!gIovaCacheInited) {
            gIovaCache.init(garnet_dma::kLruIovaDefaultMaxBytes);
            gIovaCacheInited = true;
        }
        void *payload = nullptr;
        const uint32_t hitIdx = gIovaCache.lookup_and_pin(boKey, mdKey, mdLen, &payload);
        if (hitIdx < garnet_dma::kLruIovaMaxEntries && payload != nullptr) {
            outLease->rec       = static_cast<CachedIovaRecord *>(payload);
            outLease->cacheIdx  = hitIdx;
            outLease->transient = false;
            return kIOReturnSuccess;
        }
    }

    // 2. Cache miss: prepare persistent IODMACommand::kMapped strictly OUTSIDE all locks.
    auto *rec = static_cast<CachedIovaRecord *>(IOMalloc(sizeof(CachedIovaRecord)));
    if (!rec) return kIOReturnNoMemory;
    bzero(rec, sizeof(CachedIovaRecord));
    md->retain();
    rec->md    = md;
    rec->boKey = boKey;
    rec->mdKey = mdKey;
    rec->mdLen = mdLen;

    const IOReturn prepRc = md->prepare(kIODirectionInOut);
    if (prepRc != kIOReturnSuccess) {
        release_cached_iova_record(rec, false);
        return prepRc;
    }
    rec->mdPrepared = true;

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    const kern_return_t mkr = rec->dma.mapScatterGather(
        md, 0ull, mdLen, garnet_dma::kGpuDmaAddressBits,
        /*checkPciBars=*/false, nullptr, 0u, dramTop);
    if (mkr != kIOReturnSuccess || !rec->dma.valid()) {
        release_cached_iova_record(rec, false);
        return (mkr != kIOReturnSuccess) ? mkr : kIOReturnNotReadable;
    }

    // 3. Insert into bounded LRU cache if boKey is cacheable and within global byte cap.
    void *evicted[32] {};
    uint32_t nEvicted = 0u;
    uint32_t insertedIdx = garnet_dma::kLruIovaMaxEntries;
    if (boKey != 0ull && mdLen <= garnet_dma::kLruIovaDefaultMaxBytes) {
        ScopedLock cl(gIovaCacheLock);
        if (!gIovaCacheInited) {
            gIovaCache.init(garnet_dma::kLruIovaDefaultMaxBytes);
            gIovaCacheInited = true;
        }
        insertedIdx = gIovaCache.insert_and_pin(boKey, mdKey, mdLen, rec,
                                                evicted, 32u, &nEvicted);
    }

    // Evict LRU victims strictly OUTSIDE locks: clear hardware GART PTEs and flush
    // VMID 0 TLB in one batch BEFORE unmapping any victim's AppleVTD IOVA.
    if (nEvicted > 0u) {
        GartEvictKey victimKeys[32] {};
        uint32_t nKeys = 0u;
        for (uint32_t i = 0u; i < nEvicted && nKeys < 32u; ++i) {
            auto *victim = static_cast<CachedIovaRecord *>(evicted[i]);
            if (victim && (victim->boKey != 0ull || victim->mdKey != 0ull)) {
                victimKeys[nKeys++] = GartEvictKey { victim->boKey, victim->mdKey };
            }
        }
        const bool tlbOk = clear_gart_slots_for_keys(victimKeys, nKeys);
        const bool quarantine = !tlbOk || n1c_hung();
        for (uint32_t i = 0u; i < nEvicted; ++i) {
            release_cached_iova_record(static_cast<CachedIovaRecord *>(evicted[i]), quarantine);
        }
    }

    outLease->rec       = rec;
    outLease->cacheIdx  = insertedIdx;
    outLease->transient = (insertedIdx >= garnet_dma::kLruIovaMaxEntries);
    sync_iova_telemetry_locked(false, false);
    return kIOReturnSuccess;
}

void release_paging_iova(PagingIovaLease &lease, bool quarantine) {
    if (!lease.rec) return;
    if (lease.transient) {
        bool tlbOk = false;
        if (!quarantine && !n1c_hung()) {
            const GartEvictKey key { lease.rec->boKey, lease.rec->mdKey };
            tlbOk = clear_gart_slots_for_keys(&key, 1u);
        }
        release_cached_iova_record(lease.rec, quarantine || !tlbOk || n1c_hung());
        lease = PagingIovaLease {};
        return;
    }
    void *evictedPayload = nullptr;
    if (gIovaCacheLock && lease.cacheIdx < garnet_dma::kLruIovaMaxEntries) {
        ScopedLock cl(gIovaCacheLock);
        (void)gIovaCache.unpin(lease.cacheIdx, &evictedPayload);
    }
    if (evictedPayload != nullptr) {
        auto *victim = static_cast<CachedIovaRecord *>(evictedPayload);
        bool tlbOk = false;
        if (!quarantine && !n1c_hung()) {
            const GartEvictKey key { victim->boKey, victim->mdKey };
            tlbOk = clear_gart_slots_for_keys(&key, 1u);
        }
        release_cached_iova_record(victim, quarantine || !tlbOk || n1c_hung());
    }
    lease = PagingIovaLease {};
    sync_iova_telemetry_locked(false, false);
}

IOReturn acquire_gart_slot_bounded(uint64_t boKey, uint64_t mdKey, uint64_t sliceOff,
                                   uint32_t nPages, bool allowWarmReuse,
                                   garnet_dma::GartSlotAcquire *outAcq) {
    if (!outAcq || !gGartSlotLock) return kIOReturnNotReady;
    for (uint32_t attempt = 0u; attempt < 200u; ++attempt) {
        {
            ScopedLock sl(gGartSlotLock);
            *outAcq = gGartSlots.acquire(boKey, mdKey, sliceOff, nPages, allowWarmReuse);
            if (outAcq->ok) return kIOReturnSuccess;
        }
        IOSleep(1);
        if (n1c_hung()) return kIOReturnAborted;
    }
    return kIOReturnBusy;
}

IOReturn program_gart_slot_from_iova(BringupContext &ctx,
                                     const garnet_dma::GartSlotAcquire &acq,
                                     const GarnetDmaMapping &dma,
                                     uint64_t mdByteOff, uint64_t byteLen,
                                     uint32_t *outFirstPageOff) {
    if (!outFirstPageOff || !dma.valid() || !dma.pages || byteLen == 0ull) {
        return kIOReturnBadArgument;
    }
    const uint64_t alignedOff = mdByteOff & ~static_cast<uint64_t>(kPage - 1ull);
    const uint32_t pageOff    = static_cast<uint32_t>(mdByteOff - alignedOff);
    const uint64_t spanBytes  = align_up_page(static_cast<uint64_t>(pageOff) + byteLen);
    const uint32_t firstPage  = static_cast<uint32_t>(alignedOff >> kPageShift);
    const uint32_t nPages     = static_cast<uint32_t>(spanBytes >> kPageShift);
    if (nPages == 0u || nPages > kStageMaxPages ||
        firstPage > dma.pageCount || nPages > dma.pageCount - firstPage) {
        return kIOReturnBadArgument;
    }

    if (acq.warmHit) {
        dma_telemetry_note_tlb_flush_skipped();
        *outFirstPageOff = pageOff;
        return kIOReturnSuccess;
    }

    const uint32_t clearEnd = (acq.prevHwPages > nPages) ? acq.prevHwPages : nPages;
    const uint64_t firstPte = (acq.slotMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(clearEnd) * 8ull)) {
        return kIOReturnNoSpace;
    }
    for (uint32_t i = 0u; i < nPages; ++i) {
        const uint64_t pte = (dma.pages[firstPage + i] & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }
    if (clearEnd > nPages) {
        const uint64_t dummyPte = (ctx.gmc.dummy_page_bus != 0ull)
                                      ? ((ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW)
                                      : 0ull;
        for (uint32_t i = nPages; i < clearEnd; ++i) {
            WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
        }
    }

    if (acq.needTlbFlush) {
        ScopedGfxOffGuard gfxGuard(*ctx.dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock tlb(gTlbLock);
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
        const IOReturn fl = gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
        if (fl != kIOReturnSuccess) return fl;
        if (gGartSlotLock) {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.note_tlb_flushed(acq.slotIndex);
        }
    } else {
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
        if (acq.prevHwPages > 0u && gGartSlotLock) {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.note_slot_overwritten(acq.slotIndex, nPages);
        }
        dma_telemetry_note_tlb_flush_skipped();
    }

    *outFirstPageOff = pageOff;
    return kIOReturnSuccess;
}

IOReturn bar0_fallback_transfer(BringupContext &ctx, IOMemoryDescriptor *md,
                                uint64_t vramMc, uint64_t boSize,
                                const TransferPlan &plan, bool vramToSys) {
    const uint64_t t0 = n1c_now_ns();
    if (!ctx.dev || !md || !ctx.dev->bar0 || ctx.gmc.vram_start == 0ull ||
        vramMc < ctx.gmc.vram_start) {
        return kIOReturnNotReady;
    }
    uintptr_t span = 0u;
    if (!bar0_fallback_span(reinterpret_cast<uintptr_t>(const_cast<uint8_t *>(ctx.dev->bar0)),
                            bar0_cpu_bound(*ctx.dev), ctx.gmc.vram_start,
                            vramMc, boSize, &span)) {
        return kIOReturnNoSpace;
    }

    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kBar0BounceBytes));
    if (!bounce) return kIOReturnNoMemory;

    auto *bar0Span = reinterpret_cast<uint8_t *>(span);
    if (vramToSys) {
        amdgpu_hdp_invalidate(*ctx.dev);
    }

    auto copySpan = [&](uint64_t vOff, uint64_t mOff, uint64_t len) -> bool {
        uint64_t done = 0ull;
        while (done < len) {
            const uint32_t chunk = static_cast<uint32_t>(
                (len - done > kBar0BounceBytes) ? kBar0BounceBytes : (len - done));
            if (vramToSys) {
                memcpy(bounce, bar0Span + vOff + done, chunk);
                if (md->writeBytes(static_cast<IOByteCount>(mOff + done), bounce, chunk) != chunk) {
                    return false;
                }
            } else {
                if (md->readBytes(static_cast<IOByteCount>(mOff + done), bounce, chunk) != chunk) {
                    return false;
                }
                memcpy(bar0Span + vOff + done, bounce, chunk);
            }
            done += chunk;
        }
        return true;
    };

    bool ok = true;
    if (plan.bulkLinear) {
        ok = copySpan(0ull, 0ull, plan.totalBytes);
    } else {
        for (uint32_t y = 0u; y < plan.rows; ++y) {
            const uint64_t vOff = static_cast<uint64_t>(y) * plan.vramPitch;
            const uint64_t mOff = static_cast<uint64_t>(y) * plan.surfBpr;
            if (!copySpan(vOff, mOff, plan.rowBytes)) {
                ok = false;
                break;
            }
        }
    }

    if (!vramToSys && ok) {
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
    }
    IOFree(bounce, kBar0BounceBytes);
    const uint64_t t1 = n1c_now_ns();
    if (t1 >= t0) dma_telemetry_note_cpu_copy_ns(t1 - t0);
    return ok ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn sdma_paged_transfer(BringupContext &ctx, const PagingIovaLease &lease,
                             uint64_t vramMc, uint64_t boSize,
                             const TransferPlan &plan, bool vramToSys) {
    (void)boSize;
    if (!lease.rec || !lease.rec->dma.valid()) return kIOReturnBadArgument;
    IOReturn kr = ensure_gart_paging_arena(ctx);
    if (kr != kIOReturnSuccess) return kr;

    const bool allowWarm = !lease.transient && (lease.rec->boKey != 0ull);
    const uint64_t maxChunkBytes = static_cast<uint64_t>(kStageMaxPages - 1u) * kPage;

    if (plan.bulkLinear) {
        uint64_t off = 0ull;
        while (off < plan.totalBytes) {
            uint64_t chunk = plan.totalBytes - off;
            if (chunk > maxChunkBytes) chunk = maxChunkBytes;
            if (chunk > kSDMACopyLinearMaxBytes) chunk = kSDMACopyLinearMaxBytes;

            const uint64_t alignedOff = off & ~static_cast<uint64_t>(kPage - 1ull);
            const uint32_t pageOff    = static_cast<uint32_t>(off - alignedOff);
            const uint32_t nPages     = static_cast<uint32_t>(align_up_page(pageOff + chunk) >> kPageShift);

            garnet_dma::GartSlotAcquire acq {};
            kr = acquire_gart_slot_bounded(lease.rec->boKey, lease.rec->mdKey, alignedOff,
                                           nPages, allowWarm, &acq);
            if (kr != kIOReturnSuccess) return kr;

            uint32_t pgOff = 0u;
            kr = program_gart_slot_from_iova(ctx, acq, lease.rec->dma, off, chunk, &pgOff);
            if (kr != kIOReturnSuccess) {
                ScopedLock sl(gGartSlotLock);
                gGartSlots.release(acq.slotIndex, false);
                return kr;
            }

            const uint64_t sysMc = acq.slotMc + pgOff;
            const uint64_t src = vramToSys ? (vramMc + off) : sysMc;
            const uint64_t dst = vramToSys ? sysMc : (vramMc + off);
            const uint64_t t0 = n1c_now_ns();
            kr = n1c_sdma_copy_locked(ctx, src, dst, static_cast<uint32_t>(chunk), 2000000ull);
            const uint64_t t1 = n1c_now_ns();
            if (kr == kIOReturnSuccess && t1 >= t0) {
                dma_telemetry_note_sdma_copy_ns(t1 - t0);
            }
            {
                ScopedLock sl(gGartSlotLock);
                gGartSlots.release(acq.slotIndex, allowWarm && kr == kIOReturnSuccess && !n1c_hung());
            }
            if (kr != kIOReturnSuccess) return kr;
            off += chunk;
        }
        return kIOReturnSuccess;
    }

    const uint32_t rowsPerBatch = (plan.surfBpr > 0u && maxChunkBytes >= plan.surfBpr)
                                      ? static_cast<uint32_t>(maxChunkBytes / plan.surfBpr)
                                      : 1u;
    uint32_t row = 0u;
    while (row < plan.rows) {
        uint32_t batch = plan.rows - row;
        if (batch > rowsPerBatch) batch = rowsPerBatch;
        const uint64_t sysBase = static_cast<uint64_t>(row) * plan.surfBpr;
        const uint64_t sysSpan = static_cast<uint64_t>(batch) * plan.surfBpr;
        const uint64_t alignedOff = sysBase & ~static_cast<uint64_t>(kPage - 1ull);
        const uint32_t pageOff    = static_cast<uint32_t>(sysBase - alignedOff);
        const uint32_t nPages     = static_cast<uint32_t>(align_up_page(pageOff + sysSpan) >> kPageShift);

        garnet_dma::GartSlotAcquire acq {};
        kr = acquire_gart_slot_bounded(lease.rec->boKey, lease.rec->mdKey, alignedOff,
                                       nPages, allowWarm, &acq);
        if (kr != kIOReturnSuccess) return kr;

        SDMALinearCopyOp *slotOps = ensure_slot_batch_ops(acq.slotIndex);
        if (!slotOps) {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.release(acq.slotIndex, false);
            return kIOReturnNoMemory;
        }

        uint32_t pgOff = 0u;
        kr = program_gart_slot_from_iova(ctx, acq, lease.rec->dma, sysBase, sysSpan, &pgOff);
        if (kr != kIOReturnSuccess) {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.release(acq.slotIndex, false);
            return kr;
        }

        const uint64_t t0 = n1c_now_ns();
        uint32_t r = 0u;
        while (r < batch) {
            uint32_t chunk = batch - r;
            if (chunk > kStageBatchOpsCap) chunk = kStageBatchOpsCap;
            for (uint32_t i = 0u; i < chunk; ++i) {
                const uint32_t rowOff = r + i;
                const uint64_t vRow = vramMc + static_cast<uint64_t>(row + rowOff) * plan.vramPitch;
                const uint64_t sRow = acq.slotMc + pgOff + static_cast<uint64_t>(rowOff) * plan.surfBpr;
                slotOps[i] = SDMALinearCopyOp{
                    vramToSys ? vRow : sRow,
                    vramToSys ? sRow : vRow,
                    plan.rowBytes,
                };
            }
            kr = n1c_sdma_copy_batch_locked(ctx, slotOps, chunk, 2000000ull);
            if (kr != kIOReturnSuccess) break;
            r += chunk;
        }
        const uint64_t t1 = n1c_now_ns();
        if (kr == kIOReturnSuccess && t1 >= t0) {
            dma_telemetry_note_sdma_copy_ns(t1 - t0);
        }
        {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.release(acq.slotIndex, allowWarm && kr == kIOReturnSuccess && !n1c_hung());
        }
        if (kr != kIOReturnSuccess) return kr;
        row += batch;
    }
    return kIOReturnSuccess;
}

struct PagingSnap {
    GarnetSharedVramBo *bo          { nullptr };
    bool                bo_io_pinned { false };
    IOMemoryDescriptor *md          { nullptr };
    uint64_t            gpu_mc      { 0ull };
    uint64_t            size        { 0ull };
    uint32_t            vram_pitch  { 0u };
    uint32_t            surf_bpr    { 0u };
    uint32_t            width       { 0u };
    uint32_t            height      { 0u };
    uint32_t            plane_count { 0u };
    uint8_t             swizzle_mode{ kSwizzleLinear };
    uint8_t             bpe         { 4u };
    bool                dcc         { false };
    uint8_t             dcc_max_block{ kDccMaxBlock256B };
    bool                vis         { false };
    bool                gpu_dirty   { false };
    bool                vram_valid  { false };
    uint32_t            last_seed   { 0u };
    uint64_t            write_gen   { 0ull };
    uint64_t            prod_sess   { 0ull };
    uint32_t            prod_synch  { 0u };
    uint64_t            prod_val    { 0ull };
    uint64_t            prod_gfx    { 0ull };
    uint64_t            prod_kcq    { 0ull };

    PagingSnap() = default;
    PagingSnap(const PagingSnap &) = delete;
    PagingSnap &operator=(const PagingSnap &) = delete;

    // Must be called while holding gResRegLock: retains BO and pins active_io_cnt so
    // concurrent ioaccel_res_set_purgeable(Empty) refuses discard across unlocked I/O.
    void pin_bo_locked(GarnetSharedVramBo *target) {
        if (target) {
            retain_bo(target);
            ++target->active_io_cnt;
            bo = target;
            bo_io_pinned = true;
        }
    }

    // Must be called while holding gResRegLock when caller already owns a +1 ref on target.
    void pin_already_retained_bo_locked(GarnetSharedVramBo *target) {
        if (target) {
            ++target->active_io_cnt;
            bo = target;
            bo_io_pinned = true;
        }
    }

    // Must be called while holding gResRegLock.
    void unpin_bo_io_locked() {
        if (bo && bo_io_pinned) {
            if (bo->active_io_cnt > 0u) --bo->active_io_cnt;
            bo_io_pinned = false;
        }
    }

    // Must be called strictly OUTSIDE gResRegLock and BEFORE release_bo_internal(bo, ...).
    void unpin_bo_io_unlocked() {
        if (bo && bo_io_pinned && gResRegLock) {
            ScopedLock lk(gResRegLock);
            unpin_bo_io_locked();
        } else {
            bo_io_pinned = false;
        }
    }

    // Must be called while holding gResRegLock so concurrent GarnetResource::free
    // cannot release IOAccelSysMemory / IOMemoryDescriptor before unlocked paging.
    void retain_md_locked(void *mdPtr) {
        if (mdPtr) {
            md = static_cast<IOMemoryDescriptor *>(mdPtr);
            md->retain();
        }
    }

    // Must be called strictly OUTSIDE gResRegLock.
    void release_md() {
        if (md) {
            md->release();
            md = nullptr;
        }
    }

    ~PagingSnap() {
        unpin_bo_io_unlocked();
        release_md();
    }
};

constexpr uint64_t kScanoutProducerWaitNs = 16ull * 1000000ull; // 1 vblank (~16 ms) cap

IOReturn wait_producer_bounded(const PagingSnap &sn, uint64_t timeoutNs = kProducerWaitTimeoutNs) {
    if (n1c_hung()) return kIOReturnSuccess;
    const bool hasTimeline = (sn.prod_sess != 0ull && sn.prod_synch != 0u &&
                              sn.prod_val != 0ull && gTimelineMgr.isReady());
    int32_t tlRc = kIoSuccess;
    if (hasTimeline) {
        rdna4n_timeline_wait_in win {};
        rdna4n_timeline_wait_out wout {};
        win.handle = sn.prod_synch;
        win.target_value = sn.prod_val;
        win.timeout_ns = timeoutNs;
        const kern_return_t wkr = gTimelineMgr.waitSync(sn.prod_sess, win, &wout);
        tlRc = static_cast<int32_t>(wkr);
        if (wkr == kIOReturnSuccess || wkr == kIOReturnTimeout) {
            return wkr;
        }
    }
    const bool needGfx = (sn.prod_gfx > gfx_seq_read());
    const int32_t gfxRc = needGfx
        ? static_cast<int32_t>(wait_gfx_seq(sn.prod_gfx, timeoutNs, nullptr))
        : kIoSuccess;
    if (needGfx && gfxRc != kIoSuccess) {
        return static_cast<IOReturn>(producer_wait_result(false, hasTimeline, tlRc, true, gfxRc, false, kIoSuccess));
    }
    const bool needKcq = (sn.prod_kcq > kcq_seq_read());
    const int32_t kcqRc = needKcq
        ? static_cast<int32_t>(kcq_wait(sn.prod_kcq, timeoutNs, nullptr))
        : kIoSuccess;
    return static_cast<IOReturn>(
        producer_wait_result(false, hasTimeline, tlRc, needGfx, gfxRc, needKcq, kcqRc));
}

void wait_publish_dirty_quiesce_unlocked(GarnetSharedVramBo *bo) {
    if (!bo) return;
    // Bounded wait for an in-flight PUBLISH_WRITE dirtyLevel() seed bump to finish.
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (__atomic_load_n(&bo->publish_dirty_inflight, __ATOMIC_ACQUIRE) == 0u || n1c_hung()) {
            return;
        }
        IODelay(50u);
    }
    for (uint32_t i = 0u; i < 5u; ++i) {
        if (__atomic_load_n(&bo->publish_dirty_inflight, __ATOMIC_ACQUIRE) == 0u || n1c_hung()) {
            return;
        }
        IOSleep(1);
    }
}

// Validate a BO's published producer timeline fence strictly outside gResRegLock
// before exposing it to cross-process consumers (IMPORT / SYNC_SEED). Guarantees
// consumers never receive a dead, poisoned, or unsubmitted timeline value that
// could wedge Mesa's UINT64_MAX vk_queue_submit_thread_func.
void resolve_safe_producer_fence_unlocked(GarnetSharedVramBo *bo,
                                          uint64_t *outToken,
                                          uint64_t *outVal) {
    if (outToken) *outToken = 0ull;
    if (outVal)   *outVal   = 0ull;
    if (!bo || !gTimelineMgr.isReady()) return;

    uint64_t tok = 0ull;
    uint64_t val = 0ull;
    {
        ScopedLock lk(gResRegLock);
        tok = bo->producer_fence_token;
        val = bo->producer_fence_value;
    }
    if (tok == 0ull || val == 0ull) return;

    const uint32_t st = gTimelineMgr.inspectProducerFence(tok, val, kScanoutProducerWaitNs);
    if (st == GARNET_TL_PROD_DROP) {
        ScopedLock lk(gResRegLock);
        if (bo->producer_fence_token == tok && bo->producer_fence_value == val) {
            bo->producer_fence_token   = 0ull;
            bo->producer_fence_value   = 0ull;
            bo->producer_session_token = 0ull;
            bo->producer_syncobj_h     = 0u;
        }
        return;
    }
    if (outToken) *outToken = tok;
    if (outVal)   *outVal   = val;
}

bool tiled_scanout_enabled() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-tiled-scanout", &arg, sizeof(arg));
    return tiled_scanout_boot_enabled(present, arg);
}

bool dcc_scanout_enabled() {
    return tiled_scanout_enabled() && display_vm_dcc_scanout_enabled();
}

// Program the dedicated VMID 0 GART DCC window with VRAM-only PTE.DCC=1 entries
// so kernel SDMA7 COPY_TILED_SUB_WINDOW can decompress (READ_CM=2) or write
// uncompressed DCC (WRITE_CM=2) without touching SysMem with PTE.DCC=1.
// Caller MUST hold gDccGartLock (strictly outside gGartSlotLock and Ranks 0..4).
IOReturn map_vram_dcc_gart_window_locked(BringupContext &ctx, uint64_t vramMc,
                                         uint64_t sizeBytes, uint32_t *outMappedPages) {
    if (outMappedPages) *outMappedPages = 0u;
    if (!ctx.dev || !ctx.gmc.inited || gDccGartBaseMc == 0ull || gDccGartBytes == 0ull) {
        return kIOReturnNotReady;
    }
    const uint64_t alignedSize = align_up_page(sizeBytes);
    if (alignedSize == 0ull || alignedSize > gDccGartBytes ||
        (vramMc & (kTiled64kAlign - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    if (!garnetdispvm::vram_range_ok(vramMc, alignedSize, ctx.gmc.vram_start, ctx.gmc.real_vram_size)) {
        return kIOReturnBadArgument;
    }
    const uint32_t nPages = static_cast<uint32_t>(alignedSize >> kPageShift);
    const uint64_t firstPte = (gDccGartBaseMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) {
        return kIOReturnNoSpace;
    }
    constexpr uint64_t kVramDccRwPte =
        PTEFlags::VALID | PTEFlags::READABLE | PTEFlags::WRITEABLE |
        PTEFlags::IS_PTE | PTEFlags::DCC_GFX12;
    for (uint32_t i = 0u; i < nPages; ++i) {
        uint64_t walkerPa = 0ull;
        if (!garnetdispvm::vram_mc_to_walker_pa(
                vramMc + static_cast<uint64_t>(i) * kPage,
                ctx.gmc.vram_start, ctx.gmc.real_vram_size, ctx.gmc.vram_base_offset, &walkerPa)) {
            return kIOReturnBadArgument;
        }
        const uint64_t pte = (walkerPa & garnetdispvm::kPteAddrMask) | kVramDccRwPte;
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    const IOReturn fl = gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
    if (fl != kIOReturnSuccess) return fl;
    if (outMappedPages) *outMappedPages = nPages;
    return kIOReturnSuccess;
}

void unmap_vram_dcc_gart_window_locked(BringupContext &ctx, uint32_t mappedPages) {
    if (!ctx.dev || !ctx.gmc.inited || gDccGartBaseMc == 0ull || mappedPages == 0u) return;
    const uint64_t firstPte = (gDccGartBaseMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(mappedPages) * 8ull)) return;
    for (uint32_t i = 0u; i < mappedPages; ++i) {
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, 0ull);
    }
    if (n1c_hung()) return;
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (gfxGuard.ok()) {
        ScopedLock tlb(gTlbLock);
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
        (void)gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
    }
}

// Lazily allocate a dedicated 4 KiB zeroed SysMem page and map all 256 pages of
// gDccZeroLinearMc (1 MiB) strictly read-only to it for SDMA7 WRITE_CM=2 DCC zeroing.
// Caller MUST hold gDccGartLock (strictly outside gGartSlotLock and Ranks 0..4).
IOReturn ensure_dcc_zero_source_locked(BringupContext &ctx) {
    if (!ctx.dev || !ctx.gmc.inited || gDccZeroLinearMc == 0ull) return kIOReturnNotReady;
    if (gDccZeroPteValid && gDccZeroPage.bus != 0ull) return kIOReturnSuccess;
    if (gDccZeroPage.bus == 0ull) {
        SysMem page {};
        const IOReturn akr = sysmem_alloc(page, kPage, kPage);
        if (akr != kIOReturnSuccess || !page.cpu || page.bus == 0ull) {
            sysmem_free(page);
            return (akr != kIOReturnSuccess) ? akr : kIOReturnNoMemory;
        }
        bzero(page.cpu, kPage);
        sysmem_wmb();
        gDccZeroPage = page;
    }
    constexpr uint32_t kZeroPages = static_cast<uint32_t>(kDccZeroLinearBytes >> kPageShift);
    const uint64_t firstPte = (gDccZeroLinearMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(kZeroPages) * 8ull)) {
        return kIOReturnNoSpace;
    }
    constexpr uint64_t kRoZeroFlags =
        PTEFlags::VALID | PTEFlags::SYSTEM | PTEFlags::SNOOPED |
        PTEFlags::READABLE | PTEFlags::IS_PTE | PTEFlags::MTYPE_GFX12_UC;
    const uint64_t roZeroPte = (gDccZeroPage.bus & ~0xFFFULL) | kRoZeroFlags;
    for (uint32_t i = 0u; i < kZeroPages; ++i) {
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, roZeroPte);
    }
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    const IOReturn fl = gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
    if (fl != kIOReturnSuccess) return fl;
    gDccZeroPteValid = true;
    return kIOReturnSuccess;
}

void clear_dcc_zero_source_locked(BringupContext &ctx, bool freePage) {
    bool tlbOk = !gDccZeroPteValid;
    if (ctx.dev && ctx.gmc.inited && gDccZeroLinearMc != 0ull && gDccZeroPteValid) {
        constexpr uint32_t kZeroPages = static_cast<uint32_t>(kDccZeroLinearBytes >> kPageShift);
        const uint64_t firstPte = (gDccZeroLinearMc - ctx.gmc.gart_start) >> kPageShift;
        const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
        if (bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(kZeroPages) * 8ull)) {
            for (uint32_t i = 0u; i < kZeroPages; ++i) {
                WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, 0ull);
            }
            if (!n1c_hung()) {
                ScopedGfxOffGuard gfxGuard(*ctx.dev);
                if (gfxGuard.ok()) {
                    ScopedLock tlb(gTlbLock);
                    storeFence();
                    (void)gmc_hdp_flush(*ctx.dev);
                    tlbOk = (gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u) ==
                             kIOReturnSuccess);
                }
            }
        }
    }
    gDccZeroPteValid = false;
    if (freePage && tlbOk && !n1c_hung() && gDccZeroPage.bus != 0ull) {
        sysmem_free(gDccZeroPage);
        gDccZeroPage = SysMem {};
    }
}

// Coherently zero a 64 KiB-aligned GFX12 Inline DCC VRAM BO via SDMA7
// COPY_TILED_SUB_WINDOW (WRITE_CM=2, format-agnostic uncompressed DCC metadata)
// over the dedicated PTE.DCC=1 VMID 0 GART window. Never uses CP_DMA (which
// ignores PTE.D on GFX12) or PTE.DCC=0 linear SDMA fills.
IOReturn bo_zero_sdma7_dcc_unlocked(uint64_t gpuMc, uint64_t sizeBytes, uint8_t dccMaxBlock) {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.inited || !gCtx->sdma.instance[0].inited ||
        !gCtx->sdma.instance[0].enabled || gCtx->sdma.instance[0].dma_unconfirmed) {
        return kIOReturnNotReady;
    }
    if (n1c_hung()) return kIOReturnAborted;
    if (dccMaxBlock != kDccMaxBlock128B && dccMaxBlock != kDccMaxBlock256B) {
        return kIOReturnBadArgument;
    }
    ensure_locks();
    IOReturn kr = ensure_gart_paging_arena(*gCtx);
    if (kr != kIOReturnSuccess) return kr;
    if (!gDccGartLock || gDccGartBaseMc == 0ull || gDccZeroLinearMc == 0ull) {
        return kIOReturnNotReady;
    }

    DccZeroPlan plan {};
    if (!plan_sdma7_dcc_zero(sizeBytes, gDccGartBytes, &plan)) {
        return kIOReturnBadArgument;
    }

    IOLockLock(gDccGartLock);
    kr = ensure_dcc_zero_source_locked(*gCtx);
    if (kr != kIOReturnSuccess) {
        IOLockUnlock(gDccGartLock);
        return kr;
    }
    uint32_t mappedPages = 0u;
    kr = map_vram_dcc_gart_window_locked(*gCtx, gpuMc, sizeBytes, &mappedPages);
    if (kr != kIOReturnSuccess) {
        IOLockUnlock(gDccGartLock);
        return kr;
    }

    IOReturn rc = kIOReturnSuccess;
    if (plan.bulkWidthPx != 0u && plan.bulkHeightPx != 0u) {
        for (uint32_t y = 0u; y < plan.bulkHeightPx; y += plan.bulkStripHeightPx) {
            SDMATiledSubWindowOp op {};
            op.tiled_mc                 = gDccGartBaseMc;
            op.linear_mc                = gDccZeroLinearMc;
            op.tiled_x                  = 0u;
            op.tiled_y                  = y;
            op.tiled_width              = plan.bulkWidthPx;
            op.tiled_height             = plan.bulkHeightPx;
            op.linear_x                 = 0u;
            op.linear_y                 = 0u;
            op.linear_pitch_px          = plan.bulkWidthPx;
            op.linear_slice_pitch_px    = plan.bulkWidthPx * plan.bulkStripHeightPx;
            op.copy_width               = plan.bulkWidthPx;
            op.copy_height              = plan.bulkStripHeightPx;
            op.bpe                      = 4u;
            op.swizzle_mode             = kSDMA7Sw64k2d;
            op.detile                   = false;
            op.dcc                      = true;
            op.dcc_max_compressed_block = dccMaxBlock;
            op.dcc_data_format          = kSDMA7ColorFmtInvalid; // WRITE_CM=2: uncompressed DCC metadata
            rc = n1c_sdma_copy_tiled_locked(*gCtx, op, 2000000ull);
            if (rc != kIOReturnSuccess) break;
        }
    }
    if (rc == kIOReturnSuccess && plan.tailWidthPx != 0u && plan.tailHeightPx != 0u) {
        SDMATiledSubWindowOp op {};
        op.tiled_mc                 = gDccGartBaseMc + plan.tailByteOffset;
        op.linear_mc                = gDccZeroLinearMc;
        op.tiled_x                  = 0u;
        op.tiled_y                  = 0u;
        op.tiled_width              = plan.tailWidthPx;
        op.tiled_height             = plan.tailHeightPx;
        op.linear_x                 = 0u;
        op.linear_y                 = 0u;
        op.linear_pitch_px          = plan.tailWidthPx;
        op.linear_slice_pitch_px    = plan.tailWidthPx * plan.tailHeightPx;
        op.copy_width               = plan.tailWidthPx;
        op.copy_height              = plan.tailHeightPx;
        op.bpe                      = 4u;
        op.swizzle_mode             = kSDMA7Sw64k2d;
        op.detile                   = false;
        op.dcc                      = true;
        op.dcc_max_compressed_block = dccMaxBlock;
        op.dcc_data_format          = kSDMA7ColorFmtInvalid; // WRITE_CM=2: uncompressed DCC metadata
        rc = n1c_sdma_copy_tiled_locked(*gCtx, op, 2000000ull);
    }

    if (mappedPages != 0u) {
        unmap_vram_dcc_gart_window_locked(*gCtx, mappedPages);
    }
    IOLockUnlock(gDccGartLock);
    return rc;
}

IOReturn sdma_paged_tiled_transfer(BringupContext &ctx, const PagingIovaLease &lease,
                                   const PagingSnap &sn, bool vramToSys) {
    if (!lease.rec || !lease.rec->dma.valid() || !sn.md) return kIOReturnNotReady;
    if (sn.swizzle_mode != kSwizzle64k2d || (sn.bpe != 4u && sn.bpe != 8u)) {
        return kIOReturnBadArgument;
    }
    if (sn.width < kTiledMinDimPx || sn.height < kTiledMinDimPx ||
        sn.width > kMaxSurfaceDim || sn.height > kMaxSurfaceDim ||
        sn.surf_bpr == 0u || (sn.surf_bpr % sn.bpe) != 0u ||
        (sn.gpu_mc & (kTiled64kAlign - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    const uint32_t linearPitchPx = sn.surf_bpr / sn.bpe;
    if (linearPitchPx < sn.width || linearPitchPx > 65536u) {
        return kIOReturnBadArgument;
    }
    const uint64_t mdLen = static_cast<uint64_t>(sn.md->getLength());
    const uint64_t totalSysBytes = static_cast<uint64_t>(sn.surf_bpr) * static_cast<uint64_t>(sn.height);
    if (mdLen < totalSysBytes) {
        return kIOReturnBadArgument;
    }

    IOReturn kr = ensure_gart_paging_arena(ctx);
    if (kr != kIOReturnSuccess) return kr;

    const bool useDcc = sn.dcc;
    uint64_t tiledAddrMc = sn.gpu_mc;
    uint32_t dccMappedPages = 0u;
    bool dccLockHeld = false;
    if (useDcc) {
        if (!gDccGartLock || gDccGartBaseMc == 0ull) return kIOReturnNotReady;
        IOLockLock(gDccGartLock);
        dccLockHeld = true;
        kr = map_vram_dcc_gart_window_locked(ctx, sn.gpu_mc, sn.size, &dccMappedPages);
        if (kr != kIOReturnSuccess) {
            IOLockUnlock(gDccGartLock);
            return kr;
        }
        tiledAddrMc = gDccGartBaseMc;
    }

    auto cleanupDcc = [&]() {
        if (dccLockHeld) {
            if (dccMappedPages != 0u) {
                unmap_vram_dcc_gart_window_locked(ctx, dccMappedPages);
                dccMappedPages = 0u;
            }
            IOLockUnlock(gDccGartLock);
            dccLockHeld = false;
        }
    };

    const bool allowWarm = !lease.transient && (lease.rec->boKey != 0ull);
    const uint64_t maxChunkBytes = static_cast<uint64_t>(kStageMaxPages - 1u) * kPage;
    if (maxChunkBytes < sn.surf_bpr) { cleanupDcc(); return kIOReturnNoMemory; }
    const uint32_t rowsPerBatch = static_cast<uint32_t>(maxChunkBytes / sn.surf_bpr);
    if (rowsPerBatch == 0u) { cleanupDcc(); return kIOReturnNoMemory; }

    uint32_t row = 0u;
    while (row < sn.height) {
        uint32_t batch = sn.height - row;
        if (batch > rowsPerBatch) batch = rowsPerBatch;
        const uint64_t sysBase = static_cast<uint64_t>(row) * sn.surf_bpr;
        const uint64_t sysSpan = static_cast<uint64_t>(batch) * sn.surf_bpr;
        const uint64_t alignedOff = sysBase & ~static_cast<uint64_t>(kPage - 1ull);
        const uint32_t pageOff    = static_cast<uint32_t>(sysBase - alignedOff);
        const uint32_t nPages     = static_cast<uint32_t>(align_up_page(pageOff + sysSpan) >> kPageShift);

        garnet_dma::GartSlotAcquire acq {};
        kr = acquire_gart_slot_bounded(lease.rec->boKey, lease.rec->mdKey, alignedOff,
                                       nPages, allowWarm, &acq);
        if (kr != kIOReturnSuccess) { cleanupDcc(); return kr; }

        uint32_t pgOff = 0u;
        kr = program_gart_slot_from_iova(ctx, acq, lease.rec->dma, sysBase, sysSpan, &pgOff);
        if (kr != kIOReturnSuccess) {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.release(acq.slotIndex, false);
            cleanupDcc();
            return kr;
        }

        SDMATiledSubWindowOp op {};
        op.tiled_mc                 = tiledAddrMc;
        op.linear_mc                = acq.slotMc + pgOff;
        op.tiled_x                  = 0u;
        op.tiled_y                  = row;
        op.tiled_width              = sn.width;
        op.tiled_height             = sn.height;
        op.linear_x                 = 0u;
        op.linear_y                 = 0u;
        op.linear_pitch_px          = linearPitchPx;
        op.linear_slice_pitch_px    = linearPitchPx * batch;
        op.copy_width               = sn.width;
        op.copy_height              = batch;
        op.bpe                      = sn.bpe;
        op.swizzle_mode             = kSDMA7Sw64k2d;
        op.detile                   = vramToSys;
        op.dcc                      = useDcc;
        op.dcc_max_compressed_block = sn.dcc_max_block;
        op.dcc_data_format          = kSDMA7ColorFmtInvalid; // Format-agnostic uncompressed DCC metadata (WRITE_CM=2) on pageon; READ_CM=2 decompress on pageoff.

        const uint64_t t0 = n1c_now_ns();
        kr = n1c_sdma_copy_tiled_locked(ctx, op, 2000000ull);
        const uint64_t t1 = n1c_now_ns();
        if (kr == kIOReturnSuccess && t1 >= t0) {
            dma_telemetry_note_sdma_copy_ns(t1 - t0);
        }
        {
            ScopedLock sl(gGartSlotLock);
            gGartSlots.release(acq.slotIndex, allowWarm && kr == kIOReturnSuccess && !n1c_hung());
        }
        if (kr != kIOReturnSuccess) { cleanupDcc(); return kr; }
        row += batch;
    }
    cleanupDcc();
    return kIOReturnSuccess;
}

IOReturn execute_paging_unlocked(const PagingSnap &sn, bool vramToSys, bool *outDidTransfer) {
    if (outDidTransfer) *outDidTransfer = false;
    if (!gCtx || !gCtx->dev || !sn.bo || !sn.md || sn.size == 0ull) {
        return kIOReturnNotReady;
    }
    ensure_locks();

    const bool sdmaReady = gCtx->sdma.instance[0].inited &&
                           gCtx->sdma.instance[0].enabled &&
                           !gCtx->sdma.instance[0].dma_unconfirmed;
    const bool hung = n1c_hung();

    const PagingAction act = vramToSys
        ? decide_pageoff(sn.gpu_dirty, sdmaReady, hung, sn.vis)
        : decide_pageon(sn.last_seed + 1u, sn.last_seed, false, sdmaReady, hung, sn.vis);
    if (act == PagingAction::kSkipNoOp) return kIOReturnSuccess;
    if (act == PagingAction::kFailClosed) return kIOReturnAborted;

    const uint64_t boKey = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sn.bo));
    const uint64_t mdLen = static_cast<uint64_t>(sn.md->getLength());
    const bool logUnplugPg = vramToSys && sn.size >= (4ull * 1024ull * 1024ull) &&
                             garnet_unplug_diag_enabled();
    auto emitUnplugPg = [&](const char *phase, IOReturn rcVal) {
        if (!logUnplugPg || !gCtx || !gCtx->dev || !gCtx->dev->rmmio) return;
        const DeviceContext &dev = *gCtx->dev;
        const uint32_t alive = RREG32(dev, 0x0de3u);
        const uint32_t dram = dev.ip.isResolved(IPBlock::DMU, 2)
                                  ? RREG32(dev, dev.ip.getBase(IPBlock::DMU, 2) + 0x04fcu)
                                  : 0u;
        IORES_LOG("unplug-diag: iores-pg[%s] dir=1 kb=%llu swiz=%u rc=%#x dfAllow=%u dram=%#010x 0de3=%#010x",
                  phase, static_cast<unsigned long long>(sn.size >> 10),
                  static_cast<unsigned>(sn.swizzle_mode), rcVal,
                  smu_df_cstate_allowed_now() ? 1u : 0u, dram, alive);
    };

    if (sn.swizzle_mode == kSwizzle64k2d) {
        // 2D-tiled surfaces require SDMA7 COPY_TILED_SUB_WINDOW hardware detile/tile;
        // never fall back to raw linear BAR0 memcpy.
        if (act != PagingAction::kSdmaTransfer) {
            if (vramToSys) dma_telemetry_note_readback(false, false);
            return kIOReturnNotReady;
        }
        emitUnplugPg("pre", kIOReturnSuccess);
        PagingIovaLease lease {};
        IOReturn xferRc = acquire_paging_iova(boKey, sn.md, mdLen, &lease);
        if (xferRc == kIOReturnSuccess) {
            xferRc = sdma_paged_tiled_transfer(*gCtx, lease, sn, vramToSys);
            release_paging_iova(lease, n1c_hung());
        }
        emitUnplugPg("post", xferRc);
        if (vramToSys) dma_telemetry_note_readback(xferRc == kIOReturnSuccess, false);
        if (xferRc == kIOReturnSuccess && outDidTransfer) {
            *outDidTransfer = true;
        }
        return xferRc;
    }

    const TransferPlan plan = plan_paging_transfer(
        sn.vram_pitch, sn.surf_bpr, sn.height, sn.size, mdLen, sn.plane_count);
    if (!plan.ok) return kIOReturnBadArgument;

    // Fast path: persistent bounded-LRU IOVA + concurrent multi-slot VMID 0 GART + SDMA0
    // (zero staging bounce buffer, zero CPU copy, strictly outside Ranks 0..4).
    if (act == PagingAction::kSdmaTransfer) {
        emitUnplugPg("pre", kIOReturnSuccess);
        PagingIovaLease lease {};
        IOReturn rc = acquire_paging_iova(boKey, sn.md, mdLen, &lease);
        if (rc == kIOReturnSuccess) {
            rc = sdma_paged_transfer(*gCtx, lease, sn.gpu_mc, sn.size, plan, vramToSys);
            release_paging_iova(lease, n1c_hung());
        }
        emitUnplugPg("post", rc);
        if (rc == kIOReturnSuccess) {
            if (vramToSys) dma_telemetry_note_readback(true, false);
            if (outDidTransfer) *outDidTransfer = true;
            return kIOReturnSuccess;
        }
        if (!sn.vis) {
            if (vramToSys) dma_telemetry_note_readback(false, false);
            return rc;
        }
    }

    // Emergency BAR0 fallback guardrail (CPU bounce, preserved permanently).
    const IOReturn xferRc = with_paging_descriptor(*sn.md, vramToSys, kIODirectionOut, kIODirectionIn, [&]() -> IOReturn {
        return bar0_fallback_transfer(*gCtx, sn.md, sn.gpu_mc, sn.size, plan, vramToSys);
    });
    if (vramToSys) dma_telemetry_note_readback(xferRc == kIOReturnSuccess, true);
    if (xferRc == kIOReturnSuccess && outDidTransfer) {
        *outDidTransfer = true;
    }
    return xferRc;
}

// Helper: extract (sysmem, md, vidmem, surf) from a live GarnetResource using discovered offsets.
// Safely checks both primary _sys_mem and secondary _resident_mem/_prepared_mem slots via
// safe_is_meta so paged-off resources (_sys_mem==nullptr, _resident_mem==IOAccelSysMemory*)
// and VRAM-resident resources (_sys_mem==IOAccelSysMemory*, _resident_mem==IOAccelVidMemory*)
// both resolve cleanly.
void extract_res_ptrs_locked(void *resSelf, void **outSm, void **outMd, void **outVm, void **outSurf) {
    if (outSm) *outSm = nullptr;
    if (outMd) *outMd = nullptr;
    if (outVm) *outVm = nullptr;
    if (outSurf) *outSurf = nullptr;
    if (!kptr_aligned_ptr(resSelf) || gProber.is_failed()) return;

    KernelMetaReader rd {};
    const uint64_t resAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));

    uint64_t smAddr = 0ull;
    uint64_t cand = 0ull;
    if (gProber.off.has_res_sysmem &&
        rd.rd64(resAddr + gProber.off.off_res_sysmem, &cand) &&
        rd.is_sysmem(cand)) {
        smAddr = cand;
    } else if (gProber.off.has_res_sysmem_alt &&
               rd.rd64(resAddr + gProber.off.off_res_sysmem_alt, &cand) &&
               rd.is_sysmem(cand)) {
        smAddr = cand;
    } else if (gProber.off.has_res_sysmem_alt2 &&
               rd.rd64(resAddr + gProber.off.off_res_sysmem_alt2, &cand) &&
               rd.is_sysmem(cand)) {
        smAddr = cand;
    } else if (gProber.off.has_res_vidmem &&
               rd.rd64(resAddr + gProber.off.off_res_vidmem, &cand) &&
               rd.is_sysmem(cand)) {
        smAddr = cand;
    } else if (gProber.off.has_res_vidmem_alt &&
               rd.rd64(resAddr + gProber.off.off_res_vidmem_alt, &cand) &&
               rd.is_sysmem(cand)) {
        smAddr = cand;
    }
    if (smAddr != 0ull) {
        if (outSm) *outSm = reinterpret_cast<void *>(static_cast<uintptr_t>(smAddr));
        uint64_t mdAddr = 0ull;
        if (gProber.off.has_sm_md &&
            rd.rd64(smAddr + gProber.off.off_sm_md, &mdAddr) &&
            rd.is_md(mdAddr)) {
            if (outMd) *outMd = reinterpret_cast<void *>(static_cast<uintptr_t>(mdAddr));
        }
    }

    uint64_t vmAddr = 0ull;
    if (gProber.off.has_res_vidmem &&
        rd.rd64(resAddr + gProber.off.off_res_vidmem, &vmAddr) &&
        rd.is_vidmem(vmAddr)) {
        if (outVm) *outVm = reinterpret_cast<void *>(static_cast<uintptr_t>(vmAddr));
    } else if (gProber.off.has_res_vidmem_alt &&
               rd.rd64(resAddr + gProber.off.off_res_vidmem_alt, &vmAddr) &&
               rd.is_vidmem(vmAddr)) {
        if (outVm) *outVm = reinterpret_cast<void *>(static_cast<uintptr_t>(vmAddr));
    }

    uint64_t dcAddr = 0ull, surfAddr = 0ull;
    if (gProber.off.has_res_dc &&
        rd.rd64(resAddr + gProber.off.off_res_dc, &dcAddr) &&
        rd.is_kptr(dcAddr) &&
        rd.rd64(dcAddr + gProber.off.off_dc_surf, &surfAddr) &&
        rd.is_iosurface(surfAddr)) {
        if (outSurf) *outSurf = reinterpret_cast<void *>(static_cast<uintptr_t>(surfAddr));
    }
}

// Collects purged BOs replaced under gResRegLock and drops their table references at scope exit.
// Declare it outside every lock scope.
struct ReplacedBoRelease {
    ReplacedBoRefs<GarnetSharedVramBo> set {};
    ~ReplacedBoRelease() {
        for (uint32_t i = 0u; i < ReplacedBoRefs<GarnetSharedVramBo>::kCap; ++i) {
            for (uint32_t n = 0u; n < set.refs[i]; ++n) release_bo_internal(set.bo[i], n1c_hung());
        }
    }
};

// Find vmSelf's entry, first dropping one whose BO was purged. Caller holds gResRegLock.
GarnetVmEntry *find_backed_vm_locked(void *vmSelf, ReplacedBoRelease &replaced) {
    GarnetVmEntry *ve = find_vm_locked(vmSelf);
    if (ve && ve->bo && !shared_bo_backed(ve->bo)) {
        replaced.set.add(ve->bo);
        *ve = GarnetVmEntry {};
        ve = nullptr;
    }
    return ve;
}

void bind_backing_locked(GarnetResEntry &e, GarnetSharedVramBo *bo, ReplacedBoRelease &replaced) {
    bind_backing_bo(gResTable, gResEnd.value, e, bo, replaced.set,
                    [](GarnetSharedVramBo *b) { retain_bo(b); });
}

// Allocate (or race-dedup) a refcounted GarnetSharedVramBo for vmSelf and bind it to
// gVmTable[vmSelf] plus storageRes/clientRes in gResTable. Called strictly OUTSIDE
// gResRegLock and Session::lock (e.g. from handle_vidmem_alloc or handle_import).
// If outCallerBo is non-null, returns a +1 retained reference for the caller.
// Returns kIOReturnSuccess on allocation/alias, kIOReturnNoResources if gVmTable is full,
// or another error on VRAM OOM / SDMA zero failure.
IOReturn ensure_vram_bo_unlocked(void *vmSelf, void *storageRes, void *clientRes,
                                 uint64_t allocBytes, GarnetSharedVramBo **outCallerBo,
                                 uint64_t alignBytes = kVramPageSize,
                                 uint8_t swizzleMode = kSwizzleLinear,
                                 uint8_t bpe = 4u,
                                 bool dcc = false,
                                 uint8_t dccMaxBlock = kDccMaxBlock256B,
                                 uint32_t width = 0u,
                                 uint32_t height = 0u,
                                 uint32_t vramPitch = 0u,
                                 const ResIdentity *stillLive = nullptr) {
    if (outCallerBo) *outCallerBo = nullptr;
    if (!vmSelf || !gCtx || !gCtx->dev || !gCtx->gmc.inited || !gResRegLock) {
        return kIOReturnNotReady;
    }
    const uint64_t requestedBytes = allocBytes;
    if (alignBytes < kVramPageSize || (alignBytes & (alignBytes - 1ull)) != 0ull) {
        alignBytes = kVramPageSize;
    }
    if (alignBytes >= kDcc256kAlign) {
        allocBytes = align_up_256k(allocBytes);
    } else if (alignBytes >= kTiled64kAlign) {
        allocBytes = align_up_64k(allocBytes);
    } else {
        allocBytes = align_up_page(allocBytes);
    }
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        uint64_t seq = 0ull;
        if (should_log_vram_bo_failure(&seq)) {
            IORES_LOG("vram BO failure [#%llu]: stage=size vm=%#llx res=%#llx client=%#llx requested=%llu aligned=%llu max=%llu",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(storageRes)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(clientRes)),
                      static_cast<unsigned long long>(requestedBytes),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned long long>(kMaxIoAccelBoBytes));
        }
        return kIOReturnBadArgument;
    }

    const uint64_t callerUid = current_proc_uid();
    const int32_t callerPid = proc_selfpid();
    // Caller holds gResRegLock.
    const auto resourceGone = [&]() -> bool {
        if (!stillLive) return false;
        const GarnetResEntry *re = find_res_locked(stillLive->res);
        return !res_identity_matches(*stillLive, re != nullptr, re ? re->seq : 0ull,
                                     re ? re->vm_self : nullptr);
    };

    ReplacedBoRelease replaced {};

    // Fast path: check if another thread / earlier allocPhysical already created a BO for vmSelf.
    {
        ScopedLock lk(gResRegLock);
        if (resourceGone()) return kIOReturnNotFound;
        if (GarnetVmEntry *ve = find_backed_vm_locked(vmSelf, replaced)) {
            if (ve->bo != nullptr) {
                GarnetSharedVramBo *existing = ve->bo;
                if (!same_proc_uid(existing->owner_uid, callerUid)) {
                    existing->was_shared = true;
                }
                if (storageRes) {
                    if (GarnetResEntry *se = alloc_or_find_res_locked(storageRes)) {
                        bind_backing_locked(*se, existing, replaced);
                        if (!se->vm_self) se->vm_self = vmSelf;
                        if (se->surf_ptr) {
                            const uint32_t di = gPrimarySurfaces.display_index(
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(se->surf_ptr)));
                            if (di != PrimarySurfaceSet::kUnknownDisp) {
                                existing->display_index = di;
                                existing->primary_plane = (di == 0u);
                            }
                        }
                    }
                }
                if (clientRes && clientRes != storageRes) {
                    if (GarnetResEntry *ce = find_res_locked(clientRes)) {
                        bind_backing_locked(*ce, existing, replaced);
                        if (ce->surf_ptr) {
                            const uint32_t di = gPrimarySurfaces.display_index(
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ce->surf_ptr)));
                            if (di != PrimarySurfaceSet::kUnknownDisp) {
                                existing->display_index = di;
                                existing->primary_plane = (di == 0u);
                            }
                        }
                    }
                }
                if (outCallerBo) {
                    retain_bo(existing);
                    *outCallerBo = existing;
                }
                return kIOReturnSuccess;
            }
        }
    }

    const bool fullBar = rdna4rebar::is_full_bar_aperture(
        gCtx->dev->bar0Size, gCtx->dev->vramLimit);
    const bool isScanout = false; // DisplayPipe zero-copy scanout BOs use the dedicated scanout allocator.
    const bool effDcc = (swizzleMode == kSwizzle64k2d) && dcc;
    const uint64_t slabBytes = ioaccel_slab_alloc_bytes(allocBytes);

    VRAMAllocation vramAlloc {};
    bool allocatedVis = false;
    bool needsZero = true;
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        uint64_t waitGfx = 0ull, waitKcq = 0ull;
        {
            ScopedLock vp(gVramPoolLock);
            const uint64_t gfxR = gfx_seq_read();
            const uint64_t kcqR = kcq_seq_read();
            deferred_frees_drain_locked(gfxR, kcqR);
            drain_zero_quarantine_locked();
            if (n1c_hung()) {
                gRecyclePool.discard_on_hang();
                gZeroQuarantine.discard_on_hang();
                return kIOReturnAborted;
            }

            const uint64_t visFree = gCtx->gmc.vram_alloc.is_inited()
                                         ? gCtx->gmc.vram_alloc.bytes_free() : 0ull;
            const uint64_t hiFree  = gCtx->gmc.vram_alloc_hi.is_inited()
                                         ? gCtx->gmc.vram_alloc_hi.bytes_free() : 0ull;
            const uint64_t consoleMc   = gCtx->gmc.vram_start;
            const uint64_t consoleSize = (gCtx->dev->vramBase <= 0xFFFFFFFFFFFFFFFFull - rdna4rebar::kVisAllocOffset)
                                             ? (gCtx->dev->vramBase + rdna4rebar::kVisAllocOffset)
                                             : rdna4rebar::kVisAllocOffset;
            const uint64_t visSpan     = (gCtx->gmc.visible_vram_size != 0ull)
                                             ? gCtx->gmc.visible_vram_size
                                             : gCtx->dev->vramLimit;

            auto tryRecyclePool = [&](VramPoolChoice pool) -> bool {
                if (pool == VramPoolChoice::kNone) return false;
                const bool wantVis = (pool == VramPoolChoice::kVisible);
                PurePooledVram hit {};
                if (!gRecyclePool.acquire_same_owner(callerUid, callerPid, wantVis,
                                                     allocBytes, gfxR, kcqR, &hit)) {
                    return false;
                }
                if ((hit.gpuVa & (alignBytes - 1ull)) != 0ull) {
                    free_retired_pooled_locked(hit);
                    return false;
                }
                if (wantVis && !visible_vram_range_ok(hit.gpuVa, hit.size,
                                                      gCtx->gmc.vram_start, visSpan,
                                                      consoleMc, consoleSize)) {
                    free_retired_pooled_locked(hit);
                    return false;
                }
                vramAlloc = to_vram_alloc(hit);
                allocatedVis = wantVis;
                needsZero = pooled_vram_needs_zero(hit, allocBytes, swizzleMode, bpe, effDcc,
                                                   width, height, vramPitch);
                return true;
            };

            auto tryAllocPool = [&](VramPoolChoice pool, uint64_t reqBytes) -> bool {
                if (reqBytes == 0ull) return false;
                if (pool == VramPoolChoice::kVisible && gCtx->gmc.vram_alloc.is_inited()) {
                    if (!gCtx->gmc.vram_alloc.alloc(reqBytes, alignBytes, &vramAlloc)) {
                        return false;
                    }
                    const bool rangeOk = isScanout
                        ? visible_console_hi_ok(vramAlloc.gpu_va, vramAlloc.size,
                                                consoleMc, consoleSize,
                                                static_cast<uint32_t>(consoleMc >> 32))
                        : visible_vram_range_ok(vramAlloc.gpu_va, vramAlloc.size,
                                                gCtx->gmc.vram_start, visSpan,
                                                consoleMc, consoleSize);
                    if (!rangeOk) {
                        gCtx->gmc.vram_alloc.free(vramAlloc);
                        vramAlloc = VRAMAllocation {};
                        return false;
                    }
                    allocatedVis = true;
                    return true;
                }
                if (pool == VramPoolChoice::kHigh && gCtx->gmc.vram_alloc_hi.is_inited()) {
                    if (!gCtx->gmc.vram_alloc_hi.alloc(reqBytes, alignBytes, &vramAlloc)) {
                        return false;
                    }
                    allocatedVis = false;
                    return true;
                }
                return false;
            };

            const VramPoolChoice choice = choose_vram_pool(fullBar, isScanout, visFree, hiFree, allocBytes);
            const VramPoolChoice alt = fallback_vram_pool(choice, fullBar, isScanout, visFree, hiFree, allocBytes);

            // 1. Same-task retired VRAM recycle pool fast path (zero allocation + zero BAR0 memset).
            bool ok = tryRecyclePool(choice);
            if (!ok && alt != VramPoolChoice::kNone) {
                ok = tryRecyclePool(alt);
            }

            // 2. Cold allocation: try slab-rounded size first (absorbs upward drag churn),
            //    then flush recycle pool under pressure and retry exact allocBytes.
            if (!ok) {
                const uint64_t trySize = (slabBytes > allocBytes) ? slabBytes : allocBytes;
                ok = tryAllocPool(choice, trySize) || tryAllocPool(alt, trySize);
                if (!ok && trySize != allocBytes) {
                    ok = tryAllocPool(choice, allocBytes) || tryAllocPool(alt, allocBytes);
                }
                if (!ok) {
                    flush_recycle_pool_pressure_locked(&waitGfx, &waitKcq);
                    const uint64_t visFree2 = gCtx->gmc.vram_alloc.is_inited()
                                                  ? gCtx->gmc.vram_alloc.bytes_free() : 0ull;
                    const uint64_t hiFree2  = gCtx->gmc.vram_alloc_hi.is_inited()
                                                  ? gCtx->gmc.vram_alloc_hi.bytes_free() : 0ull;
                    const VramPoolChoice c2 = choose_vram_pool(fullBar, isScanout, visFree2, hiFree2, allocBytes);
                    const VramPoolChoice a2 = fallback_vram_pool(c2, fullBar, isScanout, visFree2, hiFree2, allocBytes);
                    ok = tryAllocPool(c2, allocBytes) || tryAllocPool(a2, allocBytes);
                }
            }
            if (ok) telemetry_v2_sync_vram(gCtx);
        }
        if (vramAlloc.size != 0ull) break;
        if (attempt == 0u && (waitGfx != 0ull || waitKcq != 0ull)) {
            if (waitGfx > gfx_seq_read()) (void)wait_gfx_seq(waitGfx, kWaitCapNs, nullptr);
            if (waitKcq > kcq_seq_read()) (void)kcq_wait(waitKcq, kWaitCapNs, nullptr);
        } else {
            break;
        }
    }

    if (vramAlloc.size == 0ull) {
        uint64_t seq = 0ull;
        if (should_log_vram_bo_failure(&seq)) {
            uint64_t visFree = 0ull, hiFree = 0ull;
            if (gVramPoolLock) {
                ScopedLock vp(gVramPoolLock);
                visFree = gCtx->gmc.vram_alloc.is_inited() ? gCtx->gmc.vram_alloc.bytes_free() : 0ull;
                hiFree  = gCtx->gmc.vram_alloc_hi.is_inited() ? gCtx->gmc.vram_alloc_hi.bytes_free() : 0ull;
            }
            IORES_LOG("vram BO failure [#%llu]: stage=vram-pool vm=%#llx res=%#llx bytes=%llu slab=%llu fullBar=%u visFree=%llu hiFree=%llu hung=%u",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(storageRes)),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned long long>(slabBytes),
                      static_cast<unsigned>(fullBar),
                      static_cast<unsigned long long>(visFree),
                      static_cast<unsigned long long>(hiFree),
                      static_cast<unsigned>(n1c_hung()));
        }
        return kIOReturnNoMemory;
    }

    // Zero newly allocated VRAM (and recycled blocks whose size/swizzle/BPE/DCC changed)
    // outside gVramPoolLock to prevent stale-VRAM disclosure or tiled padding leaks.
    // GFX12 Inline DCC BOs MUST zero through SDMA7 COPY_TILED_SUB_WINDOW (WRITE_CM=2)
    // over a PTE.DCC=1 VMID 0 GART window so hardware DCC metadata is initialized
    // coherently (CP_DMA ignores PTE.D on GFX12; never fall back to PTE.DCC=0 SDMA).
    const IoAccelBoZeroPath zeroPath = choose_ioaccel_bo_zero_path(needsZero, effDcc);
    if (zeroPath != IoAccelBoZeroPath::kSkip) {
        const IOReturn zrc = (zeroPath == IoAccelBoZeroPath::kSdmaDcc)
            ? bo_zero_sdma7_dcc_unlocked(vramAlloc.gpu_va, vramAlloc.size, dccMaxBlock)
            : bo_zero_sdma_unlocked(vramAlloc.gpu_va, vramAlloc.size);
        if (zrc != kIOReturnSuccess) {
            const bool sdmaUnconf = (zeroPath == IoAccelBoZeroPath::kSdma ||
                                     zeroPath == IoAccelBoZeroPath::kSdmaDcc) &&
                                    (gCtx->sdma.instance[0].unresolved_fence ||
                                     gCtx->sdma.instance[0].dma_unconfirmed);
            const bool quarantine = should_quarantine_zero_failure(
                static_cast<int32_t>(zrc), sdmaUnconf);
            if (quarantine) {
                ScopedLock vp(gVramPoolLock);
                (void)gZeroQuarantine.push(
                    vramAlloc.gpu_va,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vramAlloc.cpu_ptr)),
                    vramAlloc.size, vramAlloc.alignment, allocatedVis);
                IORES_LOG("quarantined VRAM [%#llx..%#llx) after %s zero failure (%#x)",
                          vramAlloc.gpu_va, vramAlloc.gpu_va + vramAlloc.size,
                          (zeroPath == IoAccelBoZeroPath::kSdmaDcc) ? "DCC SDMA7" : "SDMA",
                          static_cast<unsigned>(zrc));
            } else {
                ScopedLock vp(gVramPoolLock);
                if (allocatedVis) gCtx->gmc.vram_alloc.free(vramAlloc);
                else              gCtx->gmc.vram_alloc_hi.free(vramAlloc);
                telemetry_v2_sync_vram(gCtx);
            }
            uint64_t seq = 0ull;
            if (should_log_vram_bo_failure(&seq)) {
                IORES_LOG("vram BO failure [#%llu]: stage=zero path=%s vm=%#llx res=%#llx bytes=%llu mc=%#llx rc=%#x quarantined=%u",
                          static_cast<unsigned long long>(seq),
                          (zeroPath == IoAccelBoZeroPath::kSdmaDcc) ? "sdma7-dcc" : "sdma",
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(storageRes)),
                          static_cast<unsigned long long>(vramAlloc.size),
                          static_cast<unsigned long long>(vramAlloc.gpu_va),
                          static_cast<unsigned>(zrc),
                          static_cast<unsigned>(quarantine));
            }
            return zrc;
        }
    }

    auto *bo = static_cast<GarnetSharedVramBo *>(IOMalloc(sizeof(GarnetSharedVramBo)));
    if (!bo) {
        ScopedLock vp(gVramPoolLock);
        if (allocatedVis) gCtx->gmc.vram_alloc.free(vramAlloc);
        else              gCtx->gmc.vram_alloc_hi.free(vramAlloc);
        telemetry_v2_sync_vram(gCtx);
        uint64_t seq = 0ull;
        if (should_log_vram_bo_failure(&seq)) {
            IORES_LOG("vram BO failure [#%llu]: stage=bo-object vm=%#llx res=%#llx bytes=%llu allocSize=%llu",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(storageRes)),
                      static_cast<unsigned long long>(vramAlloc.size),
                      static_cast<unsigned long long>(sizeof(GarnetSharedVramBo)));
        }
        return kIOReturnNoMemory;
    }
    bzero(bo, sizeof(*bo));
    bo->refcnt     = 1u; // Owned by gVmTable[vmSelf] (or released immediately if raced/full).
    bo->vram       = vramAlloc;
    bo->owner_uid  = callerUid;
    bo->owner_pid  = callerPid;
    bo->alloc_pid  = callerPid;
    bo->was_shared = (callerUid == 0ull);
    bo->purgeable_state = static_cast<uint8_t>(kPurgeNonVolatile);
    bo->purged          = false;
    bo->gpu_mc       = vramAlloc.gpu_va;
    bo->size         = vramAlloc.size;
    bo->swizzle_mode  = swizzleMode;
    bo->bpe           = bpe;
    bo->dcc           = effDcc;
    bo->dcc_max_block = bo->dcc ? dccMaxBlock : kDccMaxBlock256B;
    bo->width         = width;
    bo->height        = height;
    bo->vram_pitch    = vramPitch;
    bo->vis           = allocatedVis;

    GarnetSharedVramBo *winner = nullptr;
    GarnetSharedVramBo *dropDup = nullptr;
    bool tablesReady = false;
    bool storageBindFailed = false;
    bool gone = false;
    {
        ScopedLock lk(gResRegLock);
        // The allocation and the clear above ran without the lock: another thread may have freed
        // the resource, and a later object can reuse its addresses.
        gone = resourceGone();
        tablesReady = !gone && ensure_tables_locked();
        if (tablesReady) {
            if (GarnetVmEntry *ve = find_backed_vm_locked(vmSelf, replaced)) {
                if (ve->bo != nullptr) {
                    winner = ve->bo;
                    dropDup = bo;
                }
            }
            if (!winner) {
                for (uint32_t i = 0u; i < kVmTableCap; ++i) {
                    if (!gVmTable[i].inUse) {
                        gVmEnd.used(i);
                        gVmTable[i].inUse   = true;
                        gVmTable[i].vm_self = vmSelf;
                        gVmTable[i].bo      = bo;
                        gLiveSharedBos.link(bo);
                        winner = bo;
                        break;
                    }
                }
                if (!winner) dropDup = bo;
            }
            if (winner) {
                if (winner != bo && !same_proc_uid(winner->owner_uid, callerUid)) {
                    winner->was_shared = true;
                }
                if (storageRes) {
                    if (GarnetResEntry *se = alloc_or_find_res_locked(storageRes)) {
                        if (winner->width == 0u && se->width != 0u) {
                            winner->width      = se->width;
                            winner->height     = se->height;
                            winner->surf_bpr   = se->surf_bpr;
                            winner->vram_pitch = se->vram_pitch;
                        }
                        if (!se->vm_self) se->vm_self = vmSelf;
                        bind_backing_locked(*se, winner, replaced);
                        if (se->surf_ptr) {
                            const uint32_t di = gPrimarySurfaces.display_index(
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(se->surf_ptr)));
                            if (di != PrimarySurfaceSet::kUnknownDisp) {
                                winner->display_index = di;
                                winner->primary_plane = (di == 0u);
                            }
                        }
                    } else {
                        storageBindFailed = true;
                    }
                }
                if (clientRes && clientRes != storageRes) {
                    if (GarnetResEntry *ce = find_res_locked(clientRes)) {
                        bind_backing_locked(*ce, winner, replaced);
                        if (ce->surf_ptr) {
                            const uint32_t di = gPrimarySurfaces.display_index(
                                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ce->surf_ptr)));
                            if (di != PrimarySurfaceSet::kUnknownDisp) {
                                winner->display_index = di;
                                winner->primary_plane = (di == 0u);
                            }
                        }
                    }
                }
                if (outCallerBo) {
                    retain_bo(winner);
                    *outCallerBo = winner;
                }
            }
        } else {
            dropDup = bo;
        }
    }

    if (dropDup) {
        release_bo_internal(dropDup, false);
    }
    if (gone) return kIOReturnNotFound;
    if (!winner) {
        uint64_t seq = 0ull;
        if (should_log_vram_bo_failure(&seq)) {
            uint32_t vmUsed = 0u, resUsed = 0u;
            {
                ScopedLock lk(gResRegLock);
                table_usage_locked(vmUsed, resUsed);
            }
            IORES_LOG("vram BO failure [#%llu]: stage=%s vm=%#llx res=%#llx bytes=%llu vmUsed=%u/%u resUsed=%u/%u",
                      static_cast<unsigned long long>(seq),
                      tablesReady ? "vm-table" : "table-alloc",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(storageRes)),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned>(vmUsed),
                      static_cast<unsigned>(kVmTableCap),
                      static_cast<unsigned>(resUsed),
                      static_cast<unsigned>(kResTableCap));
        }
    } else if (storageBindFailed) {
        uint64_t seq = 0ull;
        if (should_log_vram_bo_failure(&seq)) {
            uint32_t vmUsed = 0u, resUsed = 0u;
            {
                ScopedLock lk(gResRegLock);
                table_usage_locked(vmUsed, resUsed);
            }
            IORES_LOG("vram BO binding incomplete [#%llu]: vm=%#llx res=%#llx bytes=%llu vmUsed=%u/%u resUsed=%u/%u",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(storageRes)),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned>(vmUsed),
                      static_cast<unsigned>(kVmTableCap),
                      static_cast<unsigned>(resUsed),
                      static_cast<unsigned>(kResTableCap));
        }
    }
    return winner ? kIOReturnSuccess : kIOReturnNoResources;
}

bool read_surf_geom_locked(void *surfPtr, uint32_t *outW, uint32_t *outH, uint32_t *outBpr) {
    if (!surfPtr || !gProber.off.has_surf_geom) return false;
    uint32_t w = 0u, h = 0u, bpr = 0u;
    if (gProber.off.off_surf_w != 0u && gProber.off.off_surf_h != 0u && gProber.off.off_surf_bpr != 0u) {
        KernelMetaReader rd {};
        const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
        if (!rd.rd32(sa + gProber.off.off_surf_w, &w) ||
            !rd.rd32(sa + gProber.off.off_surf_h, &h) ||
            !rd.rd32(sa + gProber.off.off_surf_bpr, &bpr)) {
            return false;
        }
    } else if (gProber.off.surf_via_getters && gMeta.surfFnsReady) {
        const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
        if (!kptr_aligned(sa) || !safe_kv_mapped(sa, gMeta.surfSize)) return false;
        const auto getW   = reinterpret_cast<SurfU64GetterFn>(static_cast<uintptr_t>(gMeta.surfGetWFn));
        const auto getH   = reinterpret_cast<SurfU64GetterFn>(static_cast<uintptr_t>(gMeta.surfGetHFn));
        const auto getBpr = reinterpret_cast<SurfU64GetterFn>(static_cast<uintptr_t>(gMeta.surfGetBprFn));
        const uint64_t rawW   = getW(surfPtr);
        const uint64_t rawH   = getH(surfPtr);
        const uint64_t rawBpr = getBpr(surfPtr);
        if (rawW == 0ull || rawW > 0xFFFFFFFFull || rawH == 0ull || rawH > 0xFFFFFFFFull ||
            rawBpr == 0ull || rawBpr > 0xFFFFFFFFull) {
            return false;
        }
        w   = static_cast<uint32_t>(rawW);
        h   = static_cast<uint32_t>(rawH);
        bpr = static_cast<uint32_t>(rawBpr);
    } else {
        return false;
    }
    if (w == 0u || h == 0u || bpr < w) return false;
    if (outW) *outW = w;
    if (outH) *outH = h;
    if (outBpr) *outBpr = bpr;
    return true;
}

bool read_surf_id_locked(void *surfPtr, uint32_t *outId) {
    if (!surfPtr || !outId || !gProber.off.has_surf_id) return false;
    if (gProber.off.off_surf_id != 0u) {
        KernelMetaReader rd {};
        const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
        return rd.rd32(sa + gProber.off.off_surf_id, outId) && (*outId != 0u);
    }
    if (gProber.off.surf_via_getters && gMeta.surfFnsReady) {
        const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
        if (!kptr_aligned(sa) || !safe_kv_mapped(sa, gMeta.surfSize)) return false;
        const auto getId = reinterpret_cast<SurfU32GetterFn>(static_cast<uintptr_t>(gMeta.surfGetIdFn));
        const uint32_t id = getId(surfPtr);
        if (id == 0u) return false;
        *outId = id;
        return true;
    }
    return false;
}

bool read_surf_plane_count_locked(void *surfPtr, uint32_t *outPlanes) {
    if (!surfPtr || !outPlanes) return false;
    *outPlanes = 0u;
    const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr));
    if (!kptr_aligned(sa)) return false;
    if (gMeta.surfOffPlaneCount != 0u &&
        (gMeta.surfPlaneCountWidth == 4u || gMeta.surfPlaneCountWidth == 8u)) {
        KernelMetaReader rd {};
        uint64_t raw = 0ull;
        if (gMeta.surfPlaneCountWidth == 4u) {
            uint32_t v32 = 0u;
            if (!rd.rd32(sa + gMeta.surfOffPlaneCount, &v32)) return false;
            raw = v32;
        } else {
            if (!rd.rd64(sa + gMeta.surfOffPlaneCount, &raw)) return false;
        }
        // Apple's IOSurface::getPlaneCount() returns 0 for single-plane surfaces and >= 2 for planar formats.
        if (raw > 64ull) return false;
        *outPlanes = (raw == 0ull) ? 1u : static_cast<uint32_t>(raw);
        return true;
    }
    if (gMeta.surfGetPlaneCountFn != 0ull && class_size_sane(gMeta.surfSize) &&
        safe_kv_mapped(sa, gMeta.surfSize)) {
        const auto getPlanes = reinterpret_cast<SurfU64GetterFn>(
            static_cast<uintptr_t>(gMeta.surfGetPlaneCountFn));
        const uint64_t raw = getPlanes(surfPtr);
        if (raw > 64ull) return false;
        *outPlanes = (raw == 0ull) ? 1u : static_cast<uint32_t>(raw);
        return true;
    }
    return false;
}

// ---- Individual vhook handlers ---------------------------------------------

int handle_res_calc_vram(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (!args || !ret || nargs != 2u || !kptr_aligned_ptr(resSelf)) return 0;
    if (!kptr_aligned(args[0]) || !kptr_aligned(args[1]) || args[0] == args[1]) return 0;
    // Initialize pmap/meta cache BEFORE calling safe_kv_mapped() so slot 62 #1 never
    // skips probing due to an uninitialized gPmapFindPhysFn pointer.
    if (!can_probe() || !ensure_meta_cache()) return 0;
    if (!safe_kv_mapped(args[0], 8u) || !safe_kv_mapped(args[1], 8u)) return 0;

    ensure_locks();
    if (!gResRegLock) return 0;

    KernelMetaReader rd {};
    const uint64_t resAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));
    void *smPtr = nullptr, *mdPtr = nullptr, *vmPtr = nullptr, *surfPtr = nullptr;
    bool hasVerifiedGeom = false;
    uint32_t w = 0u, h = 0u, surfBpr = 0u;
    uint32_t planeCount = 0u;
    bool havePlanes = false;

    {
        ScopedLock lk(gResRegLock);
        // Slot 62 (calculateIOSurfaceDeviceCacheVRAMBytes) runs exclusively on confirmed
        // IOSurface resources, so 0-match sysmem/deviceCache probes fail closed immediately.
        (void)gProber.probe_resource(rd, resAddr, gMeta.resSize, gMeta.smSize, gMeta.vmSize,
                                     /*expectVidMem=*/false, /*expectDc=*/true, /*expectSysMem=*/true);
        log_prober_transition(gProber);
        if (!is_enabled()) return 0; // Passive probe only until kValid.
        extract_res_ptrs_locked(resSelf, &smPtr, &mdPtr, &vmPtr, &surfPtr);
        if (!smPtr || !surfPtr) {
            // Non-IOSurface resource: let legacy handler run.
            return 0;
        }
        hasVerifiedGeom = read_surf_geom_locked(surfPtr, &w, &h, &surfBpr);
        havePlanes = read_surf_plane_count_locked(surfPtr, &planeCount);
        if (GarnetResEntry *e = alloc_or_find_res_locked(resSelf)) {
            e->sysmem_ptr = smPtr;
            e->md_ptr     = mdPtr;
            e->surf_ptr   = surfPtr;
            if (havePlanes) {
                e->plane_count = planeCount;
                if (planeCount > 1u) e->is_multiplane = true;
            }
        }
    }

    if (havePlanes && planeCount > 1u) {
        return 0; // Multi-plane IOSurface: fail closed to legacy SysMem.
    }

    // Tier 1 virtual getter: dynamically verified IOAccelMemory::getLength() outside gResRegLock.
    const uint64_t smLen = ioaccel_mem_get_length(smPtr);
    if (smLen == 0ull || smLen > kMaxIoAccelBoBytes) return 0;

    uint64_t allocSize = 0ull;
    uint32_t vramPitch = 0u;
    if (hasVerifiedGeom) {
        const uint32_t knownPlanes = havePlanes ? planeCount : 0u;
        if (is_multiplane_iosurface(knownPlanes, surfBpr, h, smLen)) {
            ScopedLock lk(gResRegLock);
            if (GarnetResEntry *e = find_res_locked(resSelf)) e->is_multiplane = true;
            return 0;
        }
        const LinearLayout lay = compute_linear_layout(
            w, h, surfBpr, 0u, smLen, knownPlanes);
        if (!lay.ok) return 0;
        allocSize = lay.allocSize;
        vramPitch = lay.vramPitch;
    } else {
        // Before 2-surface IOSurface geometry cross-verification completes via handle_import,
        // never read hardcoded IOSurface offsets here: honor non-zero args[1] pitch if passed,
        // otherwise return 0 so rdna4disp_res62 (with allowShortcut=false) computes sizes
        // while gResTable already retains surf_ptr for handle_vidmem_alloc.
        uint64_t inBpr = 0ull;
        if (safe_kv_read(args[1], &inBpr, sizeof(inBpr)) &&
            inBpr != 0ull && inBpr <= 0x10000000ull) {
            vramPitch = align_up_256(static_cast<uint32_t>(inBpr));
            uint64_t rawBytes = smLen;
            if (vramPitch > inBpr && inBpr >= 4ull) {
                const uint64_t estRows = (smLen + inBpr - 1ull) / inBpr;
                if (estRows <= kMaxSurfaceDim) {
                    const uint64_t pitchedBytes = estRows * static_cast<uint64_t>(vramPitch);
                    if (pitchedBytes > rawBytes && pitchedBytes <= kMaxIoAccelBoBytes) {
                        rawBytes = pitchedBytes;
                    }
                }
            }
            allocSize = align_up_page(rawBytes);
        } else {
            return 0;
        }
    }

    // Record pre-computed geometry in GarnetResRegistry so allocPhysical & initialize see it.
    {
        ScopedLock lk(gResRegLock);
        if (GarnetResEntry *e = alloc_or_find_res_locked(resSelf)) {
            e->sysmem_ptr = smPtr;
            e->md_ptr     = mdPtr;
            e->surf_ptr   = surfPtr;
            e->sysmem_len = smLen;
            if (w != 0u) e->width = w;
            if (h != 0u) e->height = h;
            if (surfBpr != 0u) e->surf_bpr = surfBpr;
            e->vram_pitch = vramPitch;
        }
    }

    const uint64_t outAlloc = allocSize;
    const uint64_t outPitch = static_cast<uint64_t>(vramPitch);
    memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(args[0])), &outAlloc, sizeof(outAlloc));
    memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(args[1])), &outPitch, sizeof(outPitch));
    *ret = 0ull;
    return 1;
}

int handle_vidmem_alloc(void *vmSelf, uint64_t *ret) {
    if (!ret || !kptr_aligned_ptr(vmSelf)) return 0;
    if (!can_probe() || !gCtx || !gCtx->dev || !gCtx->gmc.inited) return 0;

    ensure_locks();
    if (!gResRegLock) return 0;

    // Check if already allocated for this GarnetVidMemory.
    {
        ScopedLock lk(gResRegLock);
        if (GarnetVmEntry *ve = find_vm_locked(vmSelf)) {
            // A purged BO has no VRAM left: fall through and back the memory again.
            if (shared_bo_backed(ve->bo)) {
                *ret = ve->bo->purged ? 0ull : 1ull;
                return 1;
            }
        }
    }

    // Probe off_vm_res (unique IOAccelResource2* in GarnetVidMemory) and restrict
    // VRAM takeover strictly to IOSurface-backed resources AFTER gProber reaches kValid
    // so DisplayPipe's non-IOSurface 0x40 resource and initial probe resources fall
    // through cleanly (return 0) to garnetmetal::vhook_handle -> *ret = 1ull.
    void *resSelf = nullptr;
    bool isIosurfaceRes = false;
    bool isMultiplane = false;
    uint32_t recH = 0u, recBpr = 0u, recPlanes = 0u;
    if (ensure_meta_cache()) {
        KernelMetaReader rd {};
        const uint64_t vmAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vmSelf));
        ScopedLock lk(gResRegLock);
        if (gProber.probe_vidmem(rd, vmAddr, gMeta.vmSize)) {
            uint64_t rPtr = 0ull;
            if (gProber.off.has_vm_res &&
                rd.rd64(vmAddr + gProber.off.off_vm_res, &rPtr) &&
                rd.is_resource2(rPtr)) {
                resSelf = reinterpret_cast<void *>(static_cast<uintptr_t>(rPtr));
            }
        }
        log_prober_transition(gProber);
        if (gProber.is_failed()) return 0;
        if (resSelf) {
            if (!gProber.off.has_res_vidmem || !gProber.is_valid()) {
                const uint64_t rAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));
                (void)gProber.probe_resource(rd, rAddr, gMeta.resSize, gMeta.smSize, gMeta.vmSize,
                                             /*expectVidMem=*/false, /*expectDc=*/false);
                log_prober_transition(gProber);
                if (gProber.is_failed()) return 0;
            }
            if (!is_enabled()) return 0; // Passive probe only until kValid.
            void *surfPtr = nullptr;
            if (GarnetResEntry *re = find_res_locked(resSelf)) {
                if (re->surf_ptr != nullptr) {
                    isIosurfaceRes = true;
                    surfPtr = re->surf_ptr;
                }
                isMultiplane = re->is_multiplane;
                recH = re->height;
                recBpr = re->surf_bpr;
                recPlanes = re->plane_count;
            }
            if (!isIosurfaceRes) {
                extract_res_ptrs_locked(resSelf, nullptr, nullptr, nullptr, &surfPtr);
                isIosurfaceRes = (surfPtr != nullptr);
            }
            if (surfPtr) {
                uint32_t pc = 0u;
                if (read_surf_plane_count_locked(surfPtr, &pc)) {
                    recPlanes = pc;
                    if (pc > 1u) {
                        isMultiplane = true;
                    }
                    if (GarnetResEntry *re = find_res_locked(resSelf)) {
                        re->plane_count = pc;
                        if (pc > 1u) re->is_multiplane = true;
                    }
                }
                if (recH == 0u || recBpr == 0u) {
                    uint32_t lw = 0u, lh = 0u, lb = 0u;
                    if (read_surf_geom_locked(surfPtr, &lw, &lh, &lb)) {
                        recH = lh;
                        recBpr = lb;
                    }
                }
            }
        }
    }
    if (!is_enabled() || !isIosurfaceRes || isMultiplane) {
        return 0;
    }

    // Tier 1 virtual getter: dynamically verified IOAccelMemory::getLength().
    const uint64_t reqLen = ioaccel_mem_get_length(vmSelf);
    if (is_multiplane_vidmem(recPlanes, recBpr, recH, reqLen)) {
        return 0; // Multi-plane IOSurface: clean fallthrough to legacy SysMem.
    }
    const uint64_t allocBytes = align_up_page(reqLen);
    if (allocBytes == 0ull) {
        uint64_t seq = 0ull;
        if (should_log_vidmem_alloc_failure(&seq)) {
            IORES_LOG("vidmem alloc failed [#%llu]: reason=zero-length vm=%#llx res=%#llx reqLen=%llu allocBytes=%llu planes=%u height=%u bpr=%u",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resSelf)),
                      static_cast<unsigned long long>(reqLen),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned>(recPlanes),
                      static_cast<unsigned>(recH),
                      static_cast<unsigned>(recBpr));
        }
        *ret = 0ull;
        return 1;
    }
    if (allocBytes > kMaxIoAccelBoBytes) {
        uint64_t seq = 0ull;
        if (should_log_vidmem_alloc_failure(&seq)) {
            IORES_LOG("vidmem alloc failed [#%llu]: reason=oversized vm=%#llx res=%#llx reqLen=%llu allocBytes=%llu max=%llu planes=%u height=%u bpr=%u",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resSelf)),
                      static_cast<unsigned long long>(reqLen),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned long long>(kMaxIoAccelBoBytes),
                      static_cast<unsigned>(recPlanes),
                      static_cast<unsigned>(recH),
                      static_cast<unsigned>(recBpr));
        }
        return 0; // Oversized allocation: clean fallthrough to legacy SysMem.
    }

    const IOReturn brc = ensure_vram_bo_unlocked(vmSelf, resSelf, nullptr, allocBytes, nullptr);
    if (brc != kIOReturnSuccess) {
        uint64_t seq = 0ull;
        if (should_log_vidmem_alloc_failure(&seq)) {
            uint32_t vmUsed = 0u, resUsed = 0u;
            uint64_t visFree = 0ull, hiFree = 0ull;
            {
                ScopedLock lk(gResRegLock);
                table_usage_locked(vmUsed, resUsed);
            }
            if (gVramPoolLock) {
                ScopedLock vp(gVramPoolLock);
                visFree = gCtx->gmc.vram_alloc.is_inited() ? gCtx->gmc.vram_alloc.bytes_free() : 0ull;
                hiFree  = gCtx->gmc.vram_alloc_hi.is_inited() ? gCtx->gmc.vram_alloc_hi.bytes_free() : 0ull;
            }
            IORES_LOG("vidmem alloc failed [#%llu]: reason=ensure-brc vm=%#llx res=%#llx reqLen=%llu allocBytes=%llu planes=%u height=%u bpr=%u brc=%#x vmTable=%u/%u resTable=%u/%u visFree=%llu hiFree=%llu hung=%u",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vmSelf)),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resSelf)),
                      static_cast<unsigned long long>(reqLen),
                      static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned>(recPlanes),
                      static_cast<unsigned>(recH),
                      static_cast<unsigned>(recBpr),
                      static_cast<unsigned>(brc),
                      static_cast<unsigned>(vmUsed),
                      static_cast<unsigned>(kVmTableCap),
                      static_cast<unsigned>(resUsed),
                      static_cast<unsigned>(kResTableCap),
                      static_cast<unsigned long long>(visFree),
                      static_cast<unsigned long long>(hiFree),
                      static_cast<unsigned>(n1c_hung()));
        }
    }
    if (brc == kIOReturnNoResources) {
        return 0; // Table capacity hit: clean fallthrough to legacy SysMem.
    }
    *ret = (brc == kIOReturnSuccess) ? 1ull : 0ull;
    return 1;
}

int handle_vidmem_dealloc_or_free(void *vmSelf, uint64_t *ret) {
    if (ret) *ret = 0ull;
    if (!vmSelf || !gResRegLock) return 0;

    GarnetSharedVramBo *dropBo = nullptr;
    {
        ScopedLock lk(gResRegLock);
        if (GarnetVmEntry *ve = find_vm_locked(vmSelf)) {
            dropBo = ve->bo;
            ve->inUse   = false;
            ve->vm_self = nullptr;
            ve->bo      = nullptr;
            gVmEnd.trim(gVmTable);
        }
    }
    if (dropBo) {
        release_bo_internal(dropBo, n1c_hung());
        return 1;
    }
    return 0;
}

int handle_vidmem_phys_seg(void *vmSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (!args || !ret || nargs != 2u || !kptr_aligned_ptr(vmSelf) ||
        !kptr_aligned(args[1]) || !safe_kv_mapped(args[1], 8u)) {
        return 0;
    }
    if (!gCtx || !gCtx->dev || !gResRegLock) return 0;

    uint64_t gpuMc = 0ull, boSize = 0ull;
    bool boVis = false;
    bool found = false;
    {
        ScopedLock lk(gResRegLock);
        if (GarnetVmEntry *ve = find_vm_locked(vmSelf)) {
            if (ve->bo && !ve->bo->purged && ve->bo->vram.size != 0ull) {
                gpuMc  = ve->bo->gpu_mc;
                boSize = ve->bo->size;
                boVis  = ve->bo->vis;
                found  = true;
            }
        }
    }
    if (!found) return 0;

    uint64_t phys = 0ull, segLen = 0ull;
    const bool ok = compute_physical_segment(
        boVis, args[0], boSize,
        gCtx->gmc.vram_start, gCtx->dev->bar0Phys, gCtx->dev->bar0Size,
        gpuMc, &phys, &segLen);
    memcpy(reinterpret_cast<void *>(static_cast<uintptr_t>(args[1])), &segLen, sizeof(segLen));
    *ret = ok ? phys : 0ull;
    return 1;
}

int handle_res_initialize(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    (void)args;
    (void)nargs;
    if (ret) *ret = 0ull;
    if (!can_probe() || !kptr_aligned_ptr(resSelf) || !ensure_meta_cache()) return 0;

    ensure_locks();
    if (!gResRegLock) return 0;

    KernelMetaReader rd {};
    const uint64_t resAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(resSelf));
    const task_t ownerTask = current_task();
    const uint64_t callerUid = current_proc_uid();

    void *storageRes = resSelf;
    void *vmPtr = nullptr;
    GarnetSharedVramBo *dropOldClient = nullptr;
    GarnetSharedVramBo *dropOldStorage = nullptr;
    bool registered = false;
    {
        ScopedLock lk(gResRegLock);
        // Client IOSurface wrapper resources (resType=0x82) point to their shared
        // 0xC0 storage IOAccelResource2*. Follow the link when present so we probe
        // and bind the backing (sysmem, md, vidmem, IOSurface) cleanly.
        uint64_t storAddr = 0ull;
        if (!gProber.probe_storage_wrapper(rd, resAddr, gMeta.resSize, &storAddr)) {
            log_prober_transition(gProber);
            return 0;
        }
        const uint64_t targetAddr = (storAddr != 0ull) ? storAddr : resAddr;
        storageRes = reinterpret_cast<void *>(static_cast<uintptr_t>(targetAddr));

        (void)gProber.probe_resource(rd, targetAddr, gMeta.resSize, gMeta.smSize, gMeta.vmSize,
                                     /*expectVidMem=*/false, /*expectDc=*/false);
        log_prober_transition(gProber);
        if (gProber.is_failed()) return 0;

        void *smPtr = nullptr, *mdPtr = nullptr, *surfPtr = nullptr;
        extract_res_ptrs_locked(storageRes, &smPtr, &mdPtr, &vmPtr, &surfPtr);

        // If target storage resource already owns a GarnetVidMemory*, passively probe
        // off_vm_res so gProber latches kValid on the very first 0x82 IOSurface resource
        // (even before allocPhysical/wire is ever called by Apple).
        if (vmPtr && !gProber.off.has_vm_res) {
            const uint64_t vmAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(vmPtr));
            (void)gProber.probe_vidmem(rd, vmAddr, gMeta.vmSize);
            log_prober_transition(gProber);
        }
        if (!is_enabled()) return 0; // Passive probe only until kValid.
        if (!surfPtr || !vmPtr) return 0; // Only track IOSurface-backed VidMemory resources.

        GarnetSharedVramBo *bo = nullptr;
        if (GarnetVmEntry *ve = find_vm_locked(vmPtr)) {
            if (shared_bo_backed(ve->bo)) bo = ve->bo;
        }
        // Cross-process IOSurface reuse: if another GarnetResource already bound the same
        // IOSurface* to a GarnetSharedVramBo, alias that BO cleanly.
        if (!bo && gResTable) {
            for (uint32_t i = 0u; i < gResEnd.value; ++i) {
                if (gResTable[i].inUse && gResTable[i].surf_ptr == surfPtr &&
                    gResTable[i].bo && gResTable[i].bo->vram.size != 0ull) {
                    bo = gResTable[i].bo;
                    break;
                }
            }
        }

        uint32_t w = 0u, h = 0u, bpr = 0u, sid = 0u, planeCount = 0u;
        const bool haveGeom = read_surf_geom_locked(surfPtr, &w, &h, &bpr);
        const bool haveId   = read_surf_id_locked(surfPtr, &sid);
        const bool havePlanes = read_surf_plane_count_locked(surfPtr, &planeCount);
        if (havePlanes && planeCount > 1u && !bo) {
            return 0; // Multi-plane IOSurface: do not take over via single-plane VRAM path.
        }
        if (bo && !same_proc_uid(bo->owner_uid, callerUid)) {
            bo->was_shared = true;
        }
        if (bo && surfPtr) {
            const uint32_t di = gPrimarySurfaces.display_index(
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surfPtr)));
            if (di != PrimarySurfaceSet::kUnknownDisp) {
                bo->display_index = di;
                bo->primary_plane = (di == 0u);
            }
        }
        const uint32_t effPlanes = havePlanes ? planeCount : 0u;
        const uint32_t alignedPitch = haveGeom
            ? ((effPlanes > 1u) ? bpr : align_up_256(bpr))
            : 0u;

        void *accelPtr = nullptr;
        if (gProber.off.has_res_accel) {
            uint64_t aPtr = 0ull;
            if (rd.rd64(targetAddr + gProber.off.off_res_accel, &aPtr) && rd.is_accel(aPtr)) {
                accelPtr = reinterpret_cast<void *>(static_cast<uintptr_t>(aPtr));
            }
        }

        // Keep storage resource (0xC0) registered so deviceCacheControl -> pageoff(A) finds it.
        uint64_t storageSysMemLen = 0ull;
        uint32_t storagePlaneCount = 0u;
        bool storageMultiplane = false;
        if (storageRes != resSelf) {
            if (GarnetResEntry *se = alloc_or_find_res_locked(storageRes)) {
                if (bo && se->bo != bo) {
                    dropOldStorage = se->bo;
                    if (dropOldStorage && se->prepare_depth > 0u) {
                        dropOldStorage->prepare_depth = (dropOldStorage->prepare_depth >= se->prepare_depth)
                            ? (dropOldStorage->prepare_depth - se->prepare_depth) : 0u;
                    }
                    retain_bo(bo);
                    se->bo = bo;
                    bo->prepare_depth += se->prepare_depth;
                }
                se->accel_ptr  = accelPtr;
                se->vm_self    = vmPtr;
                se->sysmem_ptr = smPtr;
                se->md_ptr     = mdPtr;
                se->surf_ptr   = surfPtr;
                if (haveGeom) {
                    se->width = w; se->height = h; se->surf_bpr = bpr;
                    se->vram_pitch = alignedPitch;
                }
                if (havePlanes) {
                    se->plane_count = planeCount;
                    if (planeCount > 1u) se->is_multiplane = true;
                }
                if (haveId)   { se->iosurface_id = sid; }
                storageSysMemLen = se->sysmem_len;
                storagePlaneCount = se->plane_count;
                storageMultiplane = se->is_multiplane;
            }
        }

        GarnetResEntry *e = alloc_or_find_res_locked(resSelf);
        if (!e) return 0;
        if (bo && e->bo != bo) {
            dropOldClient = e->bo;
            if (dropOldClient && e->prepare_depth > 0u) {
                dropOldClient->prepare_depth = (dropOldClient->prepare_depth >= e->prepare_depth)
                    ? (dropOldClient->prepare_depth - e->prepare_depth) : 0u;
            }
            retain_bo(bo);
            e->bo = bo;
            bo->prepare_depth += e->prepare_depth;
        }
        e->storage_res = (storageRes != resSelf) ? storageRes : nullptr;
        e->accel_ptr   = accelPtr;
        e->vm_self     = vmPtr;
        e->sysmem_ptr  = smPtr;
        e->md_ptr      = mdPtr;
        e->surf_ptr    = surfPtr;
        e->owner_task  = ownerTask;
        if (storageSysMemLen != 0ull && e->sysmem_len == 0ull) {
            e->sysmem_len = storageSysMemLen;
        }
        if (storagePlaneCount != 0u && e->plane_count == 0u) {
            e->plane_count = storagePlaneCount;
        }
        if (storageMultiplane) {
            e->is_multiplane = true;
        }
        if (havePlanes) {
            e->plane_count = planeCount;
            if (planeCount > 1u) e->is_multiplane = true;
            if (bo) bo->plane_count = planeCount;
        }
        if (haveGeom) {
            e->width = w;
            e->height = h;
            e->surf_bpr = bpr;
            e->vram_pitch = alignedPitch;
            if (bo && bo->width == 0u) {
                bo->width = w;
                bo->height = h;
                bo->surf_bpr = bpr;
                bo->vram_pitch = alignedPitch;
            }
        }
        if (haveId) {
            e->iosurface_id = sid;
            if (bo && bo->iosurface_id == 0u) bo->iosurface_id = sid;
        }
        registered = true;
    }

    if (dropOldStorage) release_bo_internal(dropOldStorage, n1c_hung());
    if (dropOldClient)  release_bo_internal(dropOldClient, n1c_hung());

    // Capture VidMemory length while vmPtr is guaranteed live during initialize() so
    // handle_import never dereferences vmPtr after releasing gResRegLock.
    if (registered && vmPtr) {
        const uint64_t vmLen = align_up_page(ioaccel_mem_get_length(vmPtr));
        if (vmLen != 0ull && vmLen <= kMaxIoAccelBoBytes) {
            ScopedLock lk(gResRegLock);
            if (GarnetResEntry *e = find_res_locked(resSelf)) {
                e->vm_len = vmLen;
                if (is_multiplane_vidmem(e->plane_count, e->surf_bpr, e->height, vmLen) ||
                    (e->sysmem_len != 0ull &&
                     is_multiplane_iosurface(e->plane_count, e->surf_bpr, e->height, e->sysmem_len))) {
                    e->is_multiplane = true;
                }
            }
            if (storageRes != resSelf) {
                if (GarnetResEntry *se = find_res_locked(storageRes)) {
                    se->vm_len = vmLen;
                    if (is_multiplane_vidmem(se->plane_count, se->surf_bpr, se->height, vmLen) ||
                        (se->sysmem_len != 0ull &&
                         is_multiplane_iosurface(se->plane_count, se->surf_bpr, se->height, se->sysmem_len))) {
                        se->is_multiplane = true;
                    }
                }
            }
        }
    }
    return registered ? 1 : 0;
}

int handle_res_free(void *resSelf, uint64_t *ret) {
    if (ret) *ret = 0ull;
    if (!resSelf || !gResRegLock) return 0;

    GarnetSharedVramBo *dropBo = nullptr;
    {
        ScopedLock lk(gResRegLock);
        if (GarnetResEntry *e = find_res_locked(resSelf)) {
            void *freedSurf = e->surf_ptr;
            dropBo = e->bo;
            if (dropBo && e->prepare_depth > 0u) {
                dropBo->prepare_depth = (dropBo->prepare_depth >= e->prepare_depth)
                    ? (dropBo->prepare_depth - e->prepare_depth) : 0u;
            }
            bzero(e, sizeof(*e));
            gResEnd.trim(gResTable);
            if (freedSurf && gResTable) {
                bool stillRef = false;
                for (uint32_t i = 0u; i < gResEnd.value; ++i) {
                    if (gResTable[i].inUse && gResTable[i].surf_ptr == freedSurf) {
                        stillRef = true;
                        break;
                    }
                }
                if (!stillRef) {
                    gPrimarySurfaces.erase(
                        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(freedSurf)));
                }
            }
        }
    }
    if (dropBo) {
        release_bo_internal(dropBo, n1c_hung());
        return 1;
    }
    return 0;
}

int handle_res_prepare_complete(void *resSelf, bool isPrepare,
                                const uint64_t *args, uint32_t nargs,
                                uint64_t *ret) {
    if (ret) *ret = 0ull;
    if (!resSelf || !gResRegLock) return 0;

    uint64_t parentRet = 0ull;
    uint64_t vmSelf = 0ull;
    uint64_t boSize = 0ull;
    uint32_t width = 0u, height = 0u, bpr = 0u, planes = 0u;
    uint32_t depth = 0u;
    uint8_t swizzle = kSwizzleLinear, bpe = 4u;
    bool dcc = false, vis = false, failed = false, tracked = false;
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_res_locked(resSelf);
        if (!e) {
            if (isPrepare && args && nargs >= 1u) {
                parentRet = args[0];
                failed = ((parentRet & 0xFFull) == 0ull);
            }
        } else {
            tracked = true;
            if (isPrepare) {
                if (args && nargs >= 1u) {
                    parentRet = args[0];
                    failed = ((parentRet & 0xFFull) == 0ull);
                }
                if (failed) {
                    vmSelf = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e->vm_self));
                    width = e->width;
                    height = e->height;
                    bpr = e->surf_bpr;
                    planes = e->plane_count;
                    depth = e->prepare_depth;
                    if (e->bo) {
                        boSize = e->bo->size;
                        swizzle = e->bo->swizzle_mode;
                        bpe = e->bo->bpe;
                        dcc = e->bo->dcc;
                        vis = e->bo->vis;
                    }
                } else {
                    ++e->prepare_depth;
                    if (e->bo) ++e->bo->prepare_depth;
                }
            } else if (e->prepare_depth > 0u) {
                --e->prepare_depth;
                if (e->bo && e->bo->prepare_depth > 0u) --e->bo->prepare_depth;
            }
        }
    }
    if (failed) {
        uint64_t seq = 0ull;
        if (should_log_res_prepare_failure(&seq)) {
            IORES_LOG("resource prepare failed [#%llu]: path=hook tracked=%u res=%#llx parentRet=%#llx vm=%#llx depth=%u boSize=%llu boSwizzle=%u bpe=%u dcc=%u vis=%u geom=%ux%u bpr=%u planes=%u",
                      static_cast<unsigned long long>(seq),
                      tracked ? 1u : 0u,
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resSelf)),
                      static_cast<unsigned long long>(parentRet),
                      static_cast<unsigned long long>(vmSelf),
                      static_cast<unsigned>(depth),
                      static_cast<unsigned long long>(boSize),
                      static_cast<unsigned>(swizzle),
                      static_cast<unsigned>(bpe),
                      static_cast<unsigned>(dcc),
                      static_cast<unsigned>(vis),
                      static_cast<unsigned>(width),
                      static_cast<unsigned>(height),
                      static_cast<unsigned>(bpr),
                      static_cast<unsigned>(planes));
        }
    }
    return tracked ? 1 : 0;
}

int handle_res_pageon(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    (void)args;
    (void)nargs;
    // Always service resources already tracked in gResTable even if gProber fails mid-boot.
    if (!ret || !resSelf || !gResRegLock) return 0;

    PagingSnap sn {};
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_res_locked(resSelf);
        if (!e || !e->bo || e->bo->purged || e->bo->vram.size == 0ull) return 0;
        sn.pin_bo_locked(e->bo);
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc       = e->bo->gpu_mc;
        sn.size         = e->bo->size;
        sn.vram_pitch   = e->bo->vram_pitch ? e->bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr     = e->bo->surf_bpr ? e->bo->surf_bpr : e->surf_bpr;
        sn.width        = e->bo->width ? e->bo->width : e->width;
        sn.height       = e->bo->height ? e->bo->height : e->height;
        sn.plane_count  = e->bo->plane_count ? e->bo->plane_count : e->plane_count;
        sn.swizzle_mode = e->bo->swizzle_mode;
        sn.bpe          = e->bo->bpe ? e->bo->bpe : 4u;
        sn.dcc          = e->bo->dcc;
        sn.dcc_max_block = e->bo->dcc_max_block;
        sn.vis          = e->bo->vis;
        sn.gpu_dirty    = e->bo->gpu_dirty;
        sn.vram_valid   = e->bo->vram_valid;
        sn.last_seed    = e->bo->last_synced_seed;
        sn.write_gen    = e->bo->write_gen;
        sn.prod_sess    = e->bo->producer_session_token;
        sn.prod_synch   = e->bo->producer_syncobj_h;
        sn.prod_val     = e->bo->producer_fence_value;
        sn.prod_gfx     = e->bo->producer_gfx_seq;
        sn.prod_kcq     = e->bo->producer_kcq_seq;
    }

    IOReturn kr = kIOReturnSuccess;
    if (!sn.vram_valid) {
        kr = wait_producer_bounded(sn);
        if (kr == kIOReturnSuccess) {
            bool didTransfer = false;
            kr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didTransfer);
            if (kr == kIOReturnSuccess) {
                if (!didTransfer) {
                    kr = kIOReturnNotReady;
                } else {
                    ScopedLock lk(gResRegLock);
                    sn.bo->vram_valid = true;
                }
            }
        }
    }
    sn.release_md();
    sn.unpin_bo_io_unlocked();
    release_bo_internal(sn.bo, n1c_hung());
    *ret = static_cast<uint64_t>(static_cast<uint32_t>(kr));
    return 1;
}

int handle_res_pageoff(void *resSelf, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    // Always service resources already tracked in gResTable even if gProber fails mid-boot.
    if (!ret || !resSelf || !gResRegLock) return 0;

    bool *outAsyncPending = nullptr;
    if (args && nargs >= 3u && safe_kv_mapped(args[2], 1u)) {
        outAsyncPending = reinterpret_cast<bool *>(static_cast<uintptr_t>(args[2]));
    }

    PagingSnap sn {};
    bool purgedNoOp = false;
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_res_locked(resSelf);
        if (!e || !e->bo) return 0;
        if (e->bo->purged || e->bo->vram.size == 0ull) {
            purgedNoOp = true;
        } else {
            sn.pin_bo_locked(e->bo);
            sn.retain_md_locked(e->md_ptr);
            sn.gpu_mc       = e->bo->gpu_mc;
            sn.size         = e->bo->size;
            sn.vram_pitch   = e->bo->vram_pitch ? e->bo->vram_pitch : e->vram_pitch;
            sn.surf_bpr     = e->bo->surf_bpr ? e->bo->surf_bpr : e->surf_bpr;
            sn.width        = e->bo->width ? e->bo->width : e->width;
            sn.height       = e->bo->height ? e->bo->height : e->height;
            sn.plane_count  = e->bo->plane_count ? e->bo->plane_count : e->plane_count;
            sn.swizzle_mode = e->bo->swizzle_mode;
            sn.bpe          = e->bo->bpe ? e->bo->bpe : 4u;
            sn.dcc          = e->bo->dcc;
            sn.dcc_max_block = e->bo->dcc_max_block;
            sn.vis          = e->bo->vis;
            sn.gpu_dirty  = e->bo->gpu_dirty;
            sn.write_gen  = e->bo->write_gen;
            sn.prod_sess  = e->bo->producer_session_token;
            sn.prod_synch = e->bo->producer_syncobj_h;
            sn.prod_val   = e->bo->producer_fence_value;
            sn.prod_gfx   = e->bo->producer_gfx_seq;
            sn.prod_kcq   = e->bo->producer_kcq_seq;
        }
    }
    if (purgedNoOp) {
        if (outAsyncPending) *outAsyncPending = false;
        *ret = 0ull;
        return 1;
    }

    IOReturn kr = kIOReturnSuccess;
    if (sn.gpu_dirty) {
        // Bounded 2000 ms producer wait strictly OUTSIDE gResRegLock and Ranks 0..4.
        // Fail closed on timeout instead of copying stale or in-flight VRAM.
        kr = wait_producer_bounded(sn);
        if (kr == kIOReturnSuccess) {
            bool didTransfer = false;
            kr = execute_paging_unlocked(sn, /*vramToSys=*/true, &didTransfer);
            if (kr == kIOReturnSuccess) {
                ScopedLock lk(gResRegLock);
                if (sn.bo->write_gen == sn.write_gen) {
                    sn.bo->gpu_dirty = false;
                }
            }
        }
    }

    // Synchronous completion: clear *outAsyncPending so IOAccelResource2::pageoffIfNeeded
    // does not wait on an un-signaled IOAccelEvent stamp.
    if (outAsyncPending) *outAsyncPending = false;
    sn.release_md();
    sn.unpin_bo_io_unlocked();
    release_bo_internal(sn.bo, n1c_hung());
    *ret = static_cast<uint64_t>(static_cast<uint32_t>(kr));
    return 1;
}

// Zero-trust lookup of caller's own GarnetResEntry matching task + iosurface_id + resource_id.
// When allowLazyBo is true (handle_import), also matches tracked IOSurface entries whose
// GarnetSharedVramBo will be allocated on-demand outside gResRegLock.
GarnetResEntry *find_owned_res_locked(task_t callerTask, uint32_t iosurfId, uint32_t resId,
                                      uint32_t width, uint32_t height, uint32_t bpr,
                                      bool *outPermDenied, bool allowLazyBo = false) {
    if (outPermDenied) *outPermDenied = false;
    if (!gResTable || !callerTask || iosurfId == 0u || resId == 0u) return nullptr;

    GarnetResEntry *exactMatch = nullptr;
    GarnetResEntry *unboundMatch = nullptr;
    uint64_t bestUnboundSeq = 0ull;
    bool seenOtherTask = false;

    for (uint32_t i = 0u; i < gResEnd.value; ++i) {
        GarnetResEntry &e = gResTable[i];
        if (!e.inUse) continue;
        const bool hasBacking = (e.bo != nullptr) ||
                                (allowLazyBo && e.vm_self != nullptr && e.surf_ptr != nullptr);
        if (!hasBacking) continue;

        if (e.owner_task != callerTask) {
            if ((e.iosurface_id != 0u && e.iosurface_id == iosurfId) ||
                (e.bo && e.bo->iosurface_id != 0u && e.bo->iosurface_id == iosurfId)) {
                seenOtherTask = true;
            }
            continue;
        }

        // Exact match on already-bound (resource_id, iosurface_id).
        if (e.resource_id == resId && e.iosurface_id == iosurfId) {
            exactMatch = &e;
            break;
        }
        if (e.resource_id != 0u && e.resource_id != resId) continue;

        // If IOSurfaceID offset is verified, require exact live IOSurface ID match.
        uint32_t liveId = 0u;
        if (read_surf_id_locked(e.surf_ptr, &liveId)) {
            if (liveId != iosurfId) continue;
        } else if (e.iosurface_id != 0u && e.iosurface_id != iosurfId) {
            continue;
        } else if (e.bo && e.bo->iosurface_id != 0u && e.bo->iosurface_id != iosurfId) {
            continue;
        }

        // Optional geometry consistency check when dimensions are supplied.
        if (width != 0u && e.width != 0u && e.width != width) continue;
        if (height != 0u && e.height != 0u && e.height != height) continue;
        if (bpr != 0u && e.surf_bpr != 0u && e.surf_bpr != bpr) continue;

        const bool isWrapper     = (e.storage_res != nullptr);
        const bool bestIsWrapper = (unboundMatch != nullptr && unboundMatch->storage_res != nullptr);
        if (!unboundMatch ||
            (isWrapper && !bestIsWrapper) ||
            (isWrapper == bestIsWrapper && e.seq >= bestUnboundSeq)) {
            unboundMatch = &e;
            bestUnboundSeq = e.seq;
        }
    }

    if (exactMatch) return exactMatch;
    if (unboundMatch) return unboundMatch;
    if (seenOtherTask && outPermDenied) *outPermDenied = true;
    return nullptr;
}

} // namespace

bool is_enabled() {
    return ioaccel_res_active(boot_enabled(), n1c_hung(), gProber.get_state());
}

bool is_cap_advertised() {
    return ioaccel_res_cap_advertised(boot_enabled(), n1c_hung(), gProber.get_state());
}

bool is_prober_valid() {
    return gProber.is_valid();
}

bool note_display_source(void *res, void *surface, uint32_t dispIdx, void *md) {
    if (!gResRegLock || !boot_enabled() || dispIdx == PrimarySurfaceSet::kUnknownDisp) return false;
    const bool primary = (dispIdx == 0u);
    bool sharedBacking = false;
    uint32_t markedBos = 0u;
    {
        ScopedLock lk(gResRegLock);
        if (surface) {
            gPrimarySurfaces.mark_display(
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(surface)), dispIdx);
        }
        if (gResTable) {
            for (uint32_t i = 0u; i < gResEnd.value; ++i) {
                GarnetResEntry &e = gResTable[i];
                if (!e.inUse || !e.bo) continue;
                const bool matchRes = (res != nullptr && e.res_self == res &&
                                       (surface == nullptr || e.surf_ptr == surface || e.surf_ptr == nullptr));
                const bool matchSurf = (surface != nullptr && e.surf_ptr == surface);
                if (!matchRes && !matchSurf) continue;
                e.bo->display_index = dispIdx;
                e.bo->primary_plane = primary;
                ++markedBos;
                if (md != nullptr && e.md_ptr == md) {
                    sharedBacking = true;
                }
            }
        }
    }
    if (primary && markedBos > 0u &&
        __atomic_exchange_n(&gPrimaryLogged, 1u, __ATOMIC_ACQ_REL) == 0u) {
        IORES_LOG("primary DisplayPipe source latched on shared VRAM (marked=%u)", markedBos);
    }
    return sharedBacking;
}

void shutdown() {
    if (!gResRegLock) return;
    GarnetSharedVramBo *dropList[64] {};
    uint32_t dropN = 0u;

    auto flushDrops = [&]() {
        for (uint32_t i = 0u; i < dropN; ++i) {
            release_bo_internal(dropList[i], true);
            dropList[i] = nullptr;
        }
        dropN = 0u;
    };

    for (;;) {
        {
            ScopedLock lk(gResRegLock);
            if (gResTable) {
                for (uint32_t i = 0u; i < gResEnd.value && dropN < 64u; ++i) {
                    if (gResTable[i].inUse) {
                        if (gResTable[i].bo) dropList[dropN++] = gResTable[i].bo;
                        bzero(&gResTable[i], sizeof(GarnetResEntry));
                    }
                }
            }
            if (gVmTable) {
                for (uint32_t i = 0u; i < gVmEnd.value && dropN < 64u; ++i) {
                    if (gVmTable[i].inUse) {
                        if (gVmTable[i].bo) dropList[dropN++] = gVmTable[i].bo;
                        bzero(&gVmTable[i], sizeof(GarnetVmEntry));
                    }
                }
            }
            gPrimarySurfaces.clear();
        }
        if (dropN == 0u) break;
        flushDrops();
    }
    flush_recycle_pool_all();
    s3_evict_iova_cache();
    if (gDccGartLock && gCtx) {
        ScopedLock dl(gDccGartLock);
        clear_dcc_zero_source_locked(*gCtx, /*freePage=*/true);
    }
    for (uint32_t i = 0u; i < garnet_dma::kGartPagingMaxSlots; ++i) {
        SDMALinearCopyOp *ops = __atomic_exchange_n(&gSlotBatchOps[i], static_cast<SDMALinearCopyOp *>(nullptr), __ATOMIC_ACQ_REL);
        if (ops) {
            IOFree(ops, static_cast<size_t>(kStageBatchOpsCap) * sizeof(SDMALinearCopyOp));
        }
    }
    if (gVramPoolLock) {
        ScopedLock vp(gVramPoolLock);
        drain_zero_quarantine_locked();
        gZeroQuarantine.discard_on_hang();
    }
}

void s3_evict_iova_cache() {
    (void)dma_mapper_bump_s3_epoch();

    // Bump cache S3 epoch first so no concurrent lookup can hit pre-S3 entries.
    if (gIovaCacheLock) {
        ScopedLock cl(gIovaCacheLock);
        if (gIovaCacheInited) {
            (void)gIovaCache.evict_all_for_s3(nullptr, 0u, /*bumpEpoch=*/true);
        }
    }

    uint64_t arenaBaseMc = 0ull;
    uint32_t arenaSlots = 0u;
    if (gGartSlotLock) {
        ScopedLock sl(gGartSlotLock);
        arenaBaseMc = gGartSlots.arenaBaseMc;
        arenaSlots  = gGartSlots.slotCount;
        gGartSlots.reset_for_s3();
    }

    // Rewrite dummy PTEs across the multi-slot GART paging arena and flush VMID 0
    // BEFORE releasing any evicted AppleVTD IOVA mappings so zero stale PTEs survive.
    bool s3TlbOk = (arenaBaseMc == 0ull || arenaSlots == 0u);
    if (arenaBaseMc != 0ull && arenaSlots > 0u && gCtx && gCtx->dev &&
        gCtx->gmc.inited && !n1c_hung()) {
        const uint64_t totalPages =
            static_cast<uint64_t>(arenaSlots) * static_cast<uint64_t>(garnet_dma::kGartPagingSlotPages);
        const uint64_t firstPte = (arenaBaseMc - gCtx->gmc.gart_start) >> kPageShift;
        const uint64_t pteByteOff = gCtx->gmc.gart_pt_vram_offset + firstPte * 8ull;
        if (bar0_range_ok(*gCtx->dev, pteByteOff, totalPages * 8ull)) {
            const uint64_t dummyPte = (gCtx->gmc.dummy_page_bus != 0ull)
                                          ? ((gCtx->gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW)
                                          : 0ull;
            for (uint64_t i = 0ull; i < totalPages; ++i) {
                WBAR0_64_WC(*gCtx->dev, pteByteOff + i * 8ull, dummyPte);
            }
            ScopedGfxOffGuard gfxGuard(*gCtx->dev);
            if (gfxGuard.ok()) {
                ScopedLock tlb(gTlbLock);
                storeFence();
                (void)gmc_hdp_flush(*gCtx->dev);
                s3TlbOk = (gmc_flush_gpu_tlb_awake(*gCtx->dev, gCtx->gmc,
                                                   gCtx->gmc.gfxhub, 0u, 0u) == kIOReturnSuccess);
            }
        }
    }

    // Clear the dedicated VMID 0 DCC GART window + zero-source PTEs and tear down
    // MMHUB VMID 15 display GPUVM tables before VRAM eviction / driver teardown.
    if (gDccGartLock && gCtx && gCtx->dev && gCtx->gmc.inited) {
        ScopedLock dl(gDccGartLock);
        if (gDccGartBaseMc != 0ull && gDccGartBytes != 0ull) {
            const uint32_t dccPages = static_cast<uint32_t>(gDccGartBytes >> kPageShift);
            unmap_vram_dcc_gart_window_locked(*gCtx, dccPages);
        }
        clear_dcc_zero_source_locked(*gCtx, /*freePage=*/false);
    }
    display_vm_teardown(n1c_hung());

    // Drain all unpinned IOVA records in stack-bounded batches (no IOMalloc needed).
    const bool quarantine = n1c_hung() || !s3TlbOk;
    if (gIovaCacheLock) {
        for (;;) {
            void *evicted[32] {};
            uint32_t nEvicted = 0u;
            {
                ScopedLock cl(gIovaCacheLock);
                if (gIovaCacheInited) {
                    nEvicted = gIovaCache.evict_all_for_s3(evicted, 32u, /*bumpEpoch=*/false);
                }
            }
            if (nEvicted == 0u) break;
            for (uint32_t i = 0u; i < nEvicted; ++i) {
                release_cached_iova_record(static_cast<CachedIovaRecord *>(evicted[i]), quarantine);
            }
        }
    }
    sync_iova_telemetry_locked(false, false);
}

IOReturn run_dma_bench(BringupContext &ctx, uint32_t iters, uint32_t sizeBytes,
                       uint64_t out[8]) {
    if (!out) return kIOReturnBadArgument;
    for (uint32_t i = 0u; i < 8u; ++i) out[i] = 0ull;
    if (!ctx.dev || !ctx.gmc.inited || !ctx.sdma.instance[0].enabled || n1c_hung()) {
        return kIOReturnNotReady;
    }
    if (iters == 0u) iters = 12288u;
    if (iters > 65536u) iters = 65536u;
    if (sizeBytes == 0u) sizeBytes = 4096u;
    sizeBytes = static_cast<uint32_t>(align_up_page(sizeBytes));
    if (sizeBytes > (4u << 20)) sizeBytes = (4u << 20);

    ensure_locks();
    IOReturn kr = ensure_gart_paging_arena(ctx);
    if (kr != kIOReturnSuccess) return kr;

    VRAMAllocation vram {};
    if (!n1c_vram_alloc_excl(ctx, sizeBytes, kPage, &vram)) {
        return kIOReturnNoMemory;
    }

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryMapperNone,
        static_cast<vm_size_t>(sizeBytes), PAGE_SIZE);
    if (!md) {
        n1c_vram_free_excl(ctx, vram);
        return kIOReturnNoMemory;
    }
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        n1c_vram_free_excl(ctx, vram);
        return kIOReturnNoMemory;
    }

    // Seed VRAM pattern via BAR0 so we verify real DMA readback integrity.
    constexpr uint32_t kBenchMagic = 0x5A17D04Eu;
    const uint64_t vramOff = vram.gpu_va - ctx.gmc.vram_start;
    if (bar0_range_ok(*ctx.dev, vramOff, sizeBytes)) {
        uint32_t words = sizeBytes / 4u;
        for (uint32_t w = 0u; w < words; ++w) {
            *reinterpret_cast<volatile uint32_t *>(ctx.dev->bar0 + vramOff + static_cast<uint64_t>(w) * 4ull) =
                kBenchMagic ^ w;
        }
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
    }

    void *cpu = md->getBytesNoCopy();
    if (cpu) bzero(cpu, sizeBytes);

    // Unique synthetic cache key distinct from any GarnetSharedVramBo pointer.
    const uint64_t benchBoKey = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(md)) | 1ull;
    TransferPlan plan {};
    plan.ok         = true;
    plan.bulkLinear = true;
    plan.totalBytes = sizeBytes;
    plan.rows       = 1u;
    plan.rowBytes   = sizeBytes;
    plan.vramPitch  = sizeBytes;
    plan.surfBpr    = sizeBytes;

    garnet_dma::DmaTelemetrySnapshot beforeSnap {};
    dma_telemetry_snapshot(&beforeSnap);

    auto *benchWin = static_cast<garnet_dma::LatencyWindow *>(
        IOMalloc(sizeof(garnet_dma::LatencyWindow)));
    if (!benchWin) {
        md->complete(kIODirectionInOut);
        md->release();
        n1c_vram_free_excl(ctx, vram);
        return kIOReturnNoMemory;
    }
    bzero(benchWin, sizeof(*benchWin));
    uint64_t okCount = 0ull;
    uint64_t failCount = 0ull;
    const uint64_t tStartAll = n1c_now_ns();

    for (uint32_t i = 0u; i < iters; ++i) {
        const uint64_t t0 = n1c_now_ns();
        PagingIovaLease lease {};
        IOReturn irc = acquire_paging_iova(benchBoKey, md, sizeBytes, &lease);
        if (irc == kIOReturnSuccess) {
            irc = sdma_paged_transfer(ctx, lease, vram.gpu_va, sizeBytes, plan, /*vramToSys=*/true);
            release_paging_iova(lease, n1c_hung());
        }
        const uint64_t t1 = n1c_now_ns();
        if (irc == kIOReturnSuccess && cpu != nullptr &&
            (i == 0u || i + 1u == iters)) {
            const auto *rb = static_cast<const uint32_t *>(cpu);
            if (rb[0] != (kBenchMagic ^ 0u) || rb[(sizeBytes / 4u) - 1u] != (kBenchMagic ^ ((sizeBytes / 4u) - 1u))) {
                irc = kIOReturnIOError;
            }
        }
        dma_telemetry_note_readback(irc == kIOReturnSuccess, false);
        if (irc == kIOReturnSuccess) {
            ++okCount;
            if (t1 >= t0) benchWin->record(t1 - t0);
        } else {
            ++failCount;
            if (n1c_hung()) break;
        }
    }
    const uint64_t tEndAll = n1c_now_ns();

    // Evict synthetic benchmark entry from LRU cache and GART slot before freeing md/vram.
    iova_cache_invalidate_bo(benchBoKey, n1c_hung());

    garnet_dma::DmaTelemetrySnapshot afterSnap {};
    dma_telemetry_snapshot(&afterSnap);

    uint64_t p50Ns = 0ull, p95Ns = 0ull;
    benchWin->quantiles(&p50Ns, &p95Ns);
    IOFree(benchWin, sizeof(*benchWin));

    out[0] = (tEndAll >= tStartAll) ? (tEndAll - tStartAll) : 0ull;
    out[1] = p50Ns;
    out[2] = p95Ns;
    out[3] = okCount;
    out[4] = failCount;
    out[5] = (afterSnap.lruHits >= beforeSnap.lruHits) ? (afterSnap.lruHits - beforeSnap.lruHits) : 0ull;
    out[6] = (afterSnap.tlbFlushCount >= beforeSnap.tlbFlushCount) ? (afterSnap.tlbFlushCount - beforeSnap.tlbFlushCount) : 0ull;
    out[7] = (afterSnap.bounceFallbackCount >= beforeSnap.bounceFallbackCount) ? (afterSnap.bounceFallbackCount - beforeSnap.bounceFallbackCount) : 0ull;

    if (!n1c_hung()) {
        md->complete(kIODirectionInOut);
        md->release();
        n1c_vram_free_excl(ctx, vram);
    }
    return kIOReturnSuccess;
}

int handle_mm_hook(uint32_t op, void *obj) {
    if (!kptr_aligned_ptr(obj) || op > GARNET_MM_FREE) {
        return static_cast<int>(kIOReturnBadArgument);
    }
    // Always validate and succeed cleanly for all resource types (0x40, 0xc0, 0x82,
    // SysMem), including under garnet-ioaccel-res=0 or prober fail-closed, without
    // touching RADV's 48-bit Session page tables.
    return static_cast<int>(kIOReturnSuccess);
}

int handle_vhook(uint32_t cls, uint32_t slot, void *self,
                 const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (cls == GARNET_VC_RESOURCE) {
        switch (slot) {
        case 18u: return handle_res_free(self, ret);
        case 40u: return handle_res_initialize(self, args, nargs, ret);
        case 46u: return handle_res_prepare_complete(self, true, args, nargs, ret);
        case 47u: return handle_res_prepare_complete(self, false, args, nargs, ret);
        case 55u: return handle_res_pageon(self, args, nargs, ret);
        case 57u: return handle_res_pageoff(self, args, nargs, ret);
        case 62u: return handle_res_calc_vram(self, args, nargs, ret);
        default:  return 0;
        }
    }
    if (cls == GARNET_VC_VIDMEMORY) {
        switch (slot) {
        case 18u: return handle_vidmem_dealloc_or_free(self, ret);
        case 43u: return handle_vidmem_phys_seg(self, args, nargs, ret);
        case 61u: return handle_vidmem_alloc(self, ret);
        case 62u: return handle_vidmem_dealloc_or_free(self, ret);
        default:  return 0;
        }
    }
    return 0;
}

IOReturn handle_import(const N1cRef &ref, task_t callerTask,
                       const rdna4n_ioaccel_res_import_in *in,
                       rdna4n_ioaccel_res_import_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    if (in->reserved != 0u || in->iosurface_id == 0u || in->ioaccel_resource_id == 0u ||
        in->width == 0u || in->height == 0u || in->bpr < in->width) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    if (!is_enabled()) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return kIOReturnUnsupported;
    }

    ScopedPmAccess pm;
    if (!pm.entered) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return pm.status;
    }
    ensure_locks();
    if (!gResRegLock) {
        out->status = RDNA4N_IOACCEL_RES_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    const LinearLayout wantLinLay = compute_linear_layout(in->width, in->height, in->bpr, 0u, 0ull);
    if (!wantLinLay.ok) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    const bool clientAllowsTiled = (in->flags & RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D) != 0u;
    const bool clientAllowsDcc   = (in->flags & RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D) != 0u;
    const bool clientPrefers128B = (in->flags & RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B) != 0u;
    const bool kernelTiledOn     = tiled_scanout_enabled();
    const bool kernelDccOn       = dcc_scanout_enabled();

    // Initialize meta cache strictly OUTSIDE gResRegLock (never nest gMetaInitLock under gResRegLock).
    const bool metaReady = ensure_meta_cache();
    const uint64_t callerUid = current_proc_uid();

    void *lazyVmSelf = nullptr;
    void *lazyStorageRes = nullptr;
    void *lazyClientRes = nullptr;
    void *prepResKey = nullptr;
    uint64_t prepResSeq = 0ull;
    OSObject *prepAccelObj = nullptr;
    uint64_t lazyAllocBytes = 0ull;
    uint64_t lazyAllocAlign = kVramPageSize;
    uint8_t  lazySwizzle    = kSwizzleLinear;
    uint8_t  lazyBpe        = 4u;
    bool     lazyDcc        = false;
    uint8_t  lazyDccMaxBlk  = kDccMaxBlock256B;
    uint32_t lazyWidth      = 0u;
    uint32_t lazyHeight     = 0u;
    uint32_t lazyVramPitch  = 0u;
    ResIdentity lazyIdentity {};
    GarnetSharedVramBo *lazyBo = nullptr;

    // Phase 1: locate caller-owned entry; if its GarnetVidMemory has not yet had
    // allocPhysical() called (standard for GarnetMetal GRNT clients), capture the
    // opaque keys and allocate the shared VRAM BO outside gResRegLock below.
    bool mismatchReject = false;
    ImportSwizzleReject mismatchReason = ImportSwizzleReject::kNone;
    uint8_t mismatchBoSw = kSwizzleLinear;
    bool mismatchBoDcc = false;
    {
        bool permDenied = false;
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_owned_res_locked(
            callerTask, in->iosurface_id, in->ioaccel_resource_id,
            in->width, in->height, in->bpr, &permDenied, /*allowLazyBo=*/true);
        if (!e) {
            out->status = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                     : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
            return permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
        }
        if (e->is_multiplane) {
            out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
            return kIOReturnBadArgument;
        }

        // Validate (width, height, bpr, iosurface_id) against live IOSurface.
        // If Tier 1 BootKC getters are unavailable and fallback Tier 2 probing runs,
        // pass failOnZero=false so untrusted/cropped userspace dimensions reject ONLY
        // this request (kIOReturnBadArgument) and NEVER poison global gProber!
        if (e->surf_ptr && metaReady) {
            uint32_t planeCount = 0u;
            if (read_surf_plane_count_locked(e->surf_ptr, &planeCount)) {
                e->plane_count = planeCount;
                if (planeCount > 1u) {
                    e->is_multiplane = true;
                    out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                    return kIOReturnBadArgument;
                }
            }
            if (!gProber.off.has_surf_geom || !gProber.off.has_surf_id) {
                KernelMetaReader rd {};
                const uint64_t sa = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e->surf_ptr));
                const bool gOk = gProber.probe_iosurface_geom(
                    rd, sa, gMeta.surfSize, in->width, in->height, in->bpr, /*failOnZero=*/false);
                const bool iOk = gOk && gProber.probe_iosurface_id(
                    rd, sa, gMeta.surfSize, in->iosurface_id, /*failOnZero=*/false);
                log_prober_transition(gProber);
                if (gProber.is_failed()) {
                    out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
                    return kIOReturnUnsupported;
                }
                if (!gOk || !iOk) {
                    out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                    return kIOReturnBadArgument;
                }
            }
            uint32_t liveW = 0u, liveH = 0u, liveBpr = 0u;
            if (read_surf_geom_locked(e->surf_ptr, &liveW, &liveH, &liveBpr)) {
                if (in->width != liveW || in->height != liveH || in->bpr != liveBpr) {
                    out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                    return kIOReturnBadArgument;
                }
            }
            uint32_t liveId = 0u;
            if (read_surf_id_locked(e->surf_ptr, &liveId) && liveId != in->iosurface_id) {
                out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                return kIOReturnBadArgument;
            }
        }

        uint32_t negBpe = 0u;
        // A purged BO imposes no layout and gets replaced below.
        const GarnetSharedVramBo *liveBo = shared_bo_backed(e->bo) ? e->bo : nullptr;
        uint8_t negSw = kSwizzleLinear;
        bool negDcc = false;
        uint8_t negDccMaxBlk = kDccMaxBlock256B;
        ImportSwizzleReject negReject = ImportSwizzleReject::kNone;
        if (!resolve_import_swizzle_dcc(kernelTiledOn, kernelDccOn,
                                        clientAllowsTiled, clientAllowsDcc, clientPrefers128B,
                                        liveBo != nullptr, liveBo ? liveBo->swizzle_mode : kSwizzleLinear,
                                        liveBo ? liveBo->dcc : false,
                                        liveBo ? liveBo->dcc_max_block : kDccMaxBlock256B,
                                        in->width, in->height, in->bpr,
                                        &negBpe, &negSw, &negDcc, &negDccMaxBlk, &negReject)) {
            if (import_swizzle_reject_is_unsupported(negReject)) {
                mismatchReject = true;
                mismatchReason = negReject;
                mismatchBoSw = liveBo ? liveBo->swizzle_mode : kSwizzleLinear;
                mismatchBoDcc = liveBo ? liveBo->dcc : false;
            } else {
                out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                return kIOReturnBadArgument;
            }
        }
        if (!mismatchReject) {
        uint64_t wantAllocBytes = wantLinLay.allocSize;
        uint64_t wantAlign = kVramPageSize;
        uint32_t wantPitch = wantLinLay.vramPitch;
        if (negSw == kSwizzle64k2d) {
            const Tiled64k2dLayout tlay = compute_tiled_64k_2d_layout(
                in->width, in->height, in->bpr, negBpe, e->sysmem_len, e->plane_count);
            if (tlay.ok) {
                wantAllocBytes = tlay.allocSize;
                wantAlign = tlay.baseAlign;
                wantPitch = tlay.vramPitch;
            } else {
                if (liveBo != nullptr) {
                    out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                    return kIOReturnBadArgument;
                }
                negSw = kSwizzleLinear;
                negBpe = 0u;
                negDcc = false;
            }
        }
        // Align Inline DCC BOs to 256 KiB (matching DCN4 DML2.1 / VMID 15 FRAG=6
        // 256 KiB leaf PTEs) and cap at 128 MiB so every DCC BO fits in both a
        // VMID 15 display slot (kDisplayVaSlotStride) and the VMID 0 SDMA7 DCC GART window.
        if (negDcc && !liveBo) {
            const uint64_t rawAlloc = (e->vm_len > wantAllocBytes) ? e->vm_len : wantAllocBytes;
            uint64_t dccBytes = 0ull, dccAlign = 0ull;
            if (compute_dcc_alloc_geometry(rawAlloc, wantAlign, true, &dccBytes, &dccAlign)) {
                wantAllocBytes = dccBytes;
                wantAlign      = dccAlign;
            } else {
                negDcc = false;
            }
        }

        if (!liveBo) {
            lazyVmSelf     = e->vm_self;
            lazyStorageRes = e->storage_res ? e->storage_res : e->res_self;
            lazyClientRes  = e->res_self;
            lazyIdentity   = ResIdentity { e->res_self, e->seq, e->vm_self };
            lazyAllocBytes = (e->vm_len > wantAllocBytes) ? e->vm_len : wantAllocBytes;
            lazyAllocAlign = wantAlign;
            lazySwizzle    = negSw;
            lazyBpe        = (negBpe != 0u) ? static_cast<uint8_t>(negBpe) : 4u;
            lazyDcc        = negDcc;
            lazyDccMaxBlk  = negDccMaxBlk;
            lazyWidth      = in->width;
            lazyHeight     = in->height;
            lazyVramPitch  = wantPitch;
            if (gMeta.resLifecycleReady && e->res_self && e->accel_ptr && e->seq != 0ull) {
                // Never call non-atomic IOAccelResource2::retain() outside acceleratorLock();
                // retain only IOService-derived accel_ptr (atomic) + snapshot (res_self, seq).
                prepResKey   = e->res_self;
                prepResSeq   = e->seq;
                prepAccelObj = static_cast<OSObject *>(e->accel_ptr);
                prepAccelObj->retain();
            }
        }
        }
    }
    if (mismatchReject) {
        uint64_t seq = 0ull;
        if (should_log_import_mismatch(&seq)) {
            IORES_LOG("import unsupported swizzle/DCC mismatch [#%llu]: reason=%u ios=%u %ux%u bpr=%u boSw=%u boDcc=%u clientTiled=%u clientDcc=%u",
                      static_cast<unsigned long long>(seq),
                      static_cast<unsigned>(mismatchReason), in->iosurface_id,
                      in->width, in->height, in->bpr,
                      static_cast<unsigned>(mismatchBoSw), mismatchBoDcc ? 1u : 0u,
                      clientAllowsTiled ? 1u : 0u, clientAllowsDcc ? 1u : 0u);
        }
        out->status = RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED;
        return kIOReturnUnsupported;
    }

    if (lazyVmSelf) {
        // Allocate the backing VRAM BO BEFORE IOAccelResource2::prepare() so
        // GarnetVidMemory::allocPhysical() aliases our negotiated swizzle/alignment
        // (e.g. 64 KiB-aligned SW_64KB_2D / Inline DCC) instead of pre-creating a linear BO.
        const IOReturn brc = ensure_vram_bo_unlocked(
            lazyVmSelf, lazyStorageRes, lazyClientRes, lazyAllocBytes, &lazyBo,
            lazyAllocAlign, lazySwizzle, lazyBpe, lazyDcc, lazyDccMaxBlk,
            lazyWidth, lazyHeight, lazyVramPitch, &lazyIdentity);
        if (brc != kIOReturnSuccess || !lazyBo) {
            if (prepAccelObj) { prepAccelObj->release(); prepAccelObj = nullptr; }
            out->status = (brc == kIOReturnNotFound)
                              ? RDNA4N_IOACCEL_RES_ERR_NOT_FOUND
                          : (brc == kIOReturnNoMemory || brc == kIOReturnNoResources)
                              ? RDNA4N_IOACCEL_RES_ERR_NO_MEM
                              : RDNA4N_IOACCEL_RES_ERR_SDMA;
            return (brc != kIOReturnSuccess) ? brc : kIOReturnNoMemory;
        }
        if (lazyBo->dcc) {
            static volatile uint32_t gDccAllocLogged = 0u;
            if (__atomic_exchange_n(&gDccAllocLogged, 1u, __ATOMIC_ACQ_REL) == 0u) {
                IORES_LOG("allocated GFX12 Inline DCC SW_64KB_2D VRAM BO: %ux%u bpe=%u maxBlk=%u mc=%#llx size=%llu",
                          in->width, in->height, static_cast<unsigned>(lazyBo->bpe),
                          static_cast<unsigned>(lazyBo->dcc_max_block),
                          static_cast<unsigned long long>(lazyBo->gpu_mc),
                          static_cast<unsigned long long>(lazyBo->size));
            }
        } else if (lazyBo->swizzle_mode == kSwizzle64k2d) {
            static volatile uint32_t gTiledAllocLogged = 0u;
            if (__atomic_exchange_n(&gTiledAllocLogged, 1u, __ATOMIC_ACQ_REL) == 0u) {
                IORES_LOG("allocated SW_64KB_2D tiled VRAM BO: %ux%u bpe=%u mc=%#llx size=%llu",
                          in->width, in->height, static_cast<unsigned>(lazyBo->bpe),
                          static_cast<unsigned long long>(lazyBo->gpu_mc),
                          static_cast<unsigned long long>(lazyBo->size));
            }
        }
        // Wire IOAccelVidMemory cleanly through Apple's IOAccelResource2::prepare/complete
        // under IOGraphicsAccelerator2::acceleratorLock() (strict lock order:
        // acceleratorLock -> gResRegLock) so fVidMemoryList (+0xb48) and non-atomic
        // IOAccelResource2::{retain,release} are serialized with WindowServer & IOAccel.
        bool prepFailed = false;
        if (prepResKey && prepAccelObj && gMeta.resLifecycleReady) {
            const auto accelLock   = reinterpret_cast<AccelLockFn>(static_cast<uintptr_t>(gMeta.accelLockFn));
            const auto accelUnlock = reinterpret_cast<AccelLockFn>(static_cast<uintptr_t>(gMeta.accelUnlockFn));
            const auto resPrep     = reinterpret_cast<ResPrepareFn>(static_cast<uintptr_t>(gMeta.resPrepareFn));
            const auto resComp     = reinterpret_cast<ResCompleteFn>(static_cast<uintptr_t>(gMeta.resCompleteFn));
            accelLock(prepAccelObj);
            OSObject *prepResObj = nullptr;
            {
                ScopedLock lk(gResRegLock);
                GarnetResEntry *e2 = find_res_locked(prepResKey);
                if (e2 && res_entry_matches_token(e2->inUse, e2->res_self, e2->seq, e2->accel_ptr,
                                                  prepResKey, prepResSeq, prepAccelObj)) {
                    prepResObj = static_cast<OSObject *>(prepResKey);
                    prepResObj->retain();
                }
            }
            if (prepResObj) {
                const bool prepOk = resPrep(prepResObj);
                if (prepOk) {
                    resComp(prepResObj);
                } else {
                    prepFailed = true;
                }
                prepResObj->release();
            }
            accelUnlock(prepAccelObj);
        }
        if (prepAccelObj) { prepAccelObj->release(); prepAccelObj = nullptr; }
        if (prepFailed) {
            uint64_t seq = 0ull;
            if (should_log_res_prepare_failure(&seq)) {
                IORES_LOG("resource prepare failed [#%llu]: path=import res=%#llx parentRet=%#llx vm=%#llx allocBytes=%llu boSwizzle=%u bpe=%u dcc=%u geom=%ux%u pitch=%u",
                          static_cast<unsigned long long>(seq),
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(prepResKey)),
                          static_cast<unsigned long long>(0ull),
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(lazyVmSelf)),
                          static_cast<unsigned long long>(lazyAllocBytes),
                          static_cast<unsigned>(lazySwizzle),
                          static_cast<unsigned>(lazyBpe),
                          static_cast<unsigned>(lazyDcc),
                          static_cast<unsigned>(lazyWidth),
                          static_cast<unsigned>(lazyHeight),
                          static_cast<unsigned>(lazyVramPitch));
            }
        }
    }

    PagingSnap sn {};
    bool needPageon = false;
    bool needPublishWait = false;
    IOReturn errKr = kIOReturnSuccess;
    uint32_t errStatus = RDNA4N_IOACCEL_RES_OK;
    {
        bool permDenied = false;
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = lazyClientRes
            ? find_res_locked(lazyClientRes)
            : find_owned_res_locked(callerTask, in->iosurface_id, in->ioaccel_resource_id,
                                    in->width, in->height, in->bpr, &permDenied, /*allowLazyBo=*/false);
        if (!e || e->owner_task != callerTask || !e->bo || e->bo->vram.size == 0ull) {
            errStatus = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                   : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
            errKr = permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
        } else if (e->is_multiplane ||
                   is_multiplane_vidmem(e->plane_count, in->bpr, in->height, e->vm_len) ||
                   (e->sysmem_len != 0ull &&
                    is_multiplane_iosurface(e->plane_count, in->bpr, in->height, e->sysmem_len))) {
            e->is_multiplane = true;
            errStatus = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
            errKr = kIOReturnBadArgument;
        } else {
            GarnetSharedVramBo *bo = e->bo;
            uint32_t finalBpe = 0u;
            uint8_t finalSw = kSwizzleLinear;
            bool finalDcc = false;
            uint8_t finalDccMaxBlk = kDccMaxBlock256B;
            uint32_t finalPitch = wantLinLay.vramPitch;
            uint64_t finalMinSize = wantLinLay.allocSize;
            ImportSwizzleReject finalReject = ImportSwizzleReject::kNone;
            bool swOk = resolve_import_swizzle_dcc(kernelTiledOn, kernelDccOn,
                                                   clientAllowsTiled, clientAllowsDcc, clientPrefers128B,
                                                   true, bo->swizzle_mode, bo->dcc, bo->dcc_max_block,
                                                   in->width, in->height, in->bpr,
                                                   &finalBpe, &finalSw, &finalDcc, &finalDccMaxBlk,
                                                   &finalReject);
            if (swOk && finalSw == kSwizzle64k2d) {
                const Tiled64k2dLayout tlay = compute_tiled_64k_2d_layout(
                    in->width, in->height, in->bpr, finalBpe, e->sysmem_len, e->plane_count);
                if (!tlay.ok || (bo->gpu_mc & (kTiled64kAlign - 1ull)) != 0ull) {
                    swOk = false;
                } else if (finalDcc && bo->size > kDccGartWindowBytes) {
                    swOk = false;
                } else {
                    finalPitch = tlay.vramPitch;
                    finalMinSize = tlay.allocSize;
                }
            }
            if (!swOk || finalMinSize > bo->size) {
                if (!swOk && import_swizzle_reject_is_unsupported(finalReject)) {
                    mismatchReject = true;
                    mismatchReason = finalReject;
                    mismatchBoSw = bo->swizzle_mode;
                    mismatchBoDcc = bo->dcc;
                    errStatus = RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED;
                    errKr = kIOReturnUnsupported;
                } else {
                    errStatus = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                    errKr = kIOReturnBadArgument;
                }
            } else {
            if (e->surf_ptr && bo->display_index == PrimarySurfaceSet::kUnknownDisp) {
                const uint32_t di = gPrimarySurfaces.display_index(
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e->surf_ptr)));
                if (di != PrimarySurfaceSet::kUnknownDisp) {
                    bo->display_index = di;
                    bo->primary_plane = (di == 0u);
                }
            }
            const bool writableImport = (in->flags & RDNA4N_IOACCEL_IMPORT_F_WRITABLE) != 0u;
            if (!same_proc_uid(bo->owner_uid, callerUid)) {
                bo->was_shared = true;
                if (writableImport) {
                    bo->owner_uid = 0ull;
                    bo->owner_pid = 0;
                }
            }
            e->resource_id  = in->ioaccel_resource_id;
            e->iosurface_id = in->iosurface_id;
            e->width        = in->width;
            e->height       = in->height;
            e->surf_bpr     = in->bpr;
            e->vram_pitch   = finalPitch;

            bo->iosurface_id = in->iosurface_id;
            bo->width        = in->width;
            bo->height       = in->height;
            bo->surf_bpr     = in->bpr;
            bo->vram_pitch   = finalPitch;
            if (e->plane_count != 0u && bo->plane_count == 0u) bo->plane_count = e->plane_count;
            if (finalBpe != 0u) bo->bpe = static_cast<uint8_t>(finalBpe);

            if (lazyBo == bo) {
                // Reuse the +1 caller ref already returned by ensure_vram_bo_unlocked.
                sn.pin_already_retained_bo_locked(lazyBo);
                lazyBo = nullptr;
            } else {
                sn.pin_bo_locked(bo); // Retained across pageon + transferred to Session BO handle on success.
            }
            sn.retain_md_locked(e->md_ptr);
            sn.gpu_mc       = bo->gpu_mc;
            sn.size         = bo->size;
            sn.vram_pitch   = bo->vram_pitch;
            sn.surf_bpr     = bo->surf_bpr;
            sn.width        = bo->width;
            sn.height       = bo->height;
            sn.plane_count  = bo->plane_count ? bo->plane_count : e->plane_count;
            sn.swizzle_mode  = bo->swizzle_mode;
            sn.bpe           = bo->bpe ? bo->bpe : 4u;
            sn.dcc           = bo->dcc;
            sn.dcc_max_block = bo->dcc_max_block;
            sn.vis           = bo->vis;
            sn.gpu_dirty     = bo->gpu_dirty;
            sn.vram_valid    = bo->vram_valid;
            sn.last_seed     = bo->last_synced_seed;
            sn.write_gen     = bo->write_gen;
            sn.prod_sess     = bo->producer_session_token;
            sn.prod_synch    = bo->producer_syncobj_h;
            sn.prod_val      = bo->producer_fence_value;
            sn.prod_gfx      = bo->producer_gfx_seq;
            sn.prod_kcq      = bo->producer_kcq_seq;

            const bool expectCpu = (in->flags & RDNA4N_IOACCEL_IMPORT_F_EXPECT_CPU_CONTENTS) != 0u;
            const uint32_t pubInflight = __atomic_load_n(&bo->publish_dirty_inflight, __ATOMIC_ACQUIRE);
            needPublishWait = expectCpu && bo->vram_valid && (pubInflight > 0u);
            needPageon = should_pageon_for_seed(expectCpu, bo->vram_valid, bo->gpu_dirty,
                                                pubInflight, in->cur_seed, bo->last_synced_seed);
            }
        }
    }
    if (lazyBo) {
        release_bo_internal(lazyBo, n1c_hung());
        lazyBo = nullptr;
    }
    if (errKr != kIOReturnSuccess) {
        if (mismatchReject) {
            uint64_t seq = 0ull;
            if (should_log_import_mismatch(&seq)) {
                IORES_LOG("import unsupported swizzle/DCC mismatch [#%llu]: reason=%u ios=%u %ux%u bpr=%u boSw=%u boDcc=%u clientTiled=%u clientDcc=%u",
                          static_cast<unsigned long long>(seq),
                          static_cast<unsigned>(mismatchReason), in->iosurface_id,
                          in->width, in->height, in->bpr,
                          static_cast<unsigned>(mismatchBoSw), mismatchBoDcc ? 1u : 0u,
                          clientAllowsTiled ? 1u : 0u, clientAllowsDcc ? 1u : 0u);
            }
        }
        out->status = errStatus;
        return errKr;
    }

    if (needPublishWait && sn.bo) {
        wait_publish_dirty_quiesce_unlocked(sn.bo);
        const bool expectCpu = (in->flags & RDNA4N_IOACCEL_IMPORT_F_EXPECT_CPU_CONTENTS) != 0u;
        ScopedLock lk(gResRegLock);
        sn.gpu_dirty  = sn.bo->gpu_dirty;
        sn.vram_valid = sn.bo->vram_valid;
        sn.last_seed  = sn.bo->last_synced_seed;
        sn.write_gen  = sn.bo->write_gen;
        sn.prod_sess  = sn.bo->producer_session_token;
        sn.prod_synch = sn.bo->producer_syncobj_h;
        sn.prod_val   = sn.bo->producer_fence_value;
        sn.prod_gfx   = sn.bo->producer_gfx_seq;
        sn.prod_kcq   = sn.bo->producer_kcq_seq;
        const uint32_t pubInflight = __atomic_load_n(&sn.bo->publish_dirty_inflight, __ATOMIC_ACQUIRE);
        needPageon = should_pageon_for_seed(expectCpu, sn.bo->vram_valid, sn.bo->gpu_dirty,
                                            pubInflight, in->cur_seed, sn.bo->last_synced_seed);
    }

    // Run on-demand SDMA pageon strictly OUTSIDE gResRegLock and Session::lock,
    // waiting for any in-flight GPU producer fence before touching VRAM.
    bool didPageon = false;
    if (needPageon) {
        const IOReturn wkr = wait_producer_bounded(sn);
        if (wkr != kIOReturnSuccess) {
            sn.release_md();
            sn.unpin_bo_io_unlocked();
            release_bo_internal(sn.bo, n1c_hung());
            out->status = RDNA4N_IOACCEL_RES_ERR_SDMA;
            return wkr;
        }
        const IOReturn pkr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didPageon);
        sn.release_md();
        if (pkr != kIOReturnSuccess || !didPageon) {
            sn.unpin_bo_io_unlocked();
            release_bo_internal(sn.bo, n1c_hung());
            out->status = RDNA4N_IOACCEL_RES_ERR_SDMA;
            return pkr != kIOReturnSuccess ? pkr : kIOReturnNotReady;
        }
        ScopedLock lk(gResRegLock);
        if (sn.bo->write_gen == sn.write_gen) {
            sn.bo->last_synced_seed = advance_synced_seed(sn.bo->last_synced_seed, in->cur_seed);
            sn.bo->gpu_dirty = false;
        }
        sn.bo->vram_valid = true;
    } else {
        sn.release_md();
    }

    // Install standard refcounted Session BO alias slot (1..RDNA4N_MAX_BOS-1).
    Session *s = session_acquire(ref);
    if (!s) {
        sn.unpin_bo_io_unlocked();
        release_bo_internal(sn.bo, n1c_hung());
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return kIOReturnNotOpen;
    }
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        sn.unpin_bo_io_unlocked();
        release_bo_internal(sn.bo, n1c_hung());
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return gateRc;
    }

    const uint32_t handle = session_alloc_bo_handle(s);
    if (handle == 0u) {
        IOLockUnlock(s->lock);
        sn.unpin_bo_io_unlocked();
        release_bo_internal(sn.bo, n1c_hung());
        out->status = RDNA4N_IOACCEL_RES_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    Bo &b = s->bo[handle];
    b = Bo {};
    b.kind         = sn.vis ? kBoVis : kBoHi;
    b.mc           = sn.gpu_mc;
    b.size         = sn.size;
    b.flags        = RDNA4N_GEM_VRAM_CLEARED | RDNA4N_GEM_VM_ALWAYS_VALID |
                     (sn.dcc ? RDNA4N_GEM_GFX12_DCC : 0ull);
    b.dcc          = sn.dcc ? 1u : 0u;
    retain_bo(sn.bo);       // Keep +1 ref across post-unlock gResRegLock readback (IOUserClientDefaultLocking=false).
    __atomic_add_fetch(&sn.bo->session_refcnt, 1u, __ATOMIC_ACQ_REL);
    b.sharedVramBo = sn.bo; // Ownership of original +1 ref transfers to Session BO slot.
    IOLockUnlock(s->lock);

    uint64_t safeFenceTok = 0ull;
    uint64_t safeFenceVal = 0ull;
    resolve_safe_producer_fence_unlocked(sn.bo, &safeFenceTok, &safeFenceVal);

    {
        ScopedLock lk(gResRegLock);
        sn.unpin_bo_io_locked();
        out->bo_handle          = handle;
        out->vram_pitch         = sn.bo->vram_pitch;
        out->bo_size            = sn.bo->size;
        out->fence_export_token = safeFenceTok;
        out->fence_value        = safeFenceVal;
        out->synced_seed        = sn.bo->last_synced_seed;
        out->status             = encode_import_status(
            RDNA4N_IOACCEL_RES_OK, sn.bo->swizzle_mode, sn.bo->dcc, sn.bo->dcc_max_block, didPageon);
    }
    release_bo_internal(sn.bo, n1c_hung());
    return kIOReturnSuccess;
}

IOReturn handle_sync_state(const N1cRef &ref, task_t callerTask,
                           const rdna4n_ioaccel_res_sync_in *in,
                           rdna4n_ioaccel_res_sync_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    if (in->iosurface_id == 0u || in->ioaccel_resource_id == 0u) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    if (in->op != RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE &&
        in->op != RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    const bool hasSyncobj = (in->flags & RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ) != 0u;
    const bool hasToken   = (in->flags & RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN) != 0u;
    const bool skipPageon = (in->op == RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED) &&
                            ((in->flags & RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON) != 0u);
    const bool forWrite   = (in->op == RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED) &&
                            ((in->flags & RDNA4N_IOACCEL_SYNC_F_FOR_WRITE) != 0u);
    const uint32_t validFlags = (in->op == RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED)
        ? (RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ | RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN |
           RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON | RDNA4N_IOACCEL_SYNC_F_FOR_WRITE)
        : (RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ | RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN);
    if ((hasSyncobj && hasToken) || (in->flags & ~validFlags) != 0u) {
        out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    // Always service already-tracked BOs even if gProber latches kFailed mid-boot.
    if (!boot_enabled() || n1c_hung()) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return kIOReturnUnsupported;
    }

    ScopedPmAccess pm;
    if (!pm.entered) {
        out->status = RDNA4N_IOACCEL_RES_ERR_DISABLED;
        return pm.status;
    }
    ensure_locks();
    if (!gResRegLock) {
        out->status = RDNA4N_IOACCEL_RES_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    if (in->op == RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE) {
        uint64_t resolvedToken = 0ull;
        const uint64_t sessTok = make_session_token(ref);
        if (hasSyncobj) {
            if (in->syncobj_handle == 0u || !gTimelineMgr.isReady()) {
                out->status = RDNA4N_IOACCEL_RES_ERR_BAD_ARG;
                return kIOReturnBadArgument;
            }
            const kern_return_t fkr = gTimelineMgr.resolveFenceToken(
                sessTok, in->syncobj_handle, &resolvedToken);
            if (fkr != kIOReturnSuccess || resolvedToken == 0ull) {
                out->status = RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
                return (fkr != kIOReturnSuccess) ? fkr : kIOReturnNotFound;
            }
        } else if (hasToken) {
            resolvedToken = in->fence_export_token;
        }

        const uint64_t callerUid = current_proc_uid();
        const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        const uint64_t curKcq = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);

        bool permDenied = false;
        void *dirtyResKey = nullptr;
        uint64_t dirtyResSeq = 0ull;
        OSObject *dirtyAccelObj = nullptr;
        OSObject *surfObj = nullptr;
        GarnetSharedVramBo *dirtyBo = nullptr;
        uint64_t myWriteGen = 0ull;
        {
            ScopedLock lk(gResRegLock);
            GarnetResEntry *e = find_owned_res_locked(
                callerTask, in->iosurface_id, in->ioaccel_resource_id, 0u, 0u, 0u, &permDenied);
            if (!e || !e->bo || e->bo->vram.size == 0ull) {
                out->status = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                         : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
                return permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
            }
            GarnetSharedVramBo *bo = e->bo;
            if (e->surf_ptr && bo->display_index == PrimarySurfaceSet::kUnknownDisp) {
                const uint32_t di = gPrimarySurfaces.display_index(
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e->surf_ptr)));
                if (di != PrimarySurfaceSet::kUnknownDisp) {
                    bo->display_index = di;
                    bo->primary_plane = (di == 0u);
                }
            }
            if (!same_proc_uid(bo->owner_uid, callerUid)) {
                bo->was_shared = true;
                bo->owner_uid  = 0ull;
                bo->owner_pid  = 0;
            }
            bo->gpu_dirty              = true;
            bo->vram_valid             = true;
            bo->last_synced_seed       = advance_synced_seed(bo->last_synced_seed, in->cur_seed);
            bo->write_gen             += 1ull;
            myWriteGen                 = bo->write_gen;
            bo->producer_fence_token   = resolvedToken;
            bo->producer_fence_value   = (hasSyncobj || hasToken) ? in->fence_value : 0ull;
            bo->producer_session_token = hasSyncobj ? sessTok : 0ull;
            bo->producer_syncobj_h     = hasSyncobj ? in->syncobj_handle : 0u;
            bo->producer_gfx_seq       = curGfx;
            bo->producer_kcq_seq       = curKcq;

            out->fence_export_token = bo->producer_fence_token;
            out->fence_value        = bo->producer_fence_value;
            out->synced_seed        = bo->last_synced_seed;
            out->flags              = RDNA4N_IOACCEL_SYNC_F_GPU_DIRTY |
                                      RDNA4N_IOACCEL_SYNC_F_VRAM_VALID |
                                      display_plane_sync_flags(bo->primary_plane, bo->display_index,
                                                               RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE,
                                                               RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE);
            out->status             = RDNA4N_IOACCEL_RES_OK;

            if (gMeta.resLifecycleReady && e->res_self && e->accel_ptr && e->seq != 0ull) {
                // Never call non-atomic IOAccelResource2::retain() outside acceleratorLock();
                // retain only IOService-derived accel_ptr (atomic) + snapshot (res_self, seq).
                dirtyResKey   = e->res_self;
                dirtyResSeq   = e->seq;
                dirtyAccelObj = static_cast<OSObject *>(e->accel_ptr);
                dirtyAccelObj->retain();
                retain_bo(bo);
                dirtyBo = bo;
                __atomic_add_fetch(&bo->publish_dirty_inflight, 1u, __ATOMIC_ACQ_REL);
                if (e->surf_ptr) {
                    surfObj = static_cast<OSObject *>(e->surf_ptr);
                    surfObj->retain();
                }
            }
        }

        // Notify IOSurfaceDeviceCache::setCurrent() + mark A's dirty-level bits via
        // IOAccelResource2::dirtyLevel(0, 0) strictly INSIDE IOGraphicsAccelerator2::acceleratorLock()
        // and OUTSIDE all Garnet locks (strict lock order: acceleratorLock -> gResRegLock).
        // Because publish_dirty_inflight > 0 across this window, concurrent IMPORT/SYNC_SEED
        // serialize and never fire a spurious SDMA pageon from stale CPU SysMem before postSeed.
        if (dirtyResKey && dirtyAccelObj && dirtyBo) {
            const auto accelLock   = reinterpret_cast<AccelLockFn>(static_cast<uintptr_t>(gMeta.accelLockFn));
            const auto accelUnlock = reinterpret_cast<AccelLockFn>(static_cast<uintptr_t>(gMeta.accelUnlockFn));
            const auto resDirty    = reinterpret_cast<ResDirtyLevelFn>(
                static_cast<uintptr_t>(gMeta.resDirtyLevelFn));
            bool calledDirty = false;
            accelLock(dirtyAccelObj);
            OSObject *dirtyResObj = nullptr;
            {
                ScopedLock lk(gResRegLock);
                GarnetResEntry *e2 = find_res_locked(dirtyResKey);
                if (e2 && res_entry_matches_token(e2->inUse, e2->res_self, e2->seq, e2->accel_ptr,
                                                  dirtyResKey, dirtyResSeq, dirtyAccelObj)) {
                    dirtyResObj = static_cast<OSObject *>(dirtyResKey);
                    dirtyResObj->retain();
                }
            }
            if (dirtyResObj) {
                resDirty(dirtyResObj, 0u, 0u);
                dirtyResObj->release();
                calledDirty = true;
            }
            accelUnlock(dirtyAccelObj);
            dirtyAccelObj->release();

            uint32_t postSeed = 0u;
            if (calledDirty && surfObj && gMeta.surfGetSeedFn != 0ull) {
                const auto getSeed = reinterpret_cast<SurfU32GetterFn>(
                    static_cast<uintptr_t>(gMeta.surfGetSeedFn));
                postSeed = getSeed(surfObj);
            }
            {
                ScopedLock lk(gResRegLock);
                if (postSeed != 0u) {
                    dirtyBo->last_synced_seed = advance_synced_seed(dirtyBo->last_synced_seed, postSeed);
                    if (dirtyBo->write_gen == myWriteGen) {
                        out->synced_seed = dirtyBo->last_synced_seed;
                    }
                }
                __atomic_sub_fetch(&dirtyBo->publish_dirty_inflight, 1u, __ATOMIC_ACQ_REL);
            }
            if (surfObj) surfObj->release();
            release_bo_internal(dirtyBo, n1c_hung());
        }
        return kIOReturnSuccess;
    }

    // RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED
    const uint64_t callerUid = current_proc_uid();
    PagingSnap sn {};
    bool needPageon = false;
    bool needPublishWait = false;
    bool isDisplayPlane = false;
    bool permDenied = false;
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_owned_res_locked(
            callerTask, in->iosurface_id, in->ioaccel_resource_id, 0u, 0u, 0u, &permDenied);
        if (!e || !e->bo || e->bo->vram.size == 0ull) {
            out->status = permDenied ? RDNA4N_IOACCEL_RES_ERR_NOT_PERM
                                     : RDNA4N_IOACCEL_RES_ERR_NOT_FOUND;
            return permDenied ? kIOReturnNotPrivileged : kIOReturnNotFound;
        }
        GarnetSharedVramBo *bo = e->bo;
        if (e->surf_ptr && bo->display_index == PrimarySurfaceSet::kUnknownDisp) {
            const uint32_t di = gPrimarySurfaces.display_index(
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(e->surf_ptr)));
            if (di != PrimarySurfaceSet::kUnknownDisp) {
                bo->display_index = di;
                bo->primary_plane = (di == 0u);
            }
        }
        if (!same_proc_uid(bo->owner_uid, callerUid)) {
            bo->was_shared = true;
        }
        sn.pin_bo_locked(bo);
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc        = bo->gpu_mc;
        sn.size          = bo->size;
        sn.vram_pitch    = bo->vram_pitch ? bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr      = bo->surf_bpr ? bo->surf_bpr : e->surf_bpr;
        sn.width         = bo->width ? bo->width : e->width;
        sn.height        = bo->height ? bo->height : e->height;
        sn.plane_count   = bo->plane_count ? bo->plane_count : e->plane_count;
        sn.swizzle_mode  = bo->swizzle_mode;
        sn.bpe           = bo->bpe ? bo->bpe : 4u;
        sn.dcc           = bo->dcc;
        sn.dcc_max_block = bo->dcc_max_block;
        sn.vis           = bo->vis;
        sn.gpu_dirty     = bo->gpu_dirty;
        sn.vram_valid    = bo->vram_valid;
        sn.last_seed     = bo->last_synced_seed;
        sn.write_gen     = bo->write_gen;
        sn.prod_sess     = bo->producer_session_token;
        sn.prod_synch    = bo->producer_syncobj_h;
        sn.prod_val      = bo->producer_fence_value;
        sn.prod_gfx      = bo->producer_gfx_seq;
        sn.prod_kcq      = bo->producer_kcq_seq;
        isDisplayPlane   = bo->primary_plane || (bo->display_index != PrimarySurfaceSet::kUnknownDisp);

        const uint32_t pubInflight = __atomic_load_n(&bo->publish_dirty_inflight, __ATOMIC_ACQUIRE);
        needPublishWait = !skipPageon && bo->vram_valid && (pubInflight > 0u);
        needPageon = should_pageon_for_seed(!skipPageon, bo->vram_valid, bo->gpu_dirty,
                                            pubInflight, in->cur_seed, bo->last_synced_seed);
    }

    if (needPublishWait && sn.bo) {
        wait_publish_dirty_quiesce_unlocked(sn.bo);
        ScopedLock lk(gResRegLock);
        sn.gpu_dirty  = sn.bo->gpu_dirty;
        sn.vram_valid = sn.bo->vram_valid;
        sn.last_seed  = sn.bo->last_synced_seed;
        sn.write_gen  = sn.bo->write_gen;
        sn.prod_sess  = sn.bo->producer_session_token;
        sn.prod_synch = sn.bo->producer_syncobj_h;
        sn.prod_val   = sn.bo->producer_fence_value;
        sn.prod_gfx   = sn.bo->producer_gfx_seq;
        sn.prod_kcq   = sn.bo->producer_kcq_seq;
        const uint32_t pubInflight = __atomic_load_n(&sn.bo->publish_dirty_inflight, __ATOMIC_ACQUIRE);
        needPageon = should_pageon_for_seed(!skipPageon, sn.bo->vram_valid, sn.bo->gpu_dirty,
                                            pubInflight, in->cur_seed, sn.bo->last_synced_seed);
    }

    bool didPageon = false;
    if (needPageon) {
        const IOReturn wkr = wait_producer_bounded(sn);
        if (wkr != kIOReturnSuccess) {
            sn.release_md();
            sn.unpin_bo_io_unlocked();
            release_bo_internal(sn.bo, n1c_hung());
            out->status = RDNA4N_IOACCEL_RES_ERR_SDMA;
            return wkr;
        }
        const IOReturn pkr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didPageon);
        sn.release_md();
        if (pkr != kIOReturnSuccess || !didPageon) {
            sn.unpin_bo_io_unlocked();
            release_bo_internal(sn.bo, n1c_hung());
            out->status = RDNA4N_IOACCEL_RES_ERR_SDMA;
            return pkr != kIOReturnSuccess ? pkr : kIOReturnNotReady;
        }
        ScopedLock lk(gResRegLock);
        if (sn.bo->write_gen == sn.write_gen) {
            sn.bo->last_synced_seed = advance_synced_seed(sn.bo->last_synced_seed, in->cur_seed);
            sn.bo->gpu_dirty = false;
        }
        sn.bo->vram_valid = true;
    } else {
        sn.release_md();
    }

    // Fence GPU writers targeting a display swapchain BO against active HUBP scanout
    // retirement (primary or secondary head) strictly outside gResRegLock.
    if (forWrite && isDisplayPlane && sn.bo) {
        (void)rdna4disp_bo_wait_scanout_retire(sn.bo, 40ull * 1000000ull);
    }

    uint64_t safeFenceTok = 0ull;
    uint64_t safeFenceVal = 0ull;
    resolve_safe_producer_fence_unlocked(sn.bo, &safeFenceTok, &safeFenceVal);

    bool deliveredPrimary = false;
    {
        ScopedLock lk(gResRegLock);
        sn.unpin_bo_io_locked();
        const uint32_t dispFlags = display_plane_sync_flags(
            sn.bo->primary_plane, sn.bo->display_index,
            RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE,
            RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE);
        deliveredPrimary        = (dispFlags & RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE) != 0u;
        out->fence_export_token = safeFenceTok;
        out->fence_value        = safeFenceVal;
        out->synced_seed        = sn.bo->last_synced_seed;
        out->flags              = (didPageon ? RDNA4N_IOACCEL_SYNC_F_PAGEON_DONE : 0u) |
                                  dispFlags |
                                  (sn.bo->gpu_dirty ? RDNA4N_IOACCEL_SYNC_F_GPU_DIRTY : 0u) |
                                  (sn.bo->vram_valid ? RDNA4N_IOACCEL_SYNC_F_VRAM_VALID : 0u);
        out->status             = RDNA4N_IOACCEL_RES_OK;
    }
    if (deliveredPrimary &&
        __atomic_exchange_n(&gPrimarySyncLogged, 1u, __ATOMIC_ACQ_REL) == 0u) {
        IORES_LOG("primary DisplayPipe flag delivered to shared VRAM client");
    }
    release_bo_internal(sn.bo, n1c_hung());
    return kIOReturnSuccess;
}

void release_shared_bo(void *sharedBoPtr, bool leak) {
    auto *bo = static_cast<GarnetSharedVramBo *>(sharedBoPtr);
    if (bo) {
        uint32_t cur = __atomic_load_n(&bo->session_refcnt, __ATOMIC_ACQUIRE);
        while (cur > 0u && !__atomic_compare_exchange_n(
                   &bo->session_refcnt, &cur, cur - 1u, false,
                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
    }
    release_bo_internal(bo, leak);
}

namespace {

GarnetResEntry *find_scanout_res_locked(void *resPtr, void *surfPtr) {
    if (resPtr) {
        if (GarnetResEntry *e = find_res_locked(resPtr)) {
            if (e->bo) return e;
        }
    }
    if (surfPtr && gResTable) {
        GarnetResEntry *best = nullptr;
        for (uint32_t i = 0u; i < gResEnd.value; ++i) {
            GarnetResEntry &cand = gResTable[i];
            if (!cand.inUse || !cand.bo || cand.surf_ptr != surfPtr) continue;
            if (!best || cand.seq >= best->seq) {
                best = &cand;
            }
        }
        if (best) return best;
    }
    return nullptr;
}

} // namespace

bool lookup_scanout_bo_for_res(void *resPtr, void *surfPtr, ScanoutBoSnap *out) {
    if (!out) return false;
    *out = ScanoutBoSnap {};
    if (!is_enabled() || !gResRegLock || !gResTable || (!resPtr && !surfPtr)) {
        return false;
    }

    GarnetSharedVramBo *bo = nullptr;
    OSObject *surfObj = nullptr;
    bool needPublishWait = false;
    auto fillDynamicLocked = [](const GarnetSharedVramBo *src, ScanoutBoSnap *dst) {
        dst->vram_valid  = src->vram_valid;
        dst->gpu_dirty   = src->gpu_dirty;
        dst->synced_seed = src->last_synced_seed;
        dst->write_gen   = src->write_gen;
        const bool seqReady = (src->producer_syncobj_h == 0u) &&
                              (src->producer_gfx_seq <= gfx_seq_read()) &&
                              (src->producer_kcq_seq <= kcq_seq_read());
        dst->producer_ready = (!src->gpu_dirty) ||
                              (src->producer_signaled_gen >= src->write_gen && src->write_gen != 0ull) ||
                              seqReady;
    };
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_scanout_res_locked(resPtr, surfPtr);
        if (!e || !e->bo || e->bo->purged || e->bo->vram.size == 0ull) return false;
        bo = e->bo;
        retain_bo(bo);
        __atomic_add_fetch(&bo->scanout_pin_cnt, 1u, __ATOMIC_ACQ_REL);
        out->bo_token     = bo;
        out->gpu_mc       = bo->gpu_mc;
        out->size         = bo->size;
        out->vram_pitch   = bo->vram_pitch ? bo->vram_pitch : e->vram_pitch;
        out->width        = bo->width ? bo->width : e->width;
        out->height       = bo->height ? bo->height : e->height;
        out->surf_bpr     = bo->surf_bpr ? bo->surf_bpr : e->surf_bpr;
        out->iosurface_id = bo->iosurface_id ? bo->iosurface_id : e->iosurface_id;
        out->vis            = bo->vis;
        out->swizzle_mode   = bo->swizzle_mode;
        out->dcc            = bo->dcc;
        out->dcc_max_block  = bo->dcc_max_block;
        fillDynamicLocked(bo, out);
        needPublishWait = bo->vram_valid &&
                          (__atomic_load_n(&bo->publish_dirty_inflight, __ATOMIC_ACQUIRE) > 0u);
        if (e->surf_ptr && gMeta.surfGetSeedFn != 0ull) {
            surfObj = static_cast<OSObject *>(e->surf_ptr);
            surfObj->retain();
        }
    }

    if (needPublishWait && bo) {
        wait_publish_dirty_quiesce_unlocked(bo);
        ScopedLock lk(gResRegLock);
        fillDynamicLocked(bo, out);
    }

    if (surfObj && gMeta.surfGetSeedFn != 0ull) {
        const auto getSeed = reinterpret_cast<SurfU32GetterFn>(
            static_cast<uintptr_t>(gMeta.surfGetSeedFn));
        out->live_seed  = getSeed(surfObj);
        out->seed_known = true;
    }
    if (surfObj) surfObj->release();
    return true;
}

bool prepare_scanout_bo_for_res(void *resPtr, void *surfPtr,
                                bool *outDidPageon,
                                bool *outProducerBusy) {
    if (outDidPageon) *outDidPageon = false;
    if (outProducerBusy) *outProducerBusy = false;
    if (!is_enabled() || !gResRegLock || !gResTable || (!resPtr && !surfPtr)) {
        return false;
    }

    PagingSnap sn {};
    OSObject *surfObj = nullptr;
    uint32_t pubInflight = 0u;
    auto refreshSnapLocked = [](PagingSnap *dst, uint32_t *outPubInflight) {
        const GarnetSharedVramBo *src = dst->bo;
        dst->vram_valid = src->vram_valid;
        dst->gpu_dirty  = src->gpu_dirty;
        dst->last_seed  = src->last_synced_seed;
        dst->write_gen  = src->write_gen;
        dst->prod_sess  = src->producer_session_token;
        dst->prod_synch = src->producer_syncobj_h;
        dst->prod_val   = src->producer_fence_value;
        dst->prod_gfx   = src->producer_gfx_seq;
        dst->prod_kcq   = src->producer_kcq_seq;
        if (outPubInflight) {
            *outPubInflight = __atomic_load_n(&src->publish_dirty_inflight, __ATOMIC_ACQUIRE);
        }
    };
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_scanout_res_locked(resPtr, surfPtr);
        if (!e || !e->bo || e->bo->purged || e->bo->vram.size == 0ull) return false;
        GarnetSharedVramBo *bo = e->bo;
        sn.pin_bo_locked(bo);
        sn.retain_md_locked(e->md_ptr);
        sn.gpu_mc       = bo->gpu_mc;
        sn.size         = bo->size;
        sn.vram_pitch   = bo->vram_pitch ? bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr     = bo->surf_bpr ? bo->surf_bpr : e->surf_bpr;
        sn.width        = bo->width ? bo->width : e->width;
        sn.height       = bo->height ? bo->height : e->height;
        sn.plane_count  = bo->plane_count ? bo->plane_count : e->plane_count;
        sn.swizzle_mode  = bo->swizzle_mode;
        sn.bpe           = bo->bpe ? bo->bpe : 4u;
        sn.dcc           = bo->dcc;
        sn.dcc_max_block = bo->dcc_max_block;
        sn.vis           = bo->vis;
        refreshSnapLocked(&sn, &pubInflight);
        if (e->surf_ptr && gMeta.surfGetSeedFn != 0ull) {
            surfObj = static_cast<OSObject *>(e->surf_ptr);
            surfObj->retain();
        }
    }

    if (sn.vram_valid && pubInflight > 0u) {
        wait_publish_dirty_quiesce_unlocked(sn.bo);
        ScopedLock lk(gResRegLock);
        refreshSnapLocked(&sn, &pubInflight);
    }

    // Bound producer wait to 1 vblank (~16 ms); caller holds frontbuffer or falls back on timeout.
    if (sn.gpu_dirty) {
        const IOReturn wkr = wait_producer_bounded(sn, kScanoutProducerWaitNs);
        if (wkr != kIOReturnSuccess) {
            if (outProducerBusy) *outProducerBusy = true;
            if (surfObj) surfObj->release();
            sn.release_md();
            sn.unpin_bo_io_unlocked();
            release_bo_internal(sn.bo, n1c_hung());
            return false;
        }
        ScopedLock lk(gResRegLock);
        if (sn.bo->write_gen == sn.write_gen && sn.write_gen != 0ull &&
            sn.bo->producer_signaled_gen < sn.write_gen) {
            sn.bo->producer_signaled_gen = sn.write_gen;
        }
        refreshSnapLocked(&sn, &pubInflight);
    }

    if (sn.vram_valid && pubInflight > 0u) {
        wait_publish_dirty_quiesce_unlocked(sn.bo);
        ScopedLock lk(gResRegLock);
        refreshSnapLocked(&sn, &pubInflight);
    }

    // Invoked unlocked outside gResRegLock: IOSurface::getUnlockSeed reads an atomic seed.
    bool seedKnown = false;
    uint32_t liveSeed = 0u;
    if (surfObj && gMeta.surfGetSeedFn != 0ull) {
        const auto getSeed = reinterpret_cast<SurfU32GetterFn>(
            static_cast<uintptr_t>(gMeta.surfGetSeedFn));
        liveSeed = getSeed(surfObj);
        seedKnown = true;
    }
    if (surfObj) surfObj->release();

    // Re-check write_gen and publish_dirty_inflight under gResRegLock before deciding pageon
    // so a concurrent PUBLISH_WRITE can never be overwritten by stale SysMem.
    bool needSecondWait = false;
    {
        ScopedLock lk(gResRegLock);
        if (sn.bo->write_gen != sn.write_gen) {
            refreshSnapLocked(&sn, &pubInflight);
            needSecondWait = sn.gpu_dirty;
        } else {
            pubInflight = __atomic_load_n(&sn.bo->publish_dirty_inflight, __ATOMIC_ACQUIRE);
            sn.last_seed = sn.bo->last_synced_seed;
            sn.vram_valid = sn.bo->vram_valid;
            sn.gpu_dirty = sn.bo->gpu_dirty;
        }
    }
    if (needSecondWait) {
        const IOReturn wkr = wait_producer_bounded(sn, kScanoutProducerWaitNs);
        if (wkr != kIOReturnSuccess) {
            if (outProducerBusy) *outProducerBusy = true;
            sn.release_md();
            sn.unpin_bo_io_unlocked();
            release_bo_internal(sn.bo, n1c_hung());
            return false;
        }
        ScopedLock lk(gResRegLock);
        if (sn.bo->write_gen == sn.write_gen && sn.write_gen != 0ull &&
            sn.bo->producer_signaled_gen < sn.write_gen) {
            sn.bo->producer_signaled_gen = sn.write_gen;
        }
        refreshSnapLocked(&sn, &pubInflight);
    }

    bool ok = true;
    const bool needPageon = should_scanout_prepare_pageon(
        sn.vram_valid, sn.gpu_dirty, pubInflight, seedKnown, liveSeed, sn.last_seed);
    if (needPageon && sn.md != nullptr && sn.vram_pitch != 0u && sn.surf_bpr != 0u && sn.height != 0u) {
        bool didTransfer = false;
        const IOReturn pkr = execute_paging_unlocked(sn, /*vramToSys=*/false, &didTransfer);
        if (pkr == kIOReturnSuccess) {
            if (outDidPageon) *outDidPageon = didTransfer;
            ScopedLock lk(gResRegLock);
            if (sn.bo->write_gen == sn.write_gen) {
                sn.bo->vram_valid = true;
                if (seedKnown) {
                    sn.bo->last_synced_seed = advance_synced_seed(sn.bo->last_synced_seed, liveSeed);
                }
                if (didTransfer) sn.bo->gpu_dirty = false;
            }
        } else {
            ok = false;
        }
    }
    sn.release_md();
    sn.unpin_bo_io_unlocked();
    release_bo_internal(sn.bo, n1c_hung());
    return ok;
}

bool pageoff_scanout_bo_for_fallback(void *resPtr, void *surfPtr, void *mdPtr) {
    if (!is_enabled() || !gResRegLock || !gResTable || (!resPtr && !surfPtr)) {
        return false;
    }

    PagingSnap sn {};
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_scanout_res_locked(resPtr, surfPtr);
        if (!e || !e->bo) return false;
        GarnetSharedVramBo *bo = e->bo;
        if (bo->purged || bo->vram.size == 0ull || !bo->vram_valid || !bo->gpu_dirty) return false;
        void *const useMd = e->md_ptr ? e->md_ptr : mdPtr;
        if (!useMd) return false;
        sn.pin_bo_locked(bo);
        sn.retain_md_locked(useMd);
        sn.gpu_mc       = bo->gpu_mc;
        sn.size         = bo->size;
        sn.vram_pitch   = bo->vram_pitch ? bo->vram_pitch : e->vram_pitch;
        sn.surf_bpr     = bo->surf_bpr ? bo->surf_bpr : e->surf_bpr;
        sn.width        = bo->width ? bo->width : e->width;
        sn.height       = bo->height ? bo->height : e->height;
        sn.plane_count  = bo->plane_count ? bo->plane_count : e->plane_count;
        sn.swizzle_mode  = bo->swizzle_mode;
        sn.bpe           = bo->bpe ? bo->bpe : 4u;
        sn.dcc           = bo->dcc;
        sn.dcc_max_block = bo->dcc_max_block;
        sn.vis           = bo->vis;
        sn.vram_valid  = bo->vram_valid;
        sn.gpu_dirty   = bo->gpu_dirty;
        sn.write_gen   = bo->write_gen;
        sn.prod_sess   = bo->producer_session_token;
        sn.prod_synch  = bo->producer_syncobj_h;
        sn.prod_val    = bo->producer_fence_value;
        sn.prod_gfx    = bo->producer_gfx_seq;
        sn.prod_kcq    = bo->producer_kcq_seq;
    }

    // Strictly outside gResRegLock and Ranks 0..4: wait for GPU producer and pageoff VRAM -> SysMem.
    bool didTransfer = false;
    if (sn.md != nullptr && sn.vram_pitch != 0u && sn.surf_bpr != 0u && sn.height != 0u &&
        wait_producer_bounded(sn, kScanoutProducerWaitNs) == kIOReturnSuccess) {
        const IOReturn kr = execute_paging_unlocked(sn, /*vramToSys=*/true, &didTransfer);
        if (kr == kIOReturnSuccess) {
            ScopedLock lk(gResRegLock);
            if (sn.bo->write_gen == sn.write_gen) {
                if (sn.write_gen != 0ull && sn.bo->producer_signaled_gen < sn.write_gen) {
                    sn.bo->producer_signaled_gen = sn.write_gen;
                }
                if (didTransfer) sn.bo->gpu_dirty = false;
            }
        }
    }
    sn.release_md();
    sn.unpin_bo_io_unlocked();
    release_bo_internal(sn.bo, n1c_hung());
    return didTransfer;
}

void retain_scanout_bo(void *boToken) {
    auto *bo = static_cast<GarnetSharedVramBo *>(boToken);
    if (bo) {
        retain_bo(bo);
        __atomic_add_fetch(&bo->scanout_pin_cnt, 1u, __ATOMIC_ACQ_REL);
    }
}

void release_scanout_bo(void *boToken, bool leak) {
    auto *bo = static_cast<GarnetSharedVramBo *>(boToken);
    if (bo) {
        uint32_t cur = __atomic_load_n(&bo->scanout_pin_cnt, __ATOMIC_ACQUIRE);
        while (cur > 0u && !__atomic_compare_exchange_n(
                   &bo->scanout_pin_cnt, &cur, cur - 1u, false,
                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        }
    }
    release_bo_internal(bo, leak);
}

IOReturn ioaccel_res_set_purgeable(void *resSelf, uint32_t requestedState,
                                   uint32_t *outOldState) {
    if (outOldState) *outOldState = kPurgeNonVolatile;
    if (!resSelf || !is_valid_purge_state(requestedState)) {
        return kIOReturnBadArgument;
    }
    if (!gResRegLock || !gResTable) {
        return kIOReturnNotFound;
    }

    GarnetSharedVramBo *discardBo = nullptr;
    VRAMAllocation reclaimVram {};
    bool reclaimVis = false;
    bool reclaimDcc = false;
    uint64_t boKey = 0ull;
    IOReturn status = kIOReturnSuccess;
    {
        ScopedLock lk(gResRegLock);
        GarnetResEntry *e = find_res_locked(resSelf);
        if (!e || !e->bo) {
            return kIOReturnNotFound;
        }
        GarnetSharedVramBo *bo = e->bo;
        const bool umqMapped = (__atomic_load_n(&bo->session_refcnt, __ATOMIC_ACQUIRE) > 0u);
        const bool scanoutPinned =
            (__atomic_load_n(&bo->scanout_pin_cnt, __ATOMIC_ACQUIRE) > 0u) ||
            (bo->active_io_cnt > 0u) ||
            (__atomic_load_n(&bo->publish_dirty_inflight, __ATOMIC_ACQUIRE) > 0u) ||
            (bo->prepare_depth > 0u);
        const bool hasBackingVram = (bo->vram.size != 0ull);
        const PurgeableState cur { bo->purgeable_state, bo->purged };
        const PurgeTransitionResult tr = transition_purgeable_state(
            cur, requestedState, umqMapped, scanoutPinned, hasBackingVram);
        if (outOldState) *outOldState = tr.oldState;

        if (tr.action == PurgeAction::kInvalidRequest) {
            return kIOReturnBadArgument;
        }
        if (tr.action == PurgeAction::kRefuseMapped) {
            return kIOReturnBusy;
        }
        if (tr.action == PurgeAction::kDiscardNow) {
            reclaimVram = bo->vram;
            reclaimVis  = bo->vis;
            reclaimDcc  = bo->dcc;
            boKey       = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(bo));
            bo->vram    = VRAMAllocation {};
            bo->gpu_mc  = 0ull;
            bo->size    = 0ull;
            bo->vram_valid = false;
            bo->gpu_dirty  = false;
            bo->purged     = true;
            bo->purgeable_state = static_cast<uint8_t>(kPurgeEmpty);
            bo->producer_fence_token   = 0ull;
            bo->producer_fence_value   = 0ull;
            bo->producer_session_token = 0ull;
            bo->producer_syncobj_h     = 0u;
            gLiveSharedBos.unlink(bo);
            retain_bo(bo);
            discardBo = bo;
        } else {
            bo->purgeable_state = static_cast<uint8_t>(tr.newState);
            bo->purged          = tr.newPurged;
        }
    }

    // Reclaim backing VRAM and evict cached IOVA / DisplayVM entries strictly outside
    // gResRegLock and Ranks 0..4 (never wait on GPU fences or take lower-rank locks under gResRegLock).
    if (discardBo) {
        const bool hung = n1c_hung();
        iova_cache_invalidate_bo(boKey, hung);
        display_vm_evict_vram_bo(boKey, hung);
        reclaim_vram_allocation_unlocked(reclaimVram, reclaimVis, reclaimDcc, hung);
        release_bo_internal(discardBo, hung);
    }
    return status;
}

bool s3_collect_vram_ranges(S3PushRangeFn fn, void *ctx,
                            uint64_t *outDiscardedBytes,
                            uint32_t *outDiscardedBos) {
    if (outDiscardedBytes) *outDiscardedBytes = 0ull;
    if (outDiscardedBos)   *outDiscardedBos   = 0u;
    flush_recycle_pool_all();
    if (!fn || !gResRegLock) return true;
    // Snapshot every non-purgeable live GarnetSharedVramBo (including orphaned BOs whose
    // producer gVmTable slot was freed while a consumer session or gResTable still holds a
    // ref) under leaf gResRegLock, discarding Volatile/Empty BOs first during quiesced S3
    // without queueing SDMA copy ranges, then push preserved ranges outside the lock.
    uint32_t snapCap = 0u;
    {
        ScopedLock lk(gResRegLock);
        snapCap = gLiveSharedBos.count;
    }
    if (snapCap == 0u) return true;

    S3VramRangeSnap *snaps = nullptr;
    uint32_t count = 0u;
    uint64_t discardedBytes = 0ull;
    uint32_t discardedBos   = 0u;
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        const uint32_t allocCap = (snapCap < 64u) ? 64u : snapCap;
        snaps = static_cast<S3VramRangeSnap *>(IOMalloc(sizeof(S3VramRangeSnap) * allocCap));
        if (!snaps) return false;
        count = 0u;
        bool fit = true;
        uint32_t liveNow = 0u;
        {
            ScopedLock lk(gResRegLock);
            liveNow = gLiveSharedBos.count;
            for (const GarnetSharedVramBo *bo = gLiveSharedBos.head; bo; bo = bo->live_next) {
                const bool scanoutPinned = (__atomic_load_n(&bo->scanout_pin_cnt, __ATOMIC_ACQUIRE) > 0u);
                const PurgeableState pst { bo->purgeable_state, bo->purged };
                const S3SharedBoSelectResult sel = classify_shared_bo_for_s3(
                    pst, scanoutPinned, /*s3Quiesced=*/true, bo->size, bo->vram.size);
                if (!sel.pushRange) continue;
                if (!s3_vram_range_merge_or_append(snaps, allocCap, &count,
                                                   bo->gpu_mc, bo->size, !bo->vis,
                                                   bo->dcc, bo->dcc_max_block)) {
                    fit = false;
                    break;
                }
            }
            if (fit) {
                for (GarnetSharedVramBo *bo = gLiveSharedBos.head; bo; bo = bo->live_next) {
                    const bool scanoutPinned = (__atomic_load_n(&bo->scanout_pin_cnt, __ATOMIC_ACQUIRE) > 0u);
                    const PurgeableState pst { bo->purgeable_state, bo->purged };
                    const S3SharedBoSelectResult sel = classify_shared_bo_for_s3(
                        pst, scanoutPinned, /*s3Quiesced=*/true, bo->size, bo->vram.size);
                    if (sel.markPurged) {
                        bo->purged     = true;
                        bo->vram_valid = false;
                        bo->gpu_dirty  = false;
                        discardedBytes += bo->size;
                        ++discardedBos;
                    }
                }
            }
        }
        if (fit) {
            snapCap = allocCap;
            break;
        }
        IOFree(snaps, sizeof(S3VramRangeSnap) * allocCap);
        snaps = nullptr;
        const uint32_t grownCap = (liveNow > allocCap) ? (liveNow + 64u) : (allocCap * 2u);
        if (grownCap <= allocCap) return false;
        snapCap = grownCap;
    }
    if (!snaps) return false;

    if (outDiscardedBytes) *outDiscardedBytes = discardedBytes;
    if (outDiscardedBos)   *outDiscardedBos   = discardedBos;

    bool ok = true;
    for (uint32_t i = 0u; i < count; ++i) {
        if (!fn(ctx, snaps[i].mc, snaps[i].size, snaps[i].hi, snaps[i].dcc, snaps[i].dccMaxBlock)) {
            ok = false;
            break;
        }
    }
    IOFree(snaps, sizeof(S3VramRangeSnap) * snapCap);
    return ok;
}

void collect_shared_allocations(garnet_ioaccel::DriverAllocAccumulator *acc) {
    if (!acc) return;
    if (gResRegLock) {
        ScopedLock lk(gResRegLock);
        for (const GarnetSharedVramBo *bo = gLiveSharedBos.head; bo; bo = bo->live_next) {
            const int32_t pid = (bo->owner_pid > 0) ? bo->owner_pid : bo->alloc_pid;
            acc->add_shared_bo(pid, bo->size, bo->purged || bo->vram.size == 0ull);
        }
    }
    if (gVramPoolLock) {
        ScopedLock vp(gVramPoolLock);
        acc->add_driver_vram(gRecyclePool.totalBytes);
    }
    if (gDccGartLock) {
        ScopedLock dl(gDccGartLock);
        if (gDccZeroPage.bus != 0ull) {
            acc->add_driver_gtt(gDccZeroPage.size);
        }
    }
}

void flush_recycle_pool_pressure_locked(uint64_t *outWaitGfx, uint64_t *outWaitKcq) {
    if (outWaitGfx) *outWaitGfx = 0ull;
    if (outWaitKcq) *outWaitKcq = 0ull;
    if (!gCtx) return;
    if (n1c_hung()) {
        gRecyclePool.discard_on_hang();
        return;
    }
    const uint64_t gfxR = gfx_seq_read();
    const uint64_t kcqR = kcq_seq_read();
    uint64_t waitGfx = 0ull, waitKcq = 0ull;
    bool freedAny = false;
    for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
        PurePooledVram &e = gRecyclePool.entries[i];
        if (!e.inUse) continue;
        if (gfxR >= e.retireGfxSeq && kcqR >= e.retireKcqSeq) {
            free_retired_pooled_locked(e);
            gRecyclePool.totalBytes = (gRecyclePool.totalBytes >= e.size)
                                          ? (gRecyclePool.totalBytes - e.size) : 0ull;
            e = PurePooledVram {};
            if (gRecyclePool.count > 0u) --gRecyclePool.count;
            freedAny = true;
        } else {
            if (e.retireGfxSeq > waitGfx) waitGfx = e.retireGfxSeq;
            if (e.retireKcqSeq > waitKcq) waitKcq = e.retireKcqSeq;
        }
    }
    if (freedAny) telemetry_v2_sync_vram(gCtx);
    if (outWaitGfx) *outWaitGfx = waitGfx;
    if (outWaitKcq) *outWaitKcq = waitKcq;
}

namespace {
struct DeferredPooledReclaim {
    VRAMAllocation vram {};
    uint64_t       retireGfxSeq { 0ull };
    uint64_t       retireKcqSeq { 0ull };
    bool           vis { false };
};

void flush_recycle_pool_impl(int32_t pid, bool matchAll) {
    if ((!matchAll && pid <= 0) || !gVramPoolLock) return;
    DeferredPooledReclaim deferred[kVramRecyclePoolCap] {};
    uint32_t nDefer = 0u;
    {
        ScopedLock vp(gVramPoolLock);
        if (n1c_hung()) {
            gRecyclePool.discard_on_hang();
            return;
        }
        const uint64_t gfxR = gfx_seq_read();
        const uint64_t kcqR = kcq_seq_read();
        bool freedAny = false;
        for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
            PurePooledVram &e = gRecyclePool.entries[i];
            if (!e.inUse) continue;
            if (!matchAll && e.ownerPid != pid) continue;
            if (gfxR >= e.retireGfxSeq && kcqR >= e.retireKcqSeq) {
                free_retired_pooled_locked(e);
                freedAny = true;
            } else if (nDefer < kVramRecyclePoolCap) {
                deferred[nDefer++] = { to_vram_alloc(e), e.retireGfxSeq, e.retireKcqSeq, e.vis };
            }
            gRecyclePool.totalBytes = (gRecyclePool.totalBytes >= e.size)
                                          ? (gRecyclePool.totalBytes - e.size) : 0ull;
            e = PurePooledVram {};
            if (gRecyclePool.count > 0u) --gRecyclePool.count;
        }
        if (matchAll) {
            gRecyclePool.count = 0u;
            gRecyclePool.totalBytes = 0ull;
        }
        if (freedAny && gCtx) telemetry_v2_sync_vram(gCtx);
    }
    if (nDefer > 0u && !n1c_hung() && gCtx) {
        for (uint32_t i = 0u; i < nDefer; ++i) {
            if (deferred[i].vram.size == 0ull) continue;
            vram_reclaim_or_defer(deferred[i].vram, !deferred[i].vis,
                                  deferred[i].retireGfxSeq, deferred[i].retireKcqSeq, false);
        }
    }
}
} // namespace

void flush_recycle_pool_pid(int32_t pid) {
    flush_recycle_pool_impl(pid, false);
}

void flush_recycle_pool_all() {
    flush_recycle_pool_impl(0, true);
}

// WindowServer-only protected video IOSurface GPU-VM import (selector 62).
// Strictly enforces UID 88 + proc_name == "WindowServer" + callerTask == fTask + s->ws,
// resolves the surface through BootKC-verified IOSurfaceRoot::lookupSurface(id, fTask) +
// IOSurface::getMemoryDescriptor(), wraps the validated range in IOSubMemoryDescriptor::withSubRange
// (linked com.apple.kpi.iokit), and installs a read-only GPU-only kBoHost BO (zero CPU VA exposure).
IOReturn handle_protected_iosurface_import(const N1cRef &ref, task_t callerTask,
                                           const rdna4n_protected_iosurf_import_in *in,
                                           rdna4n_protected_iosurf_import_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));

    // Defense-in-depth WindowServer-only gate (mirrors GarnetNativeClient.cpp).
    char comm[MAXCOMLEN + 1] {};
    garnet_webkit::current_proc_name(comm, sizeof(comm));
    const uint32_t curUid = static_cast<uint32_t>(kauth_getuid());
    if (!callerTask || callerTask != current_task() ||
        !protected_iosurface_caller_allowed(curUid, comm)) {
        out->status = RDNA4N_PROT_IOSURF_ERR_NOT_PRIV;
        return kIOReturnNotPrivileged;
    }

    // Validate wire arguments fail-closed before touching BootKC or IOKit objects.
    if (in->iosurface_id == 0u ||
        in->width == 0u || in->height == 0u ||
        in->width > kMaxSurfaceDim || in->height > kMaxSurfaceDim ||
        in->bytes_per_row == 0u ||
        (in->bytes_per_row & (kLinearPitchAlign - 1u)) != 0u ||
        (in->flags & ~RDNA4N_PROT_IOSURF_F_SUBRANGE) != 0u) {
        out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    const bool explicitSubrange = (in->flags & RDNA4N_PROT_IOSURF_F_SUBRANGE) != 0u;
    if (!explicitSubrange && (in->plane_offset != 0ull || in->plane_size != 0ull)) {
        out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }
    const uint64_t minPlaneBytes =
        static_cast<uint64_t>(in->bytes_per_row) * static_cast<uint64_t>(in->height);
    if (minPlaneBytes == 0ull || minPlaneBytes / in->height != in->bytes_per_row ||
        minPlaneBytes > kProtectedIosurfMaxBytes) {
        out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }

    if (!ensure_meta_cache() || !gMeta.protSurfFnsReady ||
        !gMeta.ioSurfaceRoot || !gMeta.ioSurface || !gMeta.memDesc ||
        !gMeta.surfRootLookupFn || !gMeta.surfGetMemDescFn) {
        out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
        return kIOReturnUnsupported;
    }

    ScopedPmAccess pm;
    if (!pm.entered) {
        out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
        return pm.status;
    }

    // Verify session belongs to WindowServer and GPU is open before dropping locks.
    uint32_t savedId = 0u;
    {
        Session *s = session_acquire(ref);
        if (!s) {
            out->status = RDNA4N_PROT_IOSURF_ERR_NOT_PRIV;
            return kIOReturnNotOpen;
        }
        const bool isWsSess = s->ws;
        const IOReturn gateRc = gpu_gate(s);
        savedId = s->id;
        IOLockUnlock(s->lock);
        if (!isWsSess) {
            out->status = RDNA4N_PROT_IOSURF_ERR_NOT_PRIV;
            return kIOReturnNotPrivileged;
        }
        if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
            out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
            return (gateRc != kIOReturnSuccess) ? gateRc : kIOReturnNotReady;
        }
    }

    // Look up IOSurfaceRoot singleton and bind surfaceID strictly to callerTask (fTask).
    OSDictionary *match = IOService::serviceMatching("IOSurfaceRoot");
    IOService *rootSvc = match ? IOService::copyMatchingService(match) : nullptr;
    if (match) match->release();
    if (!rootSvc || OSMetaClassBase::safeMetaCast(rootSvc, gMeta.ioSurfaceRoot) == nullptr) {
        if (rootSvc) rootSvc->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
        return kIOReturnUnsupported;
    }

    const auto lookupFn =
        reinterpret_cast<SurfRootLookupFn>(static_cast<uintptr_t>(gMeta.surfRootLookupFn));
    OSObject *surfObj = lookupFn(rootSvc, in->iosurface_id, callerTask);
    rootSvc->release();
    if (!surfObj || OSMetaClassBase::safeMetaCast(surfObj, gMeta.ioSurface) == nullptr) {
        if (surfObj) surfObj->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_NOT_FOUND;
        return kIOReturnNotFound;
    }

    // Verify surface ID and protection options when BootKC getters are available.
    if (gMeta.surfGetIdFn != 0ull) {
        const auto getIdFn =
            reinterpret_cast<SurfU32GetterFn>(static_cast<uintptr_t>(gMeta.surfGetIdFn));
        if (getIdFn(surfObj) != in->iosurface_id) {
            surfObj->release();
            out->status = RDNA4N_PROT_IOSURF_ERR_NOT_FOUND;
            return kIOReturnNotFound;
        }
    }
    if (gMeta.surfGetProtOptsFn != 0ull) {
        const auto getProtFn =
            reinterpret_cast<SurfU32GetterFn>(static_cast<uintptr_t>(gMeta.surfGetProtOptsFn));
        if (getProtFn(surfObj) == 0u) {
            surfObj->release();
            out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
            return kIOReturnBadArgument;
        }
    }

    // Extract kernel IOMemoryDescriptor directly (zero CPU VA exposure).
    const auto getMdFn =
        reinterpret_cast<SurfGetMemDescFn>(static_cast<uintptr_t>(gMeta.surfGetMemDescFn));
    IOMemoryDescriptor *rawMd = getMdFn(surfObj);
    if (!rawMd || OSMetaClassBase::safeMetaCast(rawMd, gMeta.memDesc) == nullptr) {
        surfObj->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
        return kIOReturnUnsupported;
    }

    const uint64_t mdLen = static_cast<uint64_t>(rawMd->getLength());
    uint64_t planeByteOffset = 0ull;
    uint64_t requestedSpan = minPlaneBytes;
    if (explicitSubrange) {
        planeByteOffset = in->plane_offset;
        requestedSpan = (in->plane_size != 0ull) ? in->plane_size : minPlaneBytes;
        if (requestedSpan < minPlaneBytes) {
            surfObj->release();
            out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
            return kIOReturnBadArgument;
        }
    } else if (in->plane_index > 0u) {
        if (gMeta.surfGetPlaneOffFn == 0ull) {
            surfObj->release();
            out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
            return kIOReturnUnsupported;
        }
        const auto getPlaneOffFn =
            reinterpret_cast<SurfGetPlaneOffsetFn>(static_cast<uintptr_t>(gMeta.surfGetPlaneOffFn));
        planeByteOffset = getPlaneOffFn(surfObj, static_cast<size_t>(in->plane_index));
        if (planeByteOffset == 0ull) {
            surfObj->release();
            out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
            return kIOReturnBadArgument;
        }
    }

    const ProtectedIosurfSubrangePlan subPlan =
        plan_protected_iosurf_subrange(mdLen, planeByteOffset, requestedSpan, kProtectedIosurfMaxBytes);
    if (!subPlan.ok) {
        surfObj->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }

    // Wrap the validated page-aligned subrange in IOSubMemoryDescriptor (com.apple.kpi.iokit)
    // with kIODirectionOut (device read-only); IOSubMemoryDescriptor retains rawMd internally.
    IOSubMemoryDescriptor *subMd = IOSubMemoryDescriptor::withSubRange(
        rawMd,
        static_cast<IOByteCount>(subPlan.pageStart),
        static_cast<IOByteCount>(subPlan.mapBytes),
        kIODirectionOut);
    surfObj->release();
    surfObj = nullptr;
    if (!subMd) {
        out->status = RDNA4N_PROT_IOSURF_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }

    // Reserve host-import quota before wiring/mapping pages (strict lock discipline).
    const uint64_t mapBytes = subPlan.mapBytes;
    const uint64_t sysCap = host_cap_now();
    IOReturn reserveRc = kIOReturnSuccess;
    {
        ScopedLock vp(gVramPoolLock);
        if (gPciBarCount == 0u) {
            reserveRc = kIOReturnNotPermitted;
        } else if (would_exceed(gSysHeldBytes + gSysPendingBytes, mapBytes, sysCap)) {
            reserveRc = kIOReturnNoMemory;
        } else {
            gSysPendingBytes += mapBytes;
        }
    }
    if (reserveRc != kIOReturnSuccess) {
        subMd->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_NO_MEM;
        return reserveRc;
    }

    auto rollbackPending = [mapBytes]() {
        ScopedLock vp(gVramPoolLock);
        gSysPendingBytes = (gSysPendingBytes >= mapBytes) ? (gSysPendingBytes - mapBytes) : 0ull;
    };

    const IOReturn prepRc = subMd->prepare(kIODirectionOut);
    if (prepRc != kIOReturnSuccess) {
        subMd->release();
        rollbackPending();
        out->status = RDNA4N_PROT_IOSURF_ERR_DMA;
        return prepRc;
    }

    constexpr size_t kPciBarsSnapBytes = sizeof(PciBar) * kMaxPciBars;
    auto *pciBarsSnap = static_cast<PciBar *>(IOMalloc(kPciBarsSnapBytes));
    if (!pciBarsSnap) {
        subMd->complete(kIODirectionOut);
        subMd->release();
        rollbackPending();
        out->status = RDNA4N_PROT_IOSURF_ERR_NO_MEM;
        return kIOReturnNoMemory;
    }
    bzero(pciBarsSnap, kPciBarsSnapBytes);
    uint32_t pciBarCountSnap = 0u;
    {
        ScopedLock tbl(gSessionTableLock);
        pciBarCountSnap = (gPciBarCount <= kMaxPciBars) ? gPciBarCount : kMaxPciBars;
        for (uint32_t i = 0u; i < pciBarCountSnap; ++i) {
            pciBarsSnap[i] = gPciBars[i];
        }
    }

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    GarnetDmaMapping dma {};
    const kern_return_t mkr = dma.mapScatterGather(
        subMd, 0ull, mapBytes, garnet_dma::kGpuDmaAddressBits,
        /*checkPciBars=*/true, pciBarsSnap, pciBarCountSnap, dramTop);
    IOFree(pciBarsSnap, kPciBarsSnapBytes);
    const uint64_t expectedPages = mapBytes >> kPageShift;
    if (mkr != kIOReturnSuccess || !dma.valid() ||
        dma.pageCount != static_cast<uint32_t>(expectedPages)) {
        dma.release();
        subMd->complete(kIODirectionOut);
        subMd->release();
        rollbackPending();
        out->status = RDNA4N_PROT_IOSURF_ERR_DMA;
        return (mkr != kIOReturnSuccess) ? mkr : kIOReturnNotAligned;
    }

    // Re-acquire WindowServer Session::lock, commit quota, and install GPU-only RO kBoHost BO.
    Session *s = session_acquire(ref);
    const bool alive = (s != nullptr) && session_unchanged(savedId, s->id) &&
                       s->open && s->ws && !n1c_hung();
    {
        ScopedLock vp(gVramPoolLock);
        gSysPendingBytes = (gSysPendingBytes >= mapBytes) ? (gSysPendingBytes - mapBytes) : 0ull;
        if (alive) gSysHeldBytes += mapBytes;
    }
    if (!alive) {
        if (s) IOLockUnlock(s->lock);
        dma.release();
        subMd->complete(kIODirectionOut);
        subMd->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE;
        return kIOReturnAborted;
    }

    const uint32_t handle = session_alloc_bo_handle(s);
    if (handle == 0u) {
        {
            ScopedLock vp(gVramPoolLock);
            gSysHeldBytes = (gSysHeldBytes >= mapBytes) ? (gSysHeldBytes - mapBytes) : 0ull;
        }
        IOLockUnlock(s->lock);
        dma.release();
        subMd->complete(kIODirectionOut);
        subMd->release();
        out->status = RDNA4N_PROT_IOSURF_ERR_NO_MEM;
        return kIOReturnNoResources;
    }

    Bo &b = s->bo[handle];
    b = Bo {};
    b.kind       = kBoHost;
    b.hro        = 1u; // Strictly GPU read-only; clientMemoryForType refuses kBoHost (zero CPU VA).
    b.size       = mapBytes;
    b.hmd        = subMd;
    b.dma        = dma;
    b.hpages     = dma.pages;
    b.pageCount  = dma.pageCount;
    b.sysCounted = 1u;
    s->hostBytes += mapBytes;
    telemetry_v2_add_sys(mapBytes);
    IOLockUnlock(s->lock);

    out->bo_handle          = handle;
    out->status             = RDNA4N_PROT_IOSURF_OK;
    out->bo_size            = mapBytes;
    out->plane_offset_in_bo = subPlan.inPageOffset;
    out->alloc_size         = mdLen;
    return kIOReturnSuccess;
}

} // namespace ioaccel_res
} // namespace amdgpu
