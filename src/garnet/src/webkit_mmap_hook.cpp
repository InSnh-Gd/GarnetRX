//
//  webkit_mmap_hook.cpp — Standalone, kernel-version-independent
//  _mac_file_check_mmap MACF hook for Safari (com.apple.WebKit.GPU) Metal loading
//  with macOS SSV sealed and untouched.
//
//  Encapsulated behind garnet_webkit::{install, uninstall} to isolate hook
//  installation from GarnetDriver and policy logic.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include "webkit_mmap_hook.hpp"
#include "webkit_mmap_hook_pure.h"
#include "garnet_vfs_ready.h"
#include "../v030/garnet_webkit_prologue_pure.h"
#include "amd/native_s1c.h"
#include "amd/rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <i386/machine_routines.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/version.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#ifndef FREAD
#define FREAD 0x0001
#endif

extern "C" {
proc_t current_proc(void);
int garnet_webkit_mmap_trampoline(void *cred, void *fg, int prot, int flags,
                                  uint64_t file_pos, int *maxprot);
}

__asm__(
    ".text\n"
    ".p2align 6\n"
    ".globl _garnet_webkit_mmap_trampoline\n"
    "_garnet_webkit_mmap_trampoline:\n"
    ".rept 64\n"
    "  nop\n"
    ".endr\n"
);

namespace {

using MacFileCheckMmapFn = int (*)(void *cred, void *fg, int prot, int flags,
                                   uint64_t file_pos, int *maxprot);
using FgGetVnodeFn       = vnode_t (*)(void *fg);
using ProcBestNameFn     = const char *(*)(proc_t p);
using MpRendezvousFn     = void (*)(void (*action_func)(void *), void *arg);

constexpr char   kKernelPath[]        = "/System/Library/Kernels/kernel";
constexpr char   kMetalBundlePath[]   = "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal";
constexpr char   kGarnetAnchorId[]    = "org.garnet.code-signing";
constexpr size_t kHeaderReadBytes     = 64u * 1024u;
constexpr size_t kSymChunkBytes       = 64u * 1024u;

garnet_webkit::HookStatus             gStatus          = garnet_webkit::HookStatus::kNotEvaluated;
garnet_webkit::ResolvedTargets        gTargets         {};
garnet_webkit::DecodedPrologue        gPrologue        {};
garnet::v030::AdaptiveWebKitHookMachine gAdaptiveMachine {};
bool                                  gProloguesOn     = true;
bool                                  gAmfiAnchorSeen  = false;
MacFileCheckMmapFn                    gOrigMmap        = nullptr;
FgGetVnodeFn                   gFgGetVnode     = nullptr;
ProcBestNameFn                 gProcBestName   = nullptr;
MpRendezvousFn                 gMpRendezvous   = nullptr;

volatile uint32_t              gInstalled      = 0u;
volatile uint32_t              gUninstalling   = 0u;
volatile uint32_t              gActiveCalls    = 0u;
volatile uint32_t              gVtXpcMmapOn    = 0u;
volatile uint32_t              gLifecycleBusy  = 0u;
volatile uint64_t              gAllowCount     = 0ULL;
volatile uint64_t              gVtXpcAllowCnt  = 0ULL;
volatile uint64_t              gPassDenyCount  = 0ULL;

struct HookLifecycleGuard {
    bool acquired { false };
    explicit HookLifecycleGuard() {
        for (uint32_t i = 0u; i < 5000u; ++i) {
            if (__atomic_exchange_n(&gLifecycleBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
                acquired = true;
                break;
            }
            IOSleep(1);
        }
    }
    ~HookLifecycleGuard() {
        if (acquired) {
            __atomic_store_n(&gLifecycleBusy, 0u, __ATOMIC_RELEASE);
        }
    }
};

inline uint64_t read_cr0() {
    uint64_t val = 0;
    __asm__ volatile("movq %%cr0, %0" : "=r"(val));
    return val;
}

inline void write_cr0(uint64_t val) {
    __asm__ volatile("movq %0, %%cr0" : : "r"(val) : "memory");
}

inline void serialize_icache() {
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) :: "memory");
}

inline void write_ro_bytes(uintptr_t dstAddr, const uint8_t *src, size_t len) {
    volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(dstAddr);
    for (size_t i = 0; i < len; ++i) {
        dst[i] = src[i];
    }
}

