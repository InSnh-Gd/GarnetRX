//
//  fw_vfs_loader.cpp — Kernel VFS externalized firmware loader for Garnet.kext
//  (compiled active when GARNET_EMBED_FW=0; no-op when GARNET_EMBED_FW=1).
//
//  Opens /Library/Application Support/Garnet/firmware/<filename> read-only via
//  BootKC-exported vnode_open(FREAD | O_NOFOLLOW, VNODE_LOOKUP_NOFOLLOW) and
//  bounded vn_rdwr, validates root ownership, non-group/world-writable mode,
//  exact byte length, and constant-time SHA-256 against the compile-time
//  manifest pinned in __TEXT,__const, and retains the active ASIC's verified
//  64-byte-aligned buffers in wired IOMalloc memory across S3 / Mode-1 reset.
//
#ifndef GARNET_EMBED_FW
#define GARNET_EMBED_FW 1
#endif

#if !GARNET_EMBED_FW

#include "../fw/fw_table.h"
#include "../garnet_vfs_ready.h"
#include "amdgpu_asic.h"
#include "garnet_fw_loader_pure.h"
#include "rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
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

namespace amdgpu {

extern "C" {
extern const GarnetFwManifestEntry g_garnet_fw_manifest[garnet_fw::kFwChips][garnet_fw::kFwIdCount];
}

// Defined in fw_table.cpp when GARNET_EMBED_FW == 0.
void fw_table_publish_external(uint32_t chip, const garnet_fw::ExternalCache &cache);
void fw_table_clear_external();

namespace {

struct KernelFileHandle {
    vnode_t       vp;
    vfs_context_t ctx;
};

garnet_fw::ExternalCache g_cache {};
bool                     g_cacheInited = false;
IOLock                  *g_fwLock      = nullptr;

void ensure_cache_init() {
    if (!g_cacheInited) {
        g_cache.init_zero();
        g_cacheInited = true;
    }
}

bool chip_index_for(const AsicInfo *a, uint32_t &out) {
    if (!a) return false;
    if (a->id == AsicId::Navi48) { out = 0u; return true; }
    if (a->id == AsicId::Navi44) { out = 1u; return true; }
    return false;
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

bool query_vnode_attrs(vnode_t vp, vfs_context_t ctx, garnet_fw::VnodeAttrs &out) {
    out = garnet_fw::VnodeAttrs {};
    if (!vp || !ctx) return false;
    out.isDir = (vnode_isdir(vp) != 0);
    out.isReg = (vnode_isreg(vp) != 0);
    out.isSymlink = (vnode_islnk(vp) != 0);

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0) return false;
    if (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode)) return false;
    out.uid = static_cast<uint32_t>(va.va_uid);
    out.mode = static_cast<uint32_t>(va.va_mode);
    out.size = VATTR_IS_SUPPORTED(&va, va_data_size) ? static_cast<uint64_t>(va.va_data_size) : 0ULL;
    out.attrsValid = true;
    return true;
}

struct KernelStatWaitCtx {
    uint32_t budgetMs;
    uint32_t waitedMs;
    uint32_t polls;
};

bool kern_stat_dir_once(void *, const char *path, garnet_fw::VnodeAttrs *outAttrs,
                        bool *outTransient, bool *outNotFound) {
    if (outAttrs) *outAttrs = garnet_fw::VnodeAttrs {};
    if (outTransient) *outTransient = false;
    if (outNotFound) *outNotFound = false;
    if (!garnet_vfs::root_mounted()) {
        if (outNotFound) *outNotFound = true;
        if (outTransient) *outTransient = true;
        return false;
    }
    vfs_context_t ctx = vfs_context_current();
    if (!ctx || !path) {
        if (outNotFound) *outNotFound = true;
        return false;
    }

    vnode_t vp = nullptr;
    const int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (err != 0 || vp == nullptr) {
        if (outNotFound) *outNotFound = (err == ENOENT);
        if (outTransient) *outTransient = (err == ENOENT || err == EAGAIN);
        return false;
    }

    garnet_fw::VnodeAttrs attrs {};
    const bool ok = query_vnode_attrs(vp, ctx, attrs);
    vnode_close(vp, FREAD, ctx);
    if (!ok) return false;
    if (outAttrs) *outAttrs = attrs;
    return true;
}

void kern_sleep_ms(void *, uint32_t ms) {
    if (ms == 0u) return;
    if (!garnet_vfs::root_mounted()) {
        garnet_vfs::wait_iobsd_or_sleep_ms(ms);
        return;
    }
    IOSleep(ms);
}

bool kern_stat_dir(void *rawCtx, const char *path, garnet_fw::VnodeAttrs *outAttrs, bool *outNotFound) {
    auto *waitCtx = static_cast<KernelStatWaitCtx *>(rawCtx);
    const uint32_t budgetMs = (waitCtx && waitCtx->budgetMs > 0u)
                                  ? waitCtx->budgetMs
                                  : garnet_fw::kFwMountWaitBudgetMs;
    uint32_t waitedMs = 0u;
    uint32_t polls = 0u;
    const bool ok = garnet_fw::wait_for_fw_dir(
        path, budgetMs, &kern_stat_dir_once, &kern_sleep_ms, nullptr,
        outAttrs, outNotFound, &waitedMs, &polls);
    if (waitCtx) {
        waitCtx->waitedMs = waitedMs;
        waitCtx->polls = polls;
    }
    return ok;
}

void *kern_open_file(void *, const char *path, garnet_fw::VnodeAttrs *outAttrs,
                     bool *outNotFound, bool *outWasSymlink) {
    if (outAttrs) *outAttrs = garnet_fw::VnodeAttrs {};
    if (outNotFound) *outNotFound = false;
    if (outWasSymlink) *outWasSymlink = false;
    if (!garnet_vfs::root_mounted()) {
        if (outNotFound) *outNotFound = true;
        return nullptr;
    }
    vfs_context_t ctx = vfs_context_current();
    if (!ctx || !path) {
        if (outNotFound) *outNotFound = true;
        return nullptr;
    }

    vnode_t vp = nullptr;
    const int err = vnode_open(path, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (err != 0 || !vp) {
        if (outWasSymlink) *outWasSymlink = (err == ELOOP);
        if (outNotFound) *outNotFound = (err == ENOENT);
        return nullptr;
    }

    garnet_fw::VnodeAttrs attrs {};
    if (!query_vnode_attrs(vp, ctx, attrs)) {
        vnode_close(vp, FREAD, ctx);
        return nullptr;
    }
    if (outAttrs) *outAttrs = attrs;

    auto *fh = static_cast<KernelFileHandle *>(IOMalloc(sizeof(KernelFileHandle)));
    if (!fh) {
        vnode_close(vp, FREAD, ctx);
        return nullptr;
    }
    fh->vp = vp;
    fh->ctx = ctx;
    return fh;
}

bool kern_read_file(void *, void *fileHandle, uint8_t *dst, size_t len) {
    auto *fh = static_cast<KernelFileHandle *>(fileHandle);
    if (!fh || !fh->vp || !fh->ctx || !dst || len == 0u) return false;
    return read_exact_vnode(fh->vp, fh->ctx, 0, dst, len);
}

void kern_close_file(void *, void *fileHandle) {
    auto *fh = static_cast<KernelFileHandle *>(fileHandle);
    if (!fh) return;
    if (fh->vp && fh->ctx) {
        vnode_close(fh->vp, FREAD, fh->ctx);
    }
    IOFree(fh, sizeof(KernelFileHandle));
}

uint8_t *kern_alloc_aligned64(void *, size_t len, void **outAllocHandle, size_t *outAllocSize) {
    if (outAllocHandle) *outAllocHandle = nullptr;
    if (outAllocSize) *outAllocSize = 0u;
    if (len == 0u || len > garnet_fw::kMaxFwBlobBytes) return nullptr;
    const size_t total = len + 64u;
    void *raw = IOMalloc(total);
    if (!raw) return nullptr;
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t aligned = (base + 63u) & ~static_cast<uintptr_t>(63u);
    if (outAllocHandle) *outAllocHandle = raw;
    if (outAllocSize) *outAllocSize = total;
    return reinterpret_cast<uint8_t *>(aligned);
}

void kern_free_aligned64(void *, void *allocHandle, size_t allocSize) {
    if (allocHandle && allocSize > 0u) {
        IOFree(allocHandle, allocSize);
    }
}

garnet_fw::VfsOps make_kernel_vfs_ops(void *ctx = nullptr) {
    garnet_fw::VfsOps ops {};
    ops.ctx = ctx;
    ops.stat_dir = &kern_stat_dir;
    ops.open_file = &kern_open_file;
    ops.read_file = &kern_read_file;
    ops.close_file = &kern_close_file;
    ops.alloc_aligned64 = &kern_alloc_aligned64;
    ops.free_aligned64 = &kern_free_aligned64;
    return ops;
}

} // anonymous namespace

bool fw_ensure_loaded(const AsicInfo *asic, const char **outStatus, const char **outSource, uint32_t maxWaitMs) {
    if (!g_fwLock) g_fwLock = IOLockAlloc();
    if (g_fwLock) IOLockLock(g_fwLock);
    ensure_cache_init();

    uint32_t chip = 0u;
    if (!chip_index_for(asic, chip)) {
        g_cache.status = garnet_fw::FwLoadStatus::NoChipSelected;
        const char *stName = garnet_fw::status_name(g_cache.status);
        if (g_fwLock) IOLockUnlock(g_fwLock);
        if (outStatus) *outStatus = stName;
        if (outSource) *outSource = "unavailable";
        return false;
    }

    const bool wasLoaded = g_cache.loaded && g_cache.loadedChip == chip;
    KernelStatWaitCtx waitCtx {
        (maxWaitMs > 0u) ? maxWaitMs : garnet_fw::kFwMountWaitBudgetMs,
        0u,
        0u
    };
    const garnet_fw::VfsOps ops = make_kernel_vfs_ops(&waitCtx);
    const garnet_fw::FwLoadStatus st = g_cache.load_for_chip(chip, g_garnet_fw_manifest[chip], ops);
    if (st == garnet_fw::FwLoadStatus::ReadyExternal) {
        if (!wasLoaded) {
            fw_table_publish_external(chip, g_cache);
            if (waitCtx.waitedMs > 0u) {
                rdna4_logf("Garnet: fw-vfs: verified & loaded %u external blobs for %s (waited %u ms / %u polls, SHA-256 pinned, wired for S3)\n",
                           g_cache.loadedBlobCount, asic->family, waitCtx.waitedMs, waitCtx.polls);
            } else {
                rdna4_logf("Garnet: fw-vfs: verified & loaded %u external blobs for %s (SHA-256 pinned, wired for S3)\n",
                           g_cache.loadedBlobCount, asic->family);
            }
        }
        const char *stName = garnet_fw::status_name(st);
        if (g_fwLock) IOLockUnlock(g_fwLock);
        if (outStatus) *outStatus = stName;
        if (outSource) *outSource = "external-sha256-verified";
        return true;
    }

    fw_table_clear_external();
    const uint32_t failIdx = g_cache.failedId;
    const char *failBlob = (failIdx < garnet_fw::kFwIdCount &&
                            g_garnet_fw_manifest[chip][failIdx].filename[0] != '\0')
                               ? g_garnet_fw_manifest[chip][failIdx].filename
                               : garnet_fw::kFirmwareDirPath;
    const char *stName = garnet_fw::status_name(st);
    if (g_fwLock) IOLockUnlock(g_fwLock);

    rdna4_logf("Garnet: fw-vfs: FAIL-CLOSED (%s) on %s for %s (waited %u/%u ms, %u polls); refusing GPU bring-up\n",
               stName, failBlob, asic->family, waitCtx.waitedMs, waitCtx.budgetMs, waitCtx.polls);
    if (outStatus) *outStatus = stName;
    if (outSource) *outSource = "unavailable";
    return false;
}

void fw_release_runtime() {
    if (g_fwLock) IOLockLock(g_fwLock);
    fw_table_clear_external();
    if (g_cacheInited) {
        const garnet_fw::VfsOps ops = make_kernel_vfs_ops();
        g_cache.release(ops);
        g_cache.status = garnet_fw::FwLoadStatus::NotLoaded;
    }
    if (g_fwLock) IOLockUnlock(g_fwLock);
}

const char *fw_status_name() {
    if (!g_cacheInited) return garnet_fw::status_name(garnet_fw::FwLoadStatus::NotLoaded);
    return garnet_fw::status_name(g_cache.status);
}

const char *fw_source_name() {
    if (g_cacheInited && g_cache.loaded) return "external-sha256-verified";
    return "external-unloaded";
}

} // namespace amdgpu

#endif // !GARNET_EMBED_FW