void write_kernel_text_local(uintptr_t dstAddr, const uint8_t *src, size_t len) {
    const boolean_t prevInts = ml_set_interrupts_enabled(FALSE);
    const uint64_t cr0 = read_cr0();
    const bool wp = (cr0 & (1ULL << 16)) != 0ULL;
    if (wp) write_cr0(cr0 & ~(1ULL << 16));

    write_ro_bytes(dstAddr, src, len);
    __asm__ volatile("mfence" ::: "memory");

    if (wp) write_cr0(cr0);
    serialize_icache();
    ml_set_interrupts_enabled(prevInts);
}

struct RendezvousPatchCtx {
    volatile uint32_t claimed;
    volatile uint32_t done;
    uintptr_t         dstAddr;
    const uint8_t    *src;
    size_t            len;
};

void rendezvous_patch_action(void *arg) {
    auto *ctx = static_cast<RendezvousPatchCtx *>(arg);
    if (__atomic_exchange_n(&ctx->claimed, 1u, __ATOMIC_ACQ_REL) == 0u) {
        const uint64_t cr0 = read_cr0();
        const bool wp = (cr0 & (1ULL << 16)) != 0ULL;
        if (wp) write_cr0(cr0 & ~(1ULL << 16));

        write_ro_bytes(ctx->dstAddr, ctx->src, ctx->len);
        __asm__ volatile("mfence" ::: "memory");

        if (wp) write_cr0(cr0);
        __atomic_store_n(&ctx->done, 1u, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&ctx->done, __ATOMIC_ACQUIRE) == 0u) {
            __asm__ volatile("pause" ::: "memory");
        }
    }
    serialize_icache();
}

bool patch_kernel_text_smp(uintptr_t dstAddr, const uint8_t *src, size_t len) {
    if (!gMpRendezvous) return false;
    RendezvousPatchCtx ctx { 0u, 0u, dstAddr, src, len };
    gMpRendezvous(&rendezvous_patch_action, &ctx);
    return true;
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

garnet_webkit::HookStatus read_disk_kernel_symbols(garnet_webkit::DiskSymbols &out) {
    out = garnet_webkit::DiskSymbols {};
    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return garnet_webkit::HookStatus::kKernelOpenFailed;

    vnode_t vp = nullptr;
    if (vnode_open(kKernelPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return garnet_webkit::HookStatus::kKernelOpenFailed;
    }

    garnet_webkit::HookStatus status = garnet_webkit::HookStatus::kInvalidMachO;
    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    uint64_t fileSize = 0ULL;
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size) ||
        va.va_data_size < 64ULL || va.va_data_size > garnet_webkit::kMaxKernelFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return garnet_webkit::HookStatus::kInvalidMachO;
    }
    fileSize = va.va_data_size;

    const size_t hdrReadLen = (fileSize < kHeaderReadBytes)
                                  ? static_cast<size_t>(fileSize)
                                  : kHeaderReadBytes;
    auto *hdrBuf = static_cast<uint8_t *>(IOMalloc(hdrReadLen));
    if (!hdrBuf) {
        vnode_close(vp, FREAD, ctx);
        return garnet_webkit::HookStatus::kKernelOpenFailed;
    }

    garnet_webkit::SymtabLayout lay {};
    if (!read_exact_vnode(vp, ctx, 0, hdrBuf, hdrReadLen) ||
        !garnet_webkit::parse_macho64_symtab(hdrBuf, hdrReadLen, fileSize, lay)) {
        IOFree(hdrBuf, hdrReadLen);
        vnode_close(vp, FREAD, ctx);
        return garnet_webkit::HookStatus::kInvalidMachO;
    }
    IOFree(hdrBuf, hdrReadLen);

    auto *strtab = static_cast<char *>(IOMalloc(lay.strsize));
    auto *symBuf = static_cast<uint8_t *>(IOMalloc(kSymChunkBytes));
    if (!strtab || !symBuf) {
        if (strtab) IOFree(strtab, lay.strsize);
        if (symBuf) IOFree(symBuf, kSymChunkBytes);
        vnode_close(vp, FREAD, ctx);
        return garnet_webkit::HookStatus::kKernelOpenFailed;
    }

    if (read_exact_vnode(vp, ctx, static_cast<off_t>(lay.stroff), strtab, lay.strsize)) {
        const size_t totalSymBytes = static_cast<size_t>(lay.nsyms) * 16u;
        size_t pos = 0u;
        bool ok = true;
        while (pos < totalSymBytes) {
            size_t chunk = totalSymBytes - pos;
            if (chunk > kSymChunkBytes) chunk = kSymChunkBytes;
            chunk &= ~static_cast<size_t>(15u);
            if (chunk == 0u) break;
            if (!read_exact_vnode(vp, ctx, static_cast<off_t>(lay.symoff + pos), symBuf, chunk)) {
                ok = false;
                break;
            }
            garnet_webkit::scan_nlist64_chunk(symBuf, chunk, strtab, lay.strsize, out);
            pos += chunk;
            if (garnet_webkit::has_required_symbols(out) && out.mpRendezvousNoIntrs != 0ULL) {
                break;
            }
        }
        status = (ok && garnet_webkit::has_required_symbols(out))
                     ? garnet_webkit::HookStatus::kInstalled
                     : garnet_webkit::HookStatus::kSymbolsMissing;
    }

    IOFree(symBuf, kSymChunkBytes);
    IOFree(strtab, lay.strsize);
    vnode_close(vp, FREAD, ctx);
    return status;
}

// Hot-path wrapper for _mac_file_check_mmap.
// Zero locks, zero heap allocations, zero IOLog.
int hooked_mac_file_check_mmap(void *cred, void *fg, int prot, int flags,
                               uint64_t file_pos, int *maxprot) {
    __atomic_add_fetch(&gActiveCalls, 1u, __ATOMIC_ACQ_REL);
    int r = gOrigMmap(cred, fg, prot, flags, file_pos, maxprot);

    // Fast path: already allowed (or uninstalling) -> immediate return.
    if (r == 0 || __atomic_load_n(&gUninstalling, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_sub_fetch(&gActiveCalls, 1u, __ATOMIC_ACQ_REL);
        return r;
    }

    // Cheap early filters before touching vnodes or paths.
    if (fg != nullptr && maxprot != nullptr && (prot & garnet_webkit::kVmProtExecute) != 0) {
        proc_t p = current_proc();
        const ProcBestNameFn procBestFn = __atomic_load_n(&gProcBestName, __ATOMIC_ACQUIRE);
        const char *pname = (p && procBestFn) ? procBestFn(p) : nullptr;
        const bool vtXpcOn = __atomic_load_n(&gVtXpcMmapOn, __ATOMIC_ACQUIRE) != 0u;
        const bool dynamicDenied = (pname != nullptr) && amdgpu::n1c_app_denied_lockfree(pname);
        if (garnet_webkit::is_allowed_mmap_proc(pname, dynamicDenied)) {
            vnode_t vp = gFgGetVnode ? gFgGetVnode(fg) : nullptr;
            if (vp != nullptr && vnode_isreg(vp) != 0) {
                mount_t mp = vnode_mount(vp);
                const bool mountNoExec = (mp == nullptr) || ((vfs_flags(mp) & MNT_NOEXEC) != 0ULL);
                if (!mountNoExec) {
                    char pathBuf[256];
                    int pathLen = static_cast<int>(sizeof(pathBuf));
                    if (vn_getpath(vp, pathBuf, &pathLen) == 0) {
                        pathBuf[sizeof(pathBuf) - 1u] = '\0';
                        if (garnet_webkit::is_garnet_bundle_path(pathBuf)) {
                            bool attrsValid = false;
                            uint32_t fileUid = 0xFFFFFFFFu;
                            uint32_t fileMode = 0777u;
                            vfs_context_t vctx = vfs_context_current();
                            if (vctx != nullptr) {
                                struct vnode_attr va {};
                                VATTR_INIT(&va);
                                VATTR_WANTED(&va, va_uid);
                                VATTR_WANTED(&va, va_mode);
                                if (vnode_getattr(vp, &va, vctx) == 0 &&
                                    VATTR_IS_SUPPORTED(&va, va_uid) &&
                                    VATTR_IS_SUPPORTED(&va, va_mode)) {
                                    attrsValid = true;
                                    fileUid = static_cast<uint32_t>(va.va_uid);
                                    fileMode = static_cast<uint32_t>(va.va_mode);
                                }
                            }
                            if (garnet_webkit::should_allow_webkit_mmap(
                                    r, true, prot, pname, true, false, pathBuf,
                                    attrsValid, fileUid, fileMode, vtXpcOn, dynamicDenied)) {
                                *maxprot |= garnet_webkit::kVmProtExecute;
                                __atomic_add_fetch(&gAllowCount, 1ULL, __ATOMIC_RELAXED);
                                if (garnet_webkit::is_vt_xpc_proc_name(pname) ||
                                    garnet_webkit::is_garnet_gva_bundle_path(pathBuf)) {
                                    __atomic_add_fetch(&gVtXpcAllowCnt, 1ULL, __ATOMIC_RELAXED);
                                }
                                __atomic_sub_fetch(&gActiveCalls, 1u, __ATOMIC_ACQ_REL);
                                return 0;
                            }
                        }
                    }
                }
            }
        }
    }

    __atomic_add_fetch(&gPassDenyCount, 1ULL, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&gActiveCalls, 1u, __ATOMIC_ACQ_REL);
    return r;
}

bool amfi_loaded_anchors_has_garnet(OSObject *anchorsObj) {
    if (!anchorsObj) return false;
    if (auto *dict = OSDynamicCast(OSDictionary, anchorsObj)) {
        return dict->getObject(kGarnetAnchorId) != nullptr;
    }
    if (auto *arr = OSDynamicCast(OSArray, anchorsObj)) {
        const unsigned int count = arr->getCount();
        for (unsigned int i = 0u; i < count; ++i) {
            if (auto *entry = OSDynamicCast(OSDictionary, arr->getObject(i))) {
                if (auto *idStr = OSDynamicCast(OSString, entry->getObject("ID"))) {
                    if (idStr->isEqualTo(kGarnetAnchorId)) return true;
                }
            }
        }
    }
    return false;
}

bool probe_metal_bundle_root_attrs() {
    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return false;
    vnode_t vp = nullptr;
    if (vnode_open(kMetalBundlePath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return false;
    }
    bool ok = false;
    if (vnode_isreg(vp) != 0) {
        struct vnode_attr va {};
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_mode);
        if (vnode_getattr(vp, &va, ctx) == 0 &&
            VATTR_IS_SUPPORTED(&va, va_uid) &&
            VATTR_IS_SUPPORTED(&va, va_mode)) {
            ok = garnet::v030::is_safe_root_binary_attrs(
                true, static_cast<uint32_t>(va.va_uid), static_cast<uint32_t>(va.va_mode));
        }
    }
    vnode_close(vp, FREAD, ctx);
    return ok;
}

// Honest IORegistry + VFS probe for AMFIAnchor native clearance.
// Never synthesizes Seatbelt clearance unless AMFIAnchor explicitly publishes
// verified SeatbeltAllowsWebKit / SeatbeltAllowsVtXpc properties.
garnet::v030::AmfiClearanceProbe probe_amfi_native_clearance() {
    garnet::v030::AmfiClearanceProbe p {};
    p.probeCompleted = true;

    OSDictionary *match = IOService::serviceMatching("AMFIAnchor");
    if (!match) return p;

    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return p;

    while (OSObject *obj = it->getNextObject()) {
        auto *svc = OSDynamicCast(IOService, obj);
        if (!svc) continue;

        OSObject *stObj     = svc->copyProperty("InstallStatus");
        OSObject *readyObj  = svc->copyProperty("AnchorReady");
        OSObject *loadedObj = svc->copyProperty("LoadedAnchors");
        OSObject *sbWkObj   = svc->copyProperty("SeatbeltAllowsWebKit");
        OSObject *sbVtObj   = svc->copyProperty("SeatbeltAllowsVtXpc");

        const auto *stNum = OSDynamicCast(OSNumber, stObj);
        const bool installOk = (stNum != nullptr && stNum->unsigned32BitValue() == 1u);
        const bool readyOk   = (readyObj == kOSBooleanTrue);
        const bool anchorOk  = (loadedObj == nullptr) || amfi_loaded_anchors_has_garnet(loadedObj);

        if (installOk && readyOk && anchorOk) {
            p.amfiAnchorActive      = true;
            p.bundleSignaturesValid = probe_metal_bundle_root_attrs();
            p.seatbeltAllowsWebKit  = (sbWkObj == kOSBooleanTrue);
            p.seatbeltAllowsVtXpc   = (sbVtObj == kOSBooleanTrue);
        }

        if (stObj)     stObj->release();
        if (readyObj)  readyObj->release();
        if (loadedObj) loadedObj->release();
        if (sbWkObj)   sbWkObj->release();
        if (sbVtObj)   sbVtObj->release();

        if (p.amfiAnchorActive) break;
    }
    it->release();
    gAmfiAnchorSeen = p.amfiAnchorActive;
    return p;
}

void publish_telemetry(IOService *owner) {
    if (!owner) return;
    const char *stName = garnet_webkit::status_name(gStatus);
    owner->setProperty("Garnet,WebKitMmapHook",
                       __atomic_load_n(&gInstalled, __ATOMIC_ACQUIRE) != 0u);
    owner->setProperty("Garnet,WebKitMmapStatus", stName);
    owner->setProperty("Garnet,WebKitHook", stName);
    owner->setProperty("Garnet,WebKitMmapPrologueBytes",
                       static_cast<uint64_t>(gPrologue.len), 32);
    owner->setProperty("Garnet,WebKitMmapRendezvous", gMpRendezvous != nullptr);

    // Additive v030 multi-prologue & AMFIAnchor adaptive state telemetry.
    const auto telem = gAdaptiveMachine.telemetry();
    owner->setProperty("Garnet,WebKitProloguesEnabled", gProloguesOn);
    owner->setProperty("Garnet,WebKitAdaptiveState",
                       gProloguesOn ? garnet::v030::adaptive_hook_state_name(telem.state) : "legacy-fallback");
    owner->setProperty("Garnet,WebKitPrologueProfile",
                       gProloguesOn ? garnet::v030::prologue_profile_name(telem.prologueProfile) : "legacy");
    owner->setProperty("Garnet,WebKitDarwinMajor",
                       static_cast<uint64_t>(version_major > 0 ? version_major : 0), 32);
    owner->setProperty("Garnet,WebKitAmfiAnchorActive", gAmfiAnchorSeen);
    owner->setProperty("Garnet,WebKitAmfiAutoSkipped",
                       gStatus == garnet_webkit::HookStatus::kAutoSkippedAmfiNative);
}

void install_impl(IOService *owner, bool isRetry) {
    using namespace garnet_webkit;
    if (__atomic_load_n(&gInstalled, __ATOMIC_ACQUIRE) != 0u) {
        publish_telemetry(owner);
        return;
    }

    uint32_t argVal = 1u;
    const bool present = PE_parse_boot_argn("garnet-webkitgpu", &argVal, sizeof(argVal)) != FALSE;
    uint32_t gvaVal = 1u;
    const bool gvaPresent = PE_parse_boot_argn("garnet-gva", &gvaVal, sizeof(gvaVal)) != FALSE;
    uint32_t prolVal = 1u;
    const bool prolPresent = PE_parse_boot_argn("garnet-webkit-prologues", &prolVal, sizeof(prolVal)) != FALSE;
    gProloguesOn = prologues_boot_enabled(prolPresent, prolVal);

    if (!enabled_by_boot_arg(present, argVal)) {
        __atomic_store_n(&gVtXpcMmapOn, 0u, __ATOMIC_RELEASE);
        if (gProloguesOn) {
            garnet::v030::BootHookConfig cfg {};
            cfg.webkitBootArgPresent = present;
            cfg.webkitBootArgVal     = argVal;
            cfg.gvaBootArgPresent    = gvaPresent;
            cfg.gvaBootArgVal        = gvaVal;
            (void)gAdaptiveMachine.configure(
                garnet::v030::DarwinVersion {
                    static_cast<uint16_t>(version_major > 0 ? version_major : 0),
                    static_cast<uint16_t>(version_minor > 0 ? version_minor : 0),
                    static_cast<uint16_t>(version_revision > 0 ? version_revision : 0) },
                cfg);
        }
        gStatus = HookStatus::kDisabledByBootArg;
        amdgpu::rdna4_logf("Garnet: webkit-mmap: disabled by boot-arg garnet-webkitgpu=0\n");
        publish_telemetry(owner);
        return;
    }

    const bool vtMmapOn = vt_xpc_mmap_boot_enabled(present, argVal, gvaPresent, gvaVal);

    /* Never invoke vnode_open() (probe_amfi_native_clearance or read_disk_kernel_symbols)
     * before bsd_init() + vfs_mountroot() have initialized kernproc->p_fd.fd_dirs_lock
     * and rootvnode (prevents BootKC 0.75s non-sleepable RW lock panic on x86_64). */
    if (!garnet_vfs::root_mounted()) {
        gStatus = HookStatus::kDeferredRootMount;
        if (!isRetry) {
            amdgpu::rdna4_logf("Garnet: webkit-mmap: root VFS not yet mounted; deferring until SysKC ready\n");
        }
        publish_telemetry(owner);
        return;
    }

    if (gProloguesOn) {
        garnet::v030::BootHookConfig cfg {};
        cfg.webkitBootArgPresent = present;
        cfg.webkitBootArgVal     = argVal;
        cfg.gvaBootArgPresent    = gvaPresent;
        cfg.gvaBootArgVal        = gvaVal;
        const garnet::v030::DarwinVersion dv {
            static_cast<uint16_t>(version_major > 0 ? version_major : 0),
            static_cast<uint16_t>(version_minor > 0 ? version_minor : 0),
            static_cast<uint16_t>(version_revision > 0 ? version_revision : 0)
        };
        const auto cfgSt = gAdaptiveMachine.configure(dv, cfg);
        if (cfgSt == garnet::v030::AdaptiveHookState::kUnsupportedDarwin) {
            gStatus = HookStatus::kUnsupportedDarwin;
            amdgpu::rdna4_logf("Garnet: webkit-mmap: Darwin %u.%u.%u unsupported by multi-prologue decoder; failing closed\n",
                               static_cast<unsigned>(dv.major),
                               static_cast<unsigned>(dv.minor),
                               static_cast<unsigned>(dv.patch));
            publish_telemetry(owner);
            return;
        }
        const auto probe = probe_amfi_native_clearance();
        const auto action = gAdaptiveMachine.applyAmfiProbe(probe);
        if (action == garnet::v030::HookPatchAction::kNone &&
            gAdaptiveMachine.state() == garnet::v030::AdaptiveHookState::kAutoSkippedAmfiNative) {
            __atomic_store_n(&gVtXpcMmapOn, 0u, __ATOMIC_RELEASE);
            gStatus = HookStatus::kAutoSkippedAmfiNative;
            amdgpu::rdna4_logf("Garnet: webkit-mmap: AMFIAnchor native clearance confirmed; auto-skipping kernel text patch\n");
            publish_telemetry(owner);
            return;
        }
    }

    DiskSymbols disk {};
    const HookStatus symSt = read_disk_kernel_symbols(disk);
    if (symSt != HookStatus::kInstalled) {
        if (symSt == HookStatus::kKernelOpenFailed) {
            const HookStatus eff = classify_kernel_open_failure(GARNET_BOOTKC_LATEBIND != 0, isRetry);
            gStatus = eff;
            if (eff == HookStatus::kDeferredRootMount) {
                amdgpu::rdna4_logf("Garnet: webkit-mmap: root volume not yet mounted; deferring until SysKC ready\n");
            } else {
                amdgpu::rdna4_logf("Garnet: webkit-mmap: failed to read kernel LC_SYMTAB (%s); inactive\n",
                                   status_name(eff));
            }
        } else {
            gStatus = symSt;
            amdgpu::rdna4_logf("Garnet: webkit-mmap: failed to read kernel LC_SYMTAB (%s); inactive\n",
                               status_name(symSt));
        }
        publish_telemetry(owner);
        return;
    }

    const uint64_t rtCurrentProc = reinterpret_cast<uint64_t>(&current_proc);
    const uint64_t rtVnGetpath   = reinterpret_cast<uint64_t>(&vn_getpath);
    const HookStatus resSt = resolve_runtime_targets(disk, rtCurrentProc, rtVnGetpath, gTargets);
    if (resSt != HookStatus::kInstalled) {
        gStatus = resSt;
        amdgpu::rdna4_logf("Garnet: webkit-mmap: dual-anchor slide verification failed (%s); inactive\n",
                           status_name(resSt));
        publish_telemetry(owner);
        return;
    }

    // Fail closed if mp_rendezvous_no_intrs is unavailable: never byte-patch live
    // kernel __TEXT on a single CPU while peer cores execute _mac_file_check_mmap.
    if (gTargets.mpRendezvousNoIntrs == 0ULL) {
        if (gProloguesOn) {
            (void)gAdaptiveMachine.commitProloguePatch(nullptr, 0u, false);
        }
        gStatus = HookStatus::kSymbolsMissing;
        amdgpu::rdna4_logf("Garnet: webkit-mmap: mp_rendezvous_no_intrs unavailable; failing closed\n");
        publish_telemetry(owner);
        return;
    }

    const uint8_t *targetCode = reinterpret_cast<const uint8_t *>(gTargets.macFileCheckMmap);
    uint8_t trampBytes[kTrampolineCapBytes] {};
    size_t trampLen = 0u;
    uint8_t detourBytes[kMaxPrologueBytes] {};
    const uint64_t hookAddr = reinterpret_cast<uint64_t>(&hooked_mac_file_check_mmap);

    if (gProloguesOn) {
        if (!gAdaptiveMachine.commitProloguePatch(targetCode, kMaxPrologueBytes, true)) {
            gStatus = HookStatus::kUnsupportedPrologue;
            amdgpu::rdna4_logf("Garnet: webkit-mmap: multi-prologue decode failed at %#llx "
                               "(darwin=%d first4=%02x %02x %02x %02x); inactive\n",
                               static_cast<unsigned long long>(gTargets.macFileCheckMmap),
                               version_major,
                               targetCode[0], targetCode[1], targetCode[2], targetCode[3]);
            publish_telemetry(owner);
            return;
        }
        const auto &mp = gAdaptiveMachine.prologue();
        gPrologue.len = mp.len;
        memcpy(gPrologue.bytes, mp.bytes, mp.len);
        const uint64_t resumeAddr = gTargets.macFileCheckMmap + mp.len;
        if (!garnet::v030::encode_trampoline(trampBytes, sizeof(trampBytes), mp, resumeAddr, trampLen) ||
            !garnet::v030::encode_detour(detourBytes, sizeof(detourBytes), mp.len, hookAddr)) {
            (void)gAdaptiveMachine.disarm();
            gStatus = HookStatus::kUnsupportedPrologue;
            publish_telemetry(owner);
            return;
        }
    } else {
        if (!decode_safe_prologue(targetCode, kMaxPrologueBytes, gPrologue)) {
            gStatus = HookStatus::kUnsupportedPrologue;
            amdgpu::rdna4_logf("Garnet: webkit-mmap: unsupported _mac_file_check_mmap prologue at %#llx "
                               "(first4=%02x %02x %02x %02x); inactive\n",
                               static_cast<unsigned long long>(gTargets.macFileCheckMmap),
                               targetCode[0], targetCode[1], targetCode[2], targetCode[3]);
            publish_telemetry(owner);
            return;
        }
        const uint64_t resumeAddr = gTargets.macFileCheckMmap + gPrologue.len;
        if (!encode_trampoline(trampBytes, sizeof(trampBytes), gPrologue, resumeAddr, trampLen) ||
            !encode_detour(detourBytes, sizeof(detourBytes), gPrologue.len, hookAddr)) {
            gStatus = HookStatus::kUnsupportedPrologue;
            publish_telemetry(owner);
            return;
        }
    }

    gFgGetVnode   = reinterpret_cast<FgGetVnodeFn>(gTargets.fgGetVnode);
    __atomic_store_n(&gProcBestName,
                     reinterpret_cast<ProcBestNameFn>(gTargets.procBestName),
                     __ATOMIC_RELEASE);
    gMpRendezvous = reinterpret_cast<MpRendezvousFn>(gTargets.mpRendezvousNoIntrs);
    gOrigMmap     = &garnet_webkit_mmap_trampoline;

    // 1. Populate our kext's aligned .text trampoline BEFORE activating the detour.
    write_kernel_text_local(reinterpret_cast<uintptr_t>(&garnet_webkit_mmap_trampoline),
                            trampBytes, trampLen);

    // 2. Patch _mac_file_check_mmap entry atomically across all CPUs.
    __atomic_store_n(&gVtXpcMmapOn, vtMmapOn ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUninstalling, 0u, __ATOMIC_RELEASE);
    if (!patch_kernel_text_smp(static_cast<uintptr_t>(gTargets.macFileCheckMmap),
                               detourBytes, gPrologue.len)) {
        if (gProloguesOn) (void)gAdaptiveMachine.disarm();
        gStatus = HookStatus::kSymbolsMissing;
        publish_telemetry(owner);
        return;
    }

    __atomic_store_n(&gInstalled, 1u, __ATOMIC_RELEASE);
    gStatus = HookStatus::kInstalled;
    amdgpu::rdna4_logf("Garnet: webkit-mmap: installed on _mac_file_check_mmap=%#llx "
                       "(slide=%#llx, prologue=%zuB, profile=%s, darwin=%d, smp_rendezvous=%u, vt_gva=%u)\n",
                       static_cast<unsigned long long>(gTargets.macFileCheckMmap),
                       static_cast<unsigned long long>(gTargets.slide),
                       gPrologue.len,
                       gProloguesOn ? garnet::v030::prologue_profile_name(gAdaptiveMachine.prologue().profile) : "legacy",
                       version_major,
                       gMpRendezvous ? 1u : 0u, vtMmapOn ? 1u : 0u);
    publish_telemetry(owner);
}

} // namespace

namespace garnet_webkit {

void install(IOService *owner) {
    HookLifecycleGuard guard;
    if (!guard.acquired) return;
    install_impl(owner, /*isRetry=*/false);
}

void retry_deferred(IOService *owner) {
    if (__atomic_load_n(&gInstalled, __ATOMIC_ACQUIRE) != 0u) return;
    HookLifecycleGuard guard;
    if (!guard.acquired) return;
    if (__atomic_load_n(&gInstalled, __ATOMIC_ACQUIRE) != 0u) return;
    if (!should_retry_deferred(gStatus)) return;
    install_impl(owner, /*isRetry=*/true);
}

void uninstall() {
    HookLifecycleGuard guard;
    if (!guard.acquired) return;
    if (__atomic_load_n(&gInstalled, __ATOMIC_ACQUIRE) == 0u) {
        if (gProloguesOn) (void)gAdaptiveMachine.disarm();
        if (gStatus == HookStatus::kDeferredRootMount) {
            gStatus = HookStatus::kUninstalled;
        }
        return;
    }

    __atomic_store_n(&gVtXpcMmapOn, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gUninstalling, 1u, __ATOMIC_RELEASE);
    if (gTargets.macFileCheckMmap != 0ULL && gPrologue.len >= kMinDetourBytes) {
        (void)patch_kernel_text_smp(static_cast<uintptr_t>(gTargets.macFileCheckMmap),
                                    gPrologue.bytes, gPrologue.len);
    }

    // Drain all in-flight wrapper invocations unconditionally (blocking VFS calls may
    // exceed 200 ms), followed by a quiescent grace period for threads between the
    // restored detour jump and gActiveCalls++.
    while (__atomic_load_n(&gActiveCalls, __ATOMIC_ACQUIRE) != 0u) {
        IOSleep(1);
    }
    IOSleep(50);
    while (__atomic_load_n(&gActiveCalls, __ATOMIC_ACQUIRE) != 0u) {
        IOSleep(1);
    }

    __atomic_store_n(&gInstalled, 0u, __ATOMIC_RELEASE);
    if (gProloguesOn) (void)gAdaptiveMachine.disarm();
    gStatus = HookStatus::kUninstalled;
    amdgpu::rdna4_logf("Garnet: webkit-mmap: restored _mac_file_check_mmap "
                       "(allowed=%llu, vtxpc_allowed=%llu, passed_deny=%llu)\n",
                       static_cast<unsigned long long>(__atomic_load_n(&gAllowCount, __ATOMIC_RELAXED)),
                       static_cast<unsigned long long>(__atomic_load_n(&gVtXpcAllowCnt, __ATOMIC_RELAXED)),
                       static_cast<unsigned long long>(__atomic_load_n(&gPassDenyCount, __ATOMIC_RELAXED)));
}

void reevaluate_amfi_clearance(IOService *owner) {
    HookLifecycleGuard guard;
    if (!guard.acquired) return;
    if (!gProloguesOn) return;
    const auto probe = probe_amfi_native_clearance();
    const auto action = gAdaptiveMachine.applyAmfiProbe(probe);
    if (action == garnet::v030::HookPatchAction::kRemovePatch &&
        __atomic_load_n(&gInstalled, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gVtXpcMmapOn, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gUninstalling, 1u, __ATOMIC_RELEASE);
        if (gTargets.macFileCheckMmap != 0ULL && gPrologue.len >= kMinDetourBytes) {
            (void)patch_kernel_text_smp(static_cast<uintptr_t>(gTargets.macFileCheckMmap),
                                        gPrologue.bytes, gPrologue.len);
        }
        while (__atomic_load_n(&gActiveCalls, __ATOMIC_ACQUIRE) != 0u) {
            IOSleep(1);
        }
        IOSleep(50);
        while (__atomic_load_n(&gActiveCalls, __ATOMIC_ACQUIRE) != 0u) {
            IOSleep(1);
        }
        __atomic_store_n(&gInstalled, 0u, __ATOMIC_RELEASE);
        gStatus = HookStatus::kAutoSkippedAmfiNative;
        amdgpu::rdna4_logf("Garnet: webkit-mmap: AMFIAnchor native clearance confirmed post-boot; removed kernel text patch\n");
    }
    publish_telemetry(owner);
}

void set_vt_xpc_mmap(bool enabled) {
    __atomic_store_n(&gVtXpcMmapOn, enabled ? 1u : 0u, __ATOMIC_RELEASE);
}

bool vt_xpc_mmap_enabled() {
    return __atomic_load_n(&gVtXpcMmapOn, __ATOMIC_ACQUIRE) != 0u;
}

uint64_t allow_count() {
    return __atomic_load_n(&gAllowCount, __ATOMIC_RELAXED);
}

uint64_t vt_xpc_allow_count() {
    return __atomic_load_n(&gVtXpcAllowCnt, __ATOMIC_RELAXED);
}

void current_proc_name(char *buf, size_t cap) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    const ProcBestNameFn fn = __atomic_load_n(&gProcBestName, __ATOMIC_ACQUIRE);
    if (fn) {
        proc_t p = current_proc();
        const char *best = p ? fn(p) : nullptr;
        if (best && best[0] != '\0') {
            size_t i = 0u;
            while (i + 1u < cap && best[i] != '\0') {
                buf[i] = best[i];
                ++i;
            }
            buf[i] = '\0';
            return;
        }
    }
    proc_name(proc_selfpid(), buf, static_cast<int>(cap));
    buf[cap - 1u] = '\0';
}

} // namespace garnet_webkit
