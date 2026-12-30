/*
 * garnet_surface.m - Production ObjC ABI shell over core/gm_surface_display:
 * WindowServer OPTIMAL VRAM surface pool (gm_vram_surf_cache_t), Tier 2 Full-BAR
 * Shared VRAM Shadow consumer (same-session RADV selectors 44/45 with atomic 64 B
 * bind metadata, GPU timeline fence cache, 50 ms quiescence & capture exclusion),
 * IOSurface import & linear VkImage cache (gm_impcache_t), and resource ledger
 * (gm_ledger_t).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_resources_internal.h"
#include "GarnetNativeABI.h"
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>

typedef int (*gm_radv_rdna4n_call_fn)(VkDevice device,
                                      uint32_t sel,
                                      const uint64_t *sin,
                                      uint32_t nsin,
                                      const void *stin,
                                      size_t stinsz,
                                      uint64_t *sout,
                                      uint32_t *nsout,
                                      void *stout,
                                      size_t *stoutsz);

static gm_vram_surf_cache_t       g_vsCache;
static gm_impcache_t              g_impCache;
static _Atomic bool               g_impCacheReady = false;
static gm_ledger_t                g_ledger;
static pthread_mutex_t            g_surfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t            g_surfInitMu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool               g_surfBasicReady = false;
static _Atomic bool               g_surfReady = false;
static gm_radv_rdna4n_call_fn     g_radvRdna4nCall = NULL;
static gm_shadow_fence_cache_t    g_shadowFences;
static pthread_mutex_t            g_vsReadbackStgMu = PTHREAD_MUTEX_INITIALIZER;
static RDNA4Buffer               *g_vsReadbackStgBuf = nil;
static size_t                     g_vsReadbackStgCap = 0u;

static void *gm_surface_radv_dlhandle(void) {
    /* garnet_backend.m opens libvulkan_radeon.dylib with RTLD_LOCAL; resolve via dladdr + RTLD_NOLOAD. */
    if (RDNA4R.coreDev.vk.get_instance_proc_addr) {
        Dl_info dli;
        memset(&dli, 0, sizeof(dli));
        if (dladdr((const void *)RDNA4R.coreDev.vk.get_instance_proc_addr, &dli) != 0 &&
            dli.dli_fname && dli.dli_fname[0]) {
            void *h = dlopen(dli.dli_fname, RTLD_NOW | RTLD_NOLOAD);
            if (h) return h;
        }
    }
    return RTLD_DEFAULT;
}

static BOOL  gm_surface_ensure_init(void);
static uint32_t gm_ws_classify_caller_flags(void);

#define GM_CALLER_DISP     (1u << 0)
#define GM_CALLER_HDR_PROC (1u << 1)
#define GM_CALLER_CAPTURE  (1u << 2)

static int gm_shadow_fence_import_cb(void *ctx, uint64_t token, VkSemaphore *outSem) {
    (void)ctx;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1 || !outSem)
        return -ENOSYS;
    return RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1(RDNA4R.dev, token, outSem);
}

static void gm_shadow_fence_destroy_cb(void *ctx, VkSemaphore sem) {
    (void)ctx;
    if (sem != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_semaphore) {
        RDNA4R.coreDev.vk.destroy_semaphore(RDNA4R.dev, sem, NULL);
    }
}

static VkSemaphore gm_shadow_fence_acquire(uint64_t token) {
    if (token == 0ull || !RDNA4R.ok) return VK_NULL_HANDLE;
    if (!gm_surface_ensure_init()) return VK_NULL_HANDLE;
    return gm_shadow_fence_cache_acquire(&g_shadowFences, token);
}

GARNET_INTERNAL void rdna4_shadow_fence_release(uint64_t exportToken) {
    if (exportToken == 0ull) return;
    if (!gm_surface_ensure_init()) return;
    gm_shadow_fence_cache_release(&g_shadowFences, exportToken);
}

GARNET_INTERNAL BOOL rdna4_ioaccel_res_sync_seed_flags(RDNA4Texture *tex,
                                                       BOOL skipPageon,
                                                       BOOL forWrite,
                                                       VkSemaphore *outWaitSem,
                                                       uint64_t *outWaitVal,
                                                       BOOL *outDidPageon,
                                                       BOOL *outExternalWrite) {
    if (outWaitSem) *outWaitSem = VK_NULL_HANDLE;
    if (outWaitVal) *outWaitVal = 0ull;
    if (outDidPageon) *outDidPageon = NO;
    if (outExternalWrite) *outExternalWrite = NO;
    if (!tex) return NO;
    RDNA4Texture *root = tex;
    while (root && root->_parentTex) root = root->_parentTex;
    if (!root || !root->_ioAccelSharedVram || !root->_ios ||
        !root->_iosId || !root->_ioAccelResId || !RDNA4R.ok ||
        RDNA4R.dev == VK_NULL_HANDLE) {
        return NO;
    }
    if (!gm_surface_ensure_init() || !g_radvRdna4nCall) return NO;

    const uint32_t prevSeed = atomic_load_explicit(&root->_iosLastSeed, memory_order_acquire);
    pthread_mutex_lock(&g_surfMu);
    const uint64_t prevToken = root->_ioAccelSyncFenceToken;
    const uint64_t prevVal = root->_ioAccelSyncFenceVal;
    pthread_mutex_unlock(&g_surfMu);

    const uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(root->_ios);
    struct rdna4n_ioaccel_res_sync_in in;
    struct rdna4n_ioaccel_res_sync_out out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.op = RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED;
    in.flags = (skipPageon ? RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON : 0u) |
               (forWrite ? RDNA4N_IOACCEL_SYNC_F_FOR_WRITE : 0u);
    in.iosurface_id = root->_iosId;
    in.ioaccel_resource_id = root->_ioAccelResId;
    in.cur_seed = curSeed;

    size_t outSz = sizeof(out);
    int rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
                              NULL, 0u, &in, sizeof(in),
                              NULL, NULL, &out, &outSz);
    if (forWrite && (rc != 0 || outSz < sizeof(out) || out.status == RDNA4N_IOACCEL_RES_ERR_BAD_ARG)) {
        /* Older kernel without FOR_WRITE support: retry preserving SKIP_PAGEON if requested. */
        in.flags = skipPageon ? RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON : 0u;
        memset(&out, 0, sizeof(out));
        outSz = sizeof(out);
        rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
                              NULL, 0u, &in, sizeof(in),
                              NULL, NULL, &out, &outSz);
    }
    if (skipPageon && (rc != 0 || outSz < sizeof(out) || out.status == RDNA4N_IOACCEL_RES_ERR_BAD_ARG)) {
        /* Older kernel without SKIP_PAGEON support: retry cleanly with flags=0. */
        in.flags = 0u;
        memset(&out, 0, sizeof(out));
        outSz = sizeof(out);
        rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
                              NULL, 0u, &in, sizeof(in),
                              NULL, NULL, &out, &outSz);
    }
    if (rc != 0 || outSz < sizeof(out) || out.status != RDNA4N_IOACCEL_RES_OK) {
        pthread_mutex_lock(&g_surfMu);
        if (root->_shadowWaitSem != VK_NULL_HANDLE && root->_shadowWaitVal != 0ull) {
            if (outWaitSem) *outWaitSem = root->_shadowWaitSem;
            if (outWaitVal) *outWaitVal = root->_shadowWaitVal;
        }
        pthread_mutex_unlock(&g_surfMu);
        return NO;
    }

    const BOOL didPageon = ((out.flags & RDNA4N_IOACCEL_SYNC_F_PAGEON_DONE) != 0u) ? YES : NO;
    const BOOL externalWrite = gm_ioaccel_sync_did_external_write(
        didPageon ? true : false, prevSeed, out.synced_seed,
        prevToken, prevVal, out.fence_export_token, out.fence_value) ? YES : NO;
    if (outDidPageon) *outDidPageon = didPageon;
    if (outExternalWrite) *outExternalWrite = externalWrite;

    atomic_store_explicit(&root->_iosLastSeed, out.synced_seed, memory_order_release);

    uint64_t token = out.fence_export_token;
    uint64_t val = out.fence_value;
    if (token == 0ull || val == 0ull) {
        pthread_mutex_lock(&g_surfMu);
        root->_shadowWaitVal = 0ull;
        root->_shadowFenceValue = 0ull;
        root->_ioAccelSyncFenceToken = 0ull;
        root->_ioAccelSyncFenceVal = 0ull;
        pthread_mutex_unlock(&g_surfMu);
        return YES;
    }

    VkSemaphore wsem = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_surfMu);
    if (root->_shadowFenceHeld && root->_shadowFenceToken == token &&
        root->_shadowWaitSem != VK_NULL_HANDLE) {
        wsem = root->_shadowWaitSem;
        root->_shadowWaitVal = val;
        root->_shadowFenceValue = val;
        root->_ioAccelSyncFenceToken = token;
        root->_ioAccelSyncFenceVal = val;
        pthread_mutex_unlock(&g_surfMu);
    } else {
        pthread_mutex_unlock(&g_surfMu);
        wsem = gm_shadow_fence_acquire(token);
        if (wsem != VK_NULL_HANDLE) {
            uint64_t oldToken = 0ull;
            pthread_mutex_lock(&g_surfMu);
            if (root->_shadowFenceHeld && root->_shadowFenceToken != 0ull) {
                oldToken = root->_shadowFenceToken;
            }
            root->_shadowFenceToken = token;
            root->_shadowFenceValue = val;
            root->_shadowWaitSem = wsem;
            root->_shadowWaitVal = val;
            root->_shadowFenceHeld = YES;
            root->_ioAccelSyncFenceToken = token;
            root->_ioAccelSyncFenceVal = val;
            pthread_mutex_unlock(&g_surfMu);
            if (oldToken != 0ull) {
                rdna4_shadow_fence_release(oldToken);
            }
        }
    }
    if (wsem != VK_NULL_HANDLE) {
        uint64_t curVal = 0ull;
        bool curOk = false;
        if (RDNA4R.coreDev.vk.get_semaphore_counter_value) {
            VkResult cr = RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, wsem, &curVal);
            curOk = (cr == VK_SUCCESS);
        }
        if (gm_ioaccel_sync_should_attach_wait(token, val, curOk, curVal)) {
            if (outWaitSem) *outWaitSem = wsem;
            if (outWaitVal) *outWaitVal = val;
        } else {
            pthread_mutex_lock(&g_surfMu);
            if (root->_shadowFenceToken == token && root->_shadowWaitVal <= val) {
                root->_shadowWaitVal = 0ull;
            }
            pthread_mutex_unlock(&g_surfMu);
        }
    } else {
        pthread_mutex_lock(&g_surfMu);
        root->_shadowWaitVal = 0ull;
        pthread_mutex_unlock(&g_surfMu);
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_ioaccel_res_sync_seed_ex(RDNA4Texture *tex,
                                                    BOOL skipPageon,
                                                    VkSemaphore *outWaitSem,
                                                    uint64_t *outWaitVal,
                                                    BOOL *outDidPageon,
                                                    BOOL *outExternalWrite) {
    return rdna4_ioaccel_res_sync_seed_flags(tex, skipPageon, NO, outWaitSem, outWaitVal,
                                             outDidPageon, outExternalWrite);
}

GARNET_INTERNAL BOOL rdna4_ioaccel_res_sync_seed(RDNA4Texture *tex,
                                                 VkSemaphore *outWaitSem,
                                                 uint64_t *outWaitVal) {
    return rdna4_ioaccel_res_sync_seed_flags(tex, NO, NO, outWaitSem, outWaitVal, NULL, NULL);
}

GARNET_INTERNAL BOOL rdna4_ioaccel_res_publish_write(RDNA4Texture *tex,
                                                     uint32_t syncobjHandle,
                                                     uint64_t fenceValue) {
    if (!tex) return NO;
    RDNA4Texture *root = tex;
    while (root && root->_parentTex) root = root->_parentTex;
    if (!root || !root->_ioAccelSharedVram || !root->_ios ||
        !root->_iosId || !root->_ioAccelResId || !RDNA4R.ok ||
        RDNA4R.dev == VK_NULL_HANDLE) {
        return NO;
    }
    if (!gm_surface_ensure_init() || !g_radvRdna4nCall) return NO;

    const uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(root->_ios);
    struct rdna4n_ioaccel_res_sync_in in;
    struct rdna4n_ioaccel_res_sync_out out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.op = RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE;
    in.iosurface_id = root->_iosId;
    in.ioaccel_resource_id = root->_ioAccelResId;
    in.cur_seed = curSeed;
    if (syncobjHandle != 0u && fenceValue != 0ull) {
        in.flags = RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ;
        in.syncobj_handle = syncobjHandle;
        in.fence_value = fenceValue;
    }

    size_t outSz = sizeof(out);
    int rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
                              NULL, 0u, &in, sizeof(in),
                              NULL, NULL, &out, &outSz);
    if (rc != 0 || outSz < sizeof(out) || out.status != RDNA4N_IOACCEL_RES_OK) {
        return NO;
    }

    atomic_store_explicit(&root->_iosLastSeed, out.synced_seed, memory_order_release);
    if (out.fence_export_token != 0ull && out.fence_value != 0ull) {
        pthread_mutex_lock(&g_surfMu);
        root->_ioAccelSyncFenceToken = out.fence_export_token;
        root->_ioAccelSyncFenceVal = out.fence_value;
        pthread_mutex_unlock(&g_surfMu);
    }
    return YES;
}

static BOOL gm_surface_ensure_init(void) {
    if (atomic_load_explicit(&g_surfReady, memory_order_acquire)) return YES;
    pthread_mutex_lock(&g_surfInitMu);
    if (!atomic_load_explicit(&g_surfBasicReady, memory_order_relaxed)) {
        gm_ledger_init(&g_ledger);
        atomic_store_explicit(&g_surfBasicReady, true, memory_order_release);
    }
    if (!RDNA4R.ok) {
        pthread_mutex_unlock(&g_surfInitMu);
        return NO;
    }
    if (!atomic_load_explicit(&g_surfReady, memory_order_relaxed)) {
        bool isWs = rdna4_is_ws() ? true : false;
        bool vsKill = (access("/private/tmp/garnet-no-vram-surf", F_OK) == 0);
        gm_vs_cache_init(&g_vsCache, &RDNA4R.coreDev, &RDNA4P.core, isWs, vsKill);
        gm_shadow_fence_cache_init(&g_shadowFences, &RDNA4P.core, NULL,
                                   gm_shadow_fence_import_cb, gm_shadow_fence_destroy_cb);

        /* Resolve RADV same-session GRNT call symbol once RADV is open (used by ioaccel_vram sync). */
        void *radvLib = gm_surface_radv_dlhandle();
        g_radvRdna4nCall = (gm_radv_rdna4n_call_fn)dlsym(radvLib, "radv_darwin_rdna4n_call");

        gm_vs_cache_set_vram_pressure(&g_vsCache,
                                      RDNA4R.vramPressure.supported
                                          ? RDNA4R.vramPressure.level
                                          : RDNA4N_VRAM_PRESSURE_NORMAL);

        gm_impcache_init(&g_impCache, &RDNA4R.coreDev, isWs, 0u);
        atomic_store_explicit(&g_impCacheReady, true, memory_order_release);
        atomic_store_explicit(&g_surfReady, true, memory_order_release);
    }
    pthread_mutex_unlock(&g_surfInitMu);
    return YES;
}

/* Returns true when nothing is left to write back: the copy completed, or the IOSurface is gone
 * or no longer fits the entry, so no retry could succeed and keeping it dirty would pin it. */
static bool gm_surface_readback_opt_to_ios(const gm_vram_surf_entry_t *e) {
    if (!e || !e->iosurface_id || e->opt_img == VK_NULL_HANDLE || !RDNA4R.ok) return false;
    IOSurfaceRef surf = IOSurfaceLookup(e->iosurface_id);
    if (!surf) return true;
    const RDNA4Fmt *f = rdna4_fmt(e->mtl_fmt);
    if (!f) { CFRelease(surf); return true; }

    const size_t np = IOSurfaceGetPlaneCount(surf);
    const BOOL multi = (np > 0u);
    const size_t surfW = multi ? IOSurfaceGetWidthOfPlane(surf, 0u) : IOSurfaceGetWidth(surf);
    const size_t surfH = multi ? IOSurfaceGetHeightOfPlane(surf, 0u) : IOSurfaceGetHeight(surf);
    const size_t bpr = multi ? IOSurfaceGetBytesPerRowOfPlane(surf, 0u) : IOSurfaceGetBytesPerRow(surf);
    const size_t w = e->width ? (size_t)e->width : surfW;
    const size_t h = e->height ? (size_t)e->height : surfH;
    const size_t tightRow = w * (size_t)f->bpp;
    const BOOL alignedRow = (f->bpp > 0u && bpr >= tightRow && (bpr % f->bpp) == 0u);
    const size_t stgBpr = alignedRow ? bpr : tightRow;
    const size_t total = stgBpr * h;
    if (!total || !f->bpp || !w || !h || bpr < tightRow || h > surfH) { CFRelease(surf); return true; }

    RDNA4Buffer *oldStg = nil;
    pthread_mutex_lock(&g_vsReadbackStgMu);
    if (!g_vsReadbackStgBuf || g_vsReadbackStgCap < total) {
        RDNA4Buffer *fresh = [[RDNA4Buffer alloc] initWithDevice:nil length:total
                                                         options:MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED
                                                           bytes:NULL noCopy:NO readOnly:NO heap:nil];
        if (!fresh || fresh->_buf == VK_NULL_HANDLE || !fresh->_ptr) {
            pthread_mutex_unlock(&g_vsReadbackStgMu);
            CFRelease(surf);
            return false;
        }
        oldStg = g_vsReadbackStgBuf;
        g_vsReadbackStgBuf = fresh;
        g_vsReadbackStgCap = total;
    }
    RDNA4Buffer *stg = g_vsReadbackStgBuf;

    const uint32_t rowPixels = (uint32_t)(stgBpr / f->bpp);
    const VkImageLayout origLay = (e->last_layout != VK_IMAGE_LAYOUT_UNDEFINED &&
                                   e->last_layout != VK_IMAGE_LAYOUT_PREINITIALIZED)
        ? e->last_layout
        : (RDNA4R.unifiedLayouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const VkImageLayout srcLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    BOOL copied = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = origLay,
            .newLayout = srcLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e->opt_img,
            .subresourceRange = {
                .aspectMask = f->barrierAspect,
                .baseMipLevel = 0u, .levelCount = 1u,
                .baseArrayLayer = 0u, .layerCount = 1u,
            },
        };
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0u, 0u, NULL, 0u, NULL, 1u, &toSrc);
        }
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = rowPixels,
            .bufferImageHeight = (uint32_t)h,
            .imageSubresource = {
                .aspectMask = f->barrierAspect,
                .mipLevel = 0u, .baseArrayLayer = 0u, .layerCount = 1u,
            },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { (uint32_t)w, (uint32_t)h, 1u },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, e->opt_img, srcLay,
                                                       stg->_buf, 1u, &bic);
        }
        VkImageMemoryBarrier toBack = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = srcLay,
            .newLayout = origLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e->opt_img,
            .subresourceRange = {
                .aspectMask = f->barrierAspect,
                .baseMipLevel = 0u, .levelCount = 1u,
                .baseArrayLayer = 0u, .layerCount = 1u,
            },
        };
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                0u, 0u, NULL, 0u, NULL, 1u, &toBack);
        }
        rdna4_host_visibility_barrier(cmd);
    }, NULL);

    bool ok = false;
    if (copied && IOSurfaceLock(surf, 0, NULL) == kIOReturnSuccess) {
        void *dst = multi ? IOSurfaceGetBaseAddressOfPlane(surf, 0u) : IOSurfaceGetBaseAddress(surf);
        if (dst) {
            if (bpr == tightRow) {
                memcpy(dst, stg->_ptr, total);
            } else {
                const uint8_t *srcRows = (const uint8_t *)stg->_ptr;
                uint8_t *dstRows = (uint8_t *)dst;
                for (size_t y = 0u; y < h; ++y) {
                    memcpy(dstRows + y * bpr, srcRows + y * stgBpr, tightRow);
                }
            }
            ok = true;
        }
        IOSurfaceUnlock(surf, 0, NULL);
    }
    pthread_mutex_unlock(&g_vsReadbackStgMu);
    (void)oldStg;
    CFRelease(surf);
    return ok;
}

/* Write-back callback: false means the VRAM pixels are still unsynced and must be kept. */
static bool gm_surface_flush_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    (void)ctx;
    return !e->dirty_for_ios || gm_surface_readback_opt_to_ios(e);
}

static void gm_imp_cf_release(void *p);

static BOOL gm_surface_upload_ios_to_opt(RDNA4Texture *tex, VkImage optImg, VkImageLayout endLay) {
    if (!tex || !tex->_ios || optImg == VK_NULL_HANDLE || !RDNA4R.ok) return NO;
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier || !RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) return NO;
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    if (!f || !f->bpp) return NO;
    if (IOSurfaceLock(tex->_ios, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return NO;
    const size_t np = IOSurfaceGetPlaneCount(tex->_ios);
    const BOOL multi = (np > 0u && tex->_iosPlane < np);
    void *src = multi ? IOSurfaceGetBaseAddressOfPlane(tex->_ios, tex->_iosPlane)
                      : IOSurfaceGetBaseAddress(tex->_ios);
    const size_t surfH = multi ? IOSurfaceGetHeightOfPlane(tex->_ios, tex->_iosPlane)
                               : IOSurfaceGetHeight(tex->_ios);
    const size_t bpr = multi ? IOSurfaceGetBytesPerRowOfPlane(tex->_ios, tex->_iosPlane)
                             : IOSurfaceGetBytesPerRow(tex->_ios);
    const size_t allocSz = IOSurfaceGetAllocSize(tex->_ios);
    const size_t h = tex->_h;
    const size_t w = tex->_w;
    size_t tightRow = 0u;
    size_t total = 0u;
    const BOOL geomOk = src != NULL && w > 0u && h > 0u && h <= surfH &&
                        !__builtin_mul_overflow(w, (size_t)f->bpp, &tightRow) &&
                        bpr >= tightRow && (bpr % f->bpp) == 0u &&
                        !__builtin_mul_overflow(bpr, h, &total) &&
                        total > 0u && total <= allocSz;
    RDNA4Buffer *stg = geomOk
        ? [[RDNA4Buffer alloc] initWithDevice:tex->_dev length:total
                                      options:MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED
                                        bytes:NULL noCopy:NO readOnly:NO heap:nil]
        : nil;
    BOOL copied = NO;
    if (stg && stg->_ptr && stg->_buf != VK_NULL_HANDLE) {
        if (stg->_mem.devLocal &&
            gm_vk_mem_type_is_wc_bar0(&RDNA4R.coreDev.mem_props, stg->_mem.mt)) {
            gm_wc_memcpy(stg->_ptr, src, total);
        } else {
            memcpy(stg->_ptr, src, total);
        }
        if (stg->_mem.devLocal) gm_wc_sfence();
        copied = YES;
    }
    IOSurfaceUnlock(tex->_ios, kIOSurfaceLockReadOnly, NULL);
    if (!copied) return NO;

    const uint32_t rowPixels = (uint32_t)(bpr / f->bpp);
    const VkImageLayout dstLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    return rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageMemoryBarrier toDst = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0u,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = dstLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = optImg,
            .subresourceRange = { f->barrierAspect, 0u, 1u, 0u, 1u },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, NULL, 0u, NULL, 1u, &toDst);
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = rowPixels,
            .bufferImageHeight = (uint32_t)h,
            .imageSubresource = { f->barrierAspect, 0u, 0u, 1u },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { (uint32_t)w, (uint32_t)h, 1u },
        };
        RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(cmd, stg->_buf, optImg, dstLay, 1u, &bic);
        VkImageMemoryBarrier toEnd = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = dstLay,
            .newLayout = endLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = optImg,
            .subresourceRange = { f->barrierAspect, 0u, 1u, 0u, 1u },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0u, 0u, NULL, 0u, NULL, 1u, &toEnd);
    }, NULL);
}

static BOOL gm_surface_attach_opt_img(RDNA4Texture *tex, VkImage optImg, uint64_t vsId,
                                      VkImageLayout curLay,
                                      VkImageUsageFlags vkUsage,
                                      VkImageCreateFlags imageFlags,
                                      BOOL hasStorage) {
    if (!tex || optImg == VK_NULL_HANDLE || vsId == 0ull) return NO;
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    if (!f) return NO;

    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = optImg,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = f->vk,
        .components = rdna4_view_map(f, tex->_swz),
        .subresourceRange = {
            .aspectMask = f->viewAspect,
            .baseMipLevel = 0u,
            .levelCount = 1u,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
    };
    VkImageView view = VK_NULL_HANDLE;
    const VkResult vr = rdna4_create_image_view(&vci, vkUsage, imageFlags, f, &view);
    if (!gm_render_image_view_ready(vr, view)) return NO;

    if (tex->_view != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_image_view) {
        RDNA4R.coreDev.vk.destroy_image_view(RDNA4R.dev, tex->_view, NULL);
        tex->_view = VK_NULL_HANDLE;
    }
    tex->_vsId = vsId;
    tex->_img = optImg;
    tex->_view = view;
    tex->_vsOwned = YES;
    tex->_vsSyncedWriteGen = 0ull;
    tex->_vkUsage = vkUsage;
    tex->_imageFlags = imageFlags;
    tex->_hasStorageUsage = hasStorage;
    tex->_layout = curLay;
    gm_dr_tracker_init(&tex->_layoutTracker, optImg, f->barrierAspect,
                       gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
    tex->_layoutTracker.current_layout = curLay;
    return YES;
}

static pthread_once_t g_surfEnvOnce = PTHREAD_ONCE_INIT;
static BOOL           g_surfWsVramAllowed = YES;
static BOOL           g_surfExplicitClass2 = NO;
static BOOL           g_surfNoClass2 = NO;

static void gm_surf_init_env_once(void) {
    const char *wsVramEnv = garnet_getenv("GARNET_WS_VRAM_SURF");
    g_surfWsVramAllowed = (!wsVramEnv || strcmp(wsVramEnv, "0") != 0) ? YES : NO;
    g_surfExplicitClass2 = (wsVramEnv && strcmp(wsVramEnv, "1") == 0) ? YES : NO;
    const char *noClass2Env = garnet_getenv("GARNET_NO_WS_CLASS2_VRAM");
    g_surfNoClass2 = (noClass2Env && strcmp(noClass2Env, "1") == 0) ? YES : NO;
}

GARNET_INTERNAL BOOL rdna4_vs_cache_has_iosurface(uint32_t iosId) {
    if (iosId == 0u || !rdna4_is_ws() || !atomic_load_explicit(&g_surfReady, memory_order_acquire)) {
        return NO;
    }
    BOOL found = NO;
    gm_mutex_lock(&g_vsCache.surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        const gm_vram_surf_entry_t *e = &g_vsCache.entries[i];
        if (e->occupied && e->iosurface_id == iosId && e->opt_img != VK_NULL_HANDLE) {
            found = YES;
            break;
        }
    }
    gm_mutex_unlock(&g_vsCache.surface_mu);
    return found;
}

GARNET_INTERNAL BOOL rdna4_vs_try_bind(RDNA4Texture *tex, const char *callerSym) {
    /* _disp display swapchain surfaces never enter g_vsCache (retired in 0.3.0):
     * unified GarnetDisplayPipe ioaccel_vram handles zero-copy GFX12 SW_64KB_2D + Inline DCC
     * scanout, and non-ioaccel fallback uses generic host_import CPU staging directly. */
    if (!tex || !tex->_ios || tex->_ioAccelSharedVram || tex->_disp || !RDNA4R.ok) return NO;
    if (!gm_vs_plane_allowed((uint32_t)tex->_iosPlane,
                             (uint32_t)IOSurfaceGetPlaneCount(tex->_ios))) return NO;
    if (!gm_surface_ensure_init()) return NO;

    const uint64_t nowNs = rdna4_now();
    VkImage optImg = VK_NULL_HANDLE;
    uint64_t vsId = 0ull;

    if (!callerSym && rdna4_is_ws() && (gm_ws_classify_caller_flags() & GM_CALLER_CAPTURE) != 0u) {
        callerSym = "CaptureSurface";
    }
    if (gm_vs_caller_is_capture(callerSym)) {
        /* Immediately flush any dirty Class 2 resident entry to DRAM before falling back
         * to host_import so Screen Sharing / capture callers read coherent pixels. */
        (void)gm_vs_cache_flush_iosurface(&g_vsCache, tex->_iosId, gm_surface_flush_cb, NULL);
        return NO;
    }

    /* Bind to an already-resident WindowServer VRAM surface entry when present. */
    pthread_once(&g_surfEnvOnce, gm_surf_init_env_once);
    const BOOL vsAllowed = g_surfWsVramAllowed;
    const BOOL explicitClass2 = g_surfExplicitClass2;
    const BOOL wantWrite = gm_mtl_usage_allows_write((uint32_t)tex->_gmUsage) ? YES : NO;
    const BOOL wantShaderWrite = ((tex->_gmUsage & MTLTextureUsageShaderWrite) != 0);
    const uint32_t curSeed = IOSurfaceGetSeed(tex->_ios);
    const VkImageLayout initLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (vsAllowed && tex->_pf != MTLPixelFormatA8Unorm) {
        VkImageLayout cachedLay = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t cachedSeed = 0u;
        bool seedValid = false;
        VkImageUsageFlags cachedUsage = 0u;
        VkImageCreateFlags cachedFlags = 0u;
        bool cachedHasStorage = false;
        bool needsReadBarrier = false;
        uint64_t cachedWriteGen = 0ull;
        if (gm_vs_cache_lookup_existing_ex(&g_vsCache, tex->_iosId,
                                           (uint32_t)tex->_w, (uint32_t)tex->_h,
                                           (uint32_t)tex->_pf, &optImg, &vsId,
                                           &cachedLay, &cachedSeed, &seedValid,
                                           &cachedUsage, &cachedFlags,
                                           &cachedHasStorage, &needsReadBarrier,
                                           &cachedWriteGen) &&
            vsId != 0ull && optImg != VK_NULL_HANDLE) {
            if (wantShaderWrite && !cachedHasStorage) {
                /* Fail closed to host_import when caller requests ShaderWrite on a non-storage slot;
                 * keep needs_read_barrier armed since this wrapper was not attached. */
                (void)gm_vs_cache_flush_one(&g_vsCache, vsId, gm_surface_flush_cb, NULL);
                gm_vs_cache_put(&g_vsCache, vsId);
                return NO;
            }
            if (!seedValid || cachedSeed != curSeed) {
                if (!gm_surface_upload_ios_to_opt(tex, optImg, initLay)) {
                    gm_vs_cache_put(&g_vsCache, vsId);
                    return NO;
                }
                gm_vs_cache_set_layout(&g_vsCache, vsId, initLay);
                gm_vs_cache_set_seed(&g_vsCache, vsId, curSeed, false, nowNs);
                cachedLay = initLay;
            } else if (cachedLay == VK_IMAGE_LAYOUT_UNDEFINED) {
                cachedLay = initLay;
            }
            if (!gm_surface_attach_opt_img(tex, optImg, vsId, cachedLay,
                                           cachedUsage, cachedFlags, cachedHasStorage ? YES : NO)) {
                gm_vs_cache_put(&g_vsCache, vsId);
                return NO;
            }
            if (needsReadBarrier || cachedWriteGen != 0ull) {
                tex->_writtenDirty = YES;
                if (needsReadBarrier) {
                    gm_vs_cache_clear_read_barrier(&g_vsCache, vsId, cachedWriteGen);
                }
            }
            return YES;
        }
    }

    /* Class 2 bounded VRAM pool: default ON for >=256x256 WindowServer RT/SW intermediates
     * (SkyLight layers/backdrops + HDRProcessor), bounded by 2-write admission and VRAM
     * pressure caps (kill-switch GARNET_NO_WS_CLASS2_VRAM=1; GARNET_WS_VRAM_SURF=0 disables all). */
    if (!wantWrite || !vsAllowed || tex->_pf == MTLPixelFormatA8Unorm ||
        !gm_vs_plane_allowed((uint32_t)tex->_iosPlane,
                             (uint32_t)IOSurfaceGetPlaneCount(tex->_ios)) ||
        tex->_w < GM_VS_CLASS2_MIN_DIM || tex->_h < GM_VS_CLASS2_MIN_DIM) {
        return NO;
    }
    if (!explicitClass2 && g_surfNoClass2) {
        return NO;
    }

    bool isNew = false;
    VkImageLayout cachedLay = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags slotUsage = 0u;
    VkImageCreateFlags slotFlags = 0u;
    bool slotHasStorage = false;
    VkResult r = gm_vs_cache_observe_and_bind_owned_ex(&g_vsCache, tex->_iosId,
                                                       (uint32_t)tex->_w, (uint32_t)tex->_h,
                                                       (uint32_t)tex->_pf, callerSym,
                                                       nowNs, wantShaderWrite ? true : false,
                                                       (void *)CFRetain(tex->_ios), gm_imp_cf_release,
                                                       &optImg, &vsId, &isNew, &cachedLay,
                                                       &slotUsage, &slotFlags, &slotHasStorage);
    if (r != VK_SUCCESS || vsId == 0ull || optImg == VK_NULL_HANDLE) return NO;

    if (isNew || !gm_vs_cache_seed_matches(&g_vsCache, vsId, curSeed)) {
        if (!gm_surface_upload_ios_to_opt(tex, optImg, initLay)) {
            gm_vs_cache_put(&g_vsCache, vsId);
            return NO;
        }
        gm_vs_cache_set_layout(&g_vsCache, vsId, initLay);
        gm_vs_cache_set_seed(&g_vsCache, vsId, curSeed, false, nowNs);
        cachedLay = initLay;
    } else if (cachedLay == VK_IMAGE_LAYOUT_UNDEFINED) {
        cachedLay = initLay;
    }
    if (!gm_surface_attach_opt_img(tex, optImg, vsId, cachedLay,
                                   slotUsage, slotFlags, slotHasStorage ? YES : NO)) {
        gm_vs_cache_put(&g_vsCache, vsId);
        return NO;
    }
    return YES;
}

static _Atomic int g_vsPressureEvictQueued = 0;

static dispatch_queue_t gm_vs_pressure_evict_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        q = dispatch_queue_create("org.garnet.metal.vs-pressure-evict", attr);
    });
    return q;
}

GARNET_INTERNAL void rdna4_vs_update_vram_pressure(uint32_t level) {
    if (!RDNA4R.ok || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_vram_pressure(&g_vsCache, level);
    if (level >= RDNA4N_VRAM_PRESSURE_WARN && gm_vs_cache_class2_over_cap(&g_vsCache)) {
        if (atomic_exchange_explicit(&g_vsPressureEvictQueued, 1, memory_order_acq_rel) == 0) {
            dispatch_async(gm_vs_pressure_evict_queue(), ^{
                (void)gm_vs_cache_evict_class2_for_pressure(&g_vsCache, gm_surface_flush_cb, NULL);
                atomic_store_explicit(&g_vsPressureEvictQueued, 0, memory_order_release);
            });
        }
    }
}

GARNET_INTERNAL void rdna4_vs_set_layout(uint64_t vsId, VkImageLayout layout) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_layout(&g_vsCache, vsId, layout);
}

GARNET_INTERNAL VkImageLayout rdna4_vs_get_layout(uint64_t vsId) {
    if (!vsId || !gm_surface_ensure_init()) return VK_IMAGE_LAYOUT_UNDEFINED;
    return gm_vs_cache_get_layout(&g_vsCache, vsId);
}

GARNET_INTERNAL void rdna4_vs_note_write(uint64_t vsId, BOOL isGfxAtt) {
    if (!vsId || !gm_surface_ensure_init()) return;
    (void)gm_vs_cache_note_write(&g_vsCache, vsId, isGfxAtt ? true : false);
}

GARNET_INTERNAL void rdna4_vs_set_last_writer_gfx_att(uint64_t vsId, BOOL isGfxAtt) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_last_writer_gfx_att(&g_vsCache, vsId, isGfxAtt ? true : false);
}

GARNET_INTERNAL void rdna4_vs_sync_tex_state(RDNA4Texture *tex) {
    RDNA4Texture *root = rdna4_tex_root(tex);
    if (!root || !root->_vsOwned || !root->_vsId || !gm_surface_ensure_init()) return;
    VkImageLayout liveLay = VK_IMAGE_LAYOUT_UNDEFINED;
    uint64_t liveWriteGen = 0ull;
    bool liveGfxAtt = false;
    if (!gm_vs_cache_sync_state(&g_vsCache, root->_vsId, &liveLay, &liveWriteGen, &liveGfxAtt)) {
        return;
    }
    if (liveLay != VK_IMAGE_LAYOUT_UNDEFINED) {
        root->_layout = liveLay;
        root->_layoutTracker.current_layout = liveLay;
    }
    if (liveWriteGen != root->_vsSyncedWriteGen) {
        root->_writtenDirty = YES;
    }
    root->_lastWriterWasGfxAttachment = liveGfxAtt ? YES : NO;
}

GARNET_INTERNAL void rdna4_vs_note_barrier(RDNA4Texture *tex, VkImageLayout layout, BOOL clearGfxAtt) {
    RDNA4Texture *root = rdna4_tex_root(tex);
    if (!root || !root->_vsOwned || !root->_vsId || !gm_surface_ensure_init()) return;
    const uint64_t gen = gm_vs_cache_note_barrier(&g_vsCache, root->_vsId, layout,
                                                  clearGfxAtt ? true : false);
    if (gen != 0ull) {
        root->_vsSyncedWriteGen = gen;
    }
}

GARNET_INTERNAL void rdna4_vs_note_write_seed(uint64_t vsId, uint32_t seed) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_seed(&g_vsCache, vsId, seed, true, rdna4_now());
}

GARNET_INTERNAL void rdna4_vs_put(uint64_t vsId) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_put(&g_vsCache, vsId);
}

GARNET_INTERNAL void rdna4_vs_wait_flush_done(uint64_t vsId) {
    (void)vsId;
    if (!gm_surface_ensure_init()) return;
    const uint64_t nowNs = rdna4_now();
    (void)gm_vs_cache_flush_idle(&g_vsCache, nowNs + GM_VS_IDLE_FLUSH_NS,
                                 gm_surface_flush_cb, NULL);
}

static void gm_imp_cf_release(void *p) {
    if (p) CFRelease((CFTypeRef)p);
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire_hostptr_ex(IOSurfaceRef surface, uint32_t plane,
                                                     void *hostBase, size_t hostAllocBytes,
                                                     uint32_t w, uint32_t h,
                                                     uint32_t mtlFmt, uint32_t bpr,
                                                     VkImage *imgOut, VkDeviceMemory *memOut,
                                                     BOOL *initedOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (initedOut) *initedOut = NO;
    const uint32_t sid = surface ? IOSurfaceGetID(surface) : 0u;
    if (!RDNA4R.ok || !surface || !sid || !hostBase || (((uintptr_t)hostBase & 4095u) != 0u)) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.coreDev.feats.external_memory_host || !vk->create_image ||
        !vk->get_mem_host_ptr_props || !vk->allocate_memory || !vk->bind_image_memory) {
        return NO;
    }
    if (!gm_surface_ensure_init()) return NO;

    gm_imp_key_t key = {
        .iosurface_id = sid,
        .width = w,
        .height = h,
        .mtl_fmt = mtlFmt,
        .bytes_per_row = bpr,
        .plane = plane,
        .host_base = (uintptr_t)hostBase,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    bool inited = false;
    if (gm_impcache_lookup(&g_impCache, &key, rdna4_now(), &mem, &img, &inited)) {
        if (img != VK_NULL_HANDLE && mem != VK_NULL_HANDLE) {
            if (imgOut) *imgOut = img;
            if (memOut) *memOut = mem;
            if (initedOut) *initedOut = inited ? YES : NO;
            return YES;
        }
    }

    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    if (!f) return NO;
    if (vk->get_pd_format_properties && RDNA4R.pd != VK_NULL_HANDLE) {
        VkFormatProperties lfp;
        memset(&lfp, 0, sizeof(lfp));
        vk->get_pd_format_properties(RDNA4R.pd, f->vk, &lfp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((lfp.linearTilingFeatures & need) != need) return NO;
    }

    VkExternalMemoryImageCreateInfo extImg = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const uint32_t qfis[2] = { RDNA4R.qfi, RDNA4R.computeQfi };
    const BOOL concurrentQ = (RDNA4R.asyncComputeOn && RDNA4R.qfi != RDNA4R.computeQfi) ? YES : NO;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &extImg,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = { w ? w : 1u, h ? h : 1u, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = concurrentQ ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrentQ ? 2u : 0u,
        .pQueueFamilyIndices = concurrentQ ? qfis : NULL,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };
    if (vk->create_image(RDNA4R.dev, &ici, NULL, &img) != VK_SUCCESS) return NO;

    /* Verify linear subresource layout matches the IOSurface plane pitch & zero offset exactly;
     * otherwise reject so caller falls back safely to host_import (OPTIMAL VRAM + staging). */
    if (!vk->get_image_subresource_layout) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    VkImageSubresource subres = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .mipLevel = 0u,
        .arrayLayer = 0u,
    };
    VkSubresourceLayout subLayout = { 0 };
    vk->get_image_subresource_layout(RDNA4R.dev, img, &subres, &subLayout);
    if (subLayout.offset != 0u || (bpr != 0u && subLayout.rowPitch != (VkDeviceSize)bpr)) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);
    const VkDeviceSize alignedAlloc = (VkDeviceSize)((mr.size + 4095u) & ~4095ull);
    if (alignedAlloc == 0u ||
        (mr.alignment > 1u && (((uintptr_t)hostBase) % (uintptr_t)mr.alignment) != 0u) ||
        (hostAllocBytes > 0u && alignedAlloc > ((hostAllocBytes + 4095u) & ~4095ull))) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    VkMemoryHostPointerPropertiesEXT hp = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
    };
    if (vk->get_mem_host_ptr_props(RDNA4R.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                   hostBase, &hp) != VK_SUCCESS) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits & hp.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
    if (mt < 0) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    VkImportMemoryHostPointerInfoEXT imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = hostBase,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &imp,
        .allocationSize = alignedAlloc,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkResult allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    if (allocR != VK_SUCCESS) {
        if (RDNA4P.on) {
            gm_memory_pool_reap(&RDNA4P.core,
                                atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                                rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
        }
        (void)gm_impcache_evict_idle(&g_impCache, UINT64_MAX);
        allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    }
    if (allocR != VK_SUCCESS ||
        vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    CFRetain(surface);
    if (!gm_impcache_insert_sized(&g_impCache, &key, mem, img, (void *)surface, gm_imp_cf_release,
                                  (uint64_t)alignedAlloc, rdna4_now())) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        CFRelease(surface);
        return NO;
    }
    if (imgOut) *imgOut = img;
    if (memOut) *memOut = mem;
    return YES;
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire_hostptr(IOSurfaceRef surface, uint32_t plane,
                                                  void *hostBase, size_t hostAllocBytes,
                                                  uint32_t w, uint32_t h,
                                                  uint32_t mtlFmt, uint32_t bpr,
                                                  VkImage *imgOut, VkDeviceMemory *memOut) {
    return rdna4_linimg_acquire_hostptr_ex(surface, plane, hostBase, hostAllocBytes,
                                           w, h, mtlFmt, bpr, imgOut, memOut, NULL);
}

GARNET_INTERNAL void rdna4_linimg_mark_inited(VkDeviceMemory mem) {
    if (mem == VK_NULL_HANDLE || !gm_surface_ensure_init()) return;
    gm_impcache_mark_inited(&g_impCache, mem);
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire(uint32_t sid, uint32_t w, uint32_t h,
                                          uint32_t mtlFmt, uint32_t bpr,
                                          VkImage *imgOut, VkDeviceMemory *memOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !sid) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_image || !vk->allocate_memory || !vk->bind_image_memory) return NO;
    if (!gm_surface_ensure_init()) return NO;

    gm_imp_key_t key = {
        .iosurface_id = sid,
        .width = w,
        .height = h,
        .mtl_fmt = mtlFmt,
        .bytes_per_row = bpr,
        .plane = 0u,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    bool inited = false;
    if (gm_impcache_lookup(&g_impCache, &key, rdna4_now(), &mem, &img, &inited)) {
        if (img != VK_NULL_HANDLE && mem != VK_NULL_HANDLE) {
            if (imgOut) *imgOut = img;
            if (memOut) *memOut = mem;
            return YES;
        }
    }

    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    if (!f) return NO;
    if (vk->get_pd_format_properties && RDNA4R.pd != VK_NULL_HANDLE) {
        VkFormatProperties lfp;
        memset(&lfp, 0, sizeof(lfp));
        vk->get_pd_format_properties(RDNA4R.pd, f->vk, &lfp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((lfp.linearTilingFeatures & need) != need) return NO;
    }
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = { w ? w : 1u, h ? h : 1u, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };
    if (vk->create_image(RDNA4R.dev, &ici, NULL, &img) != VK_SUCCESS)
        return NO;

    /* Always allocate and bind valid HOST_VISIBLE memory before caching or returning. */
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);
    int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
    if (mt < 0) mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mt < 0 || mr.size == 0u) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkResult allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    if (allocR != VK_SUCCESS) {
        if (RDNA4P.on) {
            gm_memory_pool_reap(&RDNA4P.core,
                                atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                                rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
        }
        (void)gm_impcache_evict_idle(&g_impCache, UINT64_MAX);
        allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    }
    if (allocR != VK_SUCCESS ||
        vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    if (!gm_impcache_insert_sized(&g_impCache, &key, mem, img, NULL, NULL, (uint64_t)mr.size, rdna4_now())) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        return NO;
    }
    if (imgOut) *imgOut = img;
    if (memOut) *memOut = mem;
    return YES;
}

GARNET_INTERNAL void rdna4_linimg_release(VkDeviceMemory mem) {
    if (mem == VK_NULL_HANDLE || !gm_surface_ensure_init()) return;
    gm_impcache_unref(&g_impCache, mem, rdna4_now());
}

GARNET_INTERNAL uint32_t rdna4_linimg_evict_idle(uint64_t nowNs) {
    if (!atomic_load_explicit(&g_impCacheReady, memory_order_acquire)) return 0u;
    return gm_impcache_evict_idle(&g_impCache, nowNs);
}

GARNET_INTERNAL uint32_t rdna4_linimg_flush_idle(void) {
    if (!atomic_load_explicit(&g_impCacheReady, memory_order_acquire)) return 0u;
    return gm_impcache_evict_idle(&g_impCache, UINT64_MAX);
}

GARNET_INTERNAL void rdna4_linimg_flush(void) {
    (void)rdna4_linimg_flush_idle();
}

GARNET_INTERNAL void rdna4_baseless_note(RDNA4Texture *tex) {
    if (!tex) return;
    (void)gm_surface_ensure_init();
    pthread_mutex_lock(&g_surfMu);
    if (!gm_ledger_touch(&g_ledger, tex->_resUid)) {
        (void)gm_ledger_insert(&g_ledger, tex->_resUid, 1u, (uint64_t)(tex->_w * tex->_h * 4u));
    }
    pthread_mutex_unlock(&g_surfMu);
}

GARNET_INTERNAL BOOL rdna4_ios_touch(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                     BOOL inEnc, BOOL writable, void (^endPass)(void)) {
    (void)inEnc;
    if (!cb || !t) return YES;
    if (writable && t->_hostReadOnly) {
        [cb rdna4Fail:rdna4_err(61, @"read-only NoCopy IOSurface write rejected")];
        return NO;
    }
    if (writable) {
        if (endPass) endPass();
        [cb rdna4IOWritten:t];
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (root && root->_vsId && !root->_ioAccelSharedVram && gm_surface_ensure_init()) {
            gm_vs_cache_mark_dirty(&g_vsCache, root->_vsId, rdna4_now());
        }
    }
    return YES;
}


typedef struct {
    bool     occupied;
    uint32_t sid;
    size_t   w, h, bpr, alloc;
} gm_disp_pos_cache_t;

static gm_disp_pos_cache_t g_dispPosCache[64];
static uint32_t            g_dispPosNext = 0u;
static pthread_mutex_t     g_dispPosMu = PTHREAD_MUTEX_INITIALIZER;

#define GM_BT_CACHE_CAP 128u
#define GM_BT_MAX_FRAMES 24

typedef struct {
    bool      valid;
    uint64_t  hash;
    uint32_t  count;
    uintptr_t head[4];
    uint32_t  flags;
} gm_bt_cache_entry_t;

static gm_bt_cache_entry_t g_btCache[GM_BT_CACHE_CAP];
static pthread_mutex_t     g_btCacheMu = PTHREAD_MUTEX_INITIALIZER;

/* Cached <execinfo.h> stack classifier: resolves dladdr() once per unique call stack
 * instead of allocating NSArray + taking dyld loader lock on every IOSurface wrap. */
static uint32_t gm_ws_classify_caller_flags(void) {
    void *frames[GM_BT_MAX_FRAMES];
    int n = backtrace(frames, GM_BT_MAX_FRAMES);
    if (n <= 1) return 0u;

    uint64_t h = UINT64_C(14695981039346656037);
    for (int i = 1; i < n; ++i) {
        uintptr_t p = (uintptr_t)frames[i];
        h ^= (uint64_t)p;
        h *= UINT64_C(1099511628211);
    }
    const uint32_t cnt = (uint32_t)(n - 1);
    uintptr_t head[4] = {
        (n > 1) ? (uintptr_t)frames[1] : 0u,
        (n > 2) ? (uintptr_t)frames[2] : 0u,
        (n > 3) ? (uintptr_t)frames[3] : 0u,
        (n > 4) ? (uintptr_t)frames[4] : 0u,
    };
    const uint32_t slot = (uint32_t)(h & (GM_BT_CACHE_CAP - 1u));

    pthread_mutex_lock(&g_btCacheMu);
    const gm_bt_cache_entry_t *e = &g_btCache[slot];
    if (e->valid && e->hash == h && e->count == cnt &&
        e->head[0] == head[0] && e->head[1] == head[1] &&
        e->head[2] == head[2] && e->head[3] == head[3]) {
        uint32_t flags = e->flags;
        pthread_mutex_unlock(&g_btCacheMu);
        return flags;
    }
    pthread_mutex_unlock(&g_btCacheMu);

    uint32_t flags = 0u;
    for (int i = 1; i < n; ++i) {
        Dl_info di;
        if (!dladdr(frames[i], &di) || !di.dli_sname) continue;
        if (strstr(di.dli_sname, "DisplaySurface") && strstr(di.dli_sname, "GetMTLTexture")) {
            flags |= GM_CALLER_DISP;
        }
        if (strstr(di.dli_sname, "HDRProcessor") || strstr(di.dli_sname, "DolbyVision")) {
            flags |= GM_CALLER_HDR_PROC;
        }
        if (gm_vs_caller_is_capture(di.dli_sname)) {
            flags |= GM_CALLER_CAPTURE;
        }
    }

    pthread_mutex_lock(&g_btCacheMu);
    g_btCache[slot] = (gm_bt_cache_entry_t){
        .valid = true,
        .hash = h,
        .count = cnt,
        .head = { head[0], head[1], head[2], head[3] },
        .flags = flags,
    };
    pthread_mutex_unlock(&g_btCacheMu);
    return flags;
}

GARNET_INTERNAL BOOL rdna4_is_capture_surface_caller(void) {
    return rdna4_is_ws() && (gm_ws_classify_caller_flags() & GM_CALLER_CAPTURE) != 0u;
}

GARNET_INTERNAL BOOL rdna4_classify_disp_surface(IOSurfaceRef surf, NSUInteger usage,
                                                 NSUInteger texW, NSUInteger texH,
                                                 NSUInteger plane) {
    if (!surf || plane > 0u || !gm_mtl_usage_allows_rt((uint32_t)usage)) return NO;
    if (!rdna4_is_ws()) return NO;

    const size_t sw = IOSurfaceGetWidth(surf);
    const size_t sh = IOSurfaceGetHeight(surf);
    if (texW != sw || texH != sh || sw < 1024u || sh < 600u) return NO;

    const uint32_t sid = (uint32_t)IOSurfaceGetID(surf);
    const size_t bpr = IOSurfaceGetBytesPerRow(surf);
    const size_t alloc = IOSurfaceGetAllocSize(surf);
    size_t needAlloc = 0u;
    if (bpr == 0u || __builtin_mul_overflow(bpr, sh, &needAlloc) || alloc < needAlloc) return NO;

    pthread_mutex_lock(&g_dispPosMu);
    for (uint32_t i = 0u; i < 64u; ++i) {
        const gm_disp_pos_cache_t *e = &g_dispPosCache[i];
        if (e->occupied && e->sid == sid && e->w == sw && e->h == sh &&
            e->bpr == bpr && e->alloc == alloc) {
            pthread_mutex_unlock(&g_dispPosMu);
            return YES;
        }
    }
    pthread_mutex_unlock(&g_dispPosMu);

    if ((gm_ws_classify_caller_flags() & GM_CALLER_DISP) == 0u) return NO;

    /* Cache only positive verdicts so a surface wrapped earlier by a non-display caller
     * still matches when DisplaySurface::GetMTLTexture wraps it later. */
    pthread_mutex_lock(&g_dispPosMu);
    g_dispPosCache[g_dispPosNext] = (gm_disp_pos_cache_t){
        .occupied = true,
        .sid = sid,
        .w = sw,
        .h = sh,
        .bpr = bpr,
        .alloc = alloc,
    };
    g_dispPosNext = (g_dispPosNext + 1u) % 64u;
    pthread_mutex_unlock(&g_dispPosMu);
    return YES;
}


/* Tracks in-flight CBs whose host_import IOSurface DRAM writeback has not yet finished
 * so a subsequent CB re-wrapping the same IOSurface waits for DRAM coherence before
 * uploading pixels. */
#define GM_IOS_PUB_MAX 32u
typedef struct {
    uint64_t token;
    uint32_t sid;
} gm_ios_pub_entry_t;

static pthread_mutex_t    g_iosPubMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     g_iosPubCond = PTHREAD_COND_INITIALIZER;
static gm_ios_pub_entry_t g_iosPub[GM_IOS_PUB_MAX];
static uint32_t           g_iosPubCount = 0u;
static _Atomic uint32_t   g_iosPubActive = 0u;

GARNET_INTERNAL void rdna4_ios_begin_pending_publish(uint64_t token, const uint32_t *sids, uint32_t count) {
    if (!token || !sids || !count) return;
    pthread_mutex_lock(&g_iosPubMu);
    for (uint32_t i = 0u; i < count && g_iosPubCount < GM_IOS_PUB_MAX; ++i) {
        if (sids[i] == 0u) continue;
        g_iosPub[g_iosPubCount++] = (gm_ios_pub_entry_t){ .token = token, .sid = sids[i] };
    }
    atomic_store_explicit(&g_iosPubActive, g_iosPubCount, memory_order_release);
    pthread_mutex_unlock(&g_iosPubMu);
}

GARNET_INTERNAL void rdna4_ios_end_pending_publish(uint64_t token) {
    if (!token || atomic_load_explicit(&g_iosPubActive, memory_order_acquire) == 0u) return;
    pthread_mutex_lock(&g_iosPubMu);
    uint32_t out = 0u;
    bool removed = false;
    for (uint32_t i = 0u; i < g_iosPubCount; ++i) {
        if (g_iosPub[i].token == token) {
            removed = true;
        } else {
            g_iosPub[out++] = g_iosPub[i];
        }
    }
    g_iosPubCount = out;
    atomic_store_explicit(&g_iosPubActive, g_iosPubCount, memory_order_release);
    if (removed) pthread_cond_broadcast(&g_iosPubCond);
    pthread_mutex_unlock(&g_iosPubMu);
}

GARNET_INTERNAL void rdna4_ios_wait_pending_publish(uint32_t sid) {
    if (sid == 0u || atomic_load_explicit(&g_iosPubActive, memory_order_acquire) == 0u) return;
    pthread_mutex_lock(&g_iosPubMu);
    const uint64_t deadlineNs = rdna4_now() + UINT64_C(500000000);
    for (;;) {
        bool found = false;
        for (uint32_t i = 0u; i < g_iosPubCount; ++i) {
            if (g_iosPub[i].sid == sid) { found = true; break; }
        }
        if (!found) break;
        const uint64_t nowNs = rdna4_now();
        if (nowNs >= deadlineNs) break;
        const uint64_t remNs = deadlineNs - nowNs;
        struct timespec ts;
#if defined(__APPLE__)
        ts.tv_sec = (time_t)(remNs / UINT64_C(1000000000));
        ts.tv_nsec = (long)(remNs % UINT64_C(1000000000));
        (void)pthread_cond_timedwait_relative_np(&g_iosPubCond, &g_iosPubMu, &ts);
#else
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = (uint64_t)ts.tv_nsec + remNs;
        ts.tv_sec += (time_t)(ns / UINT64_C(1000000000));
        ts.tv_nsec = (long)(ns % UINT64_C(1000000000));
        (void)pthread_cond_timedwait(&g_iosPubCond, &g_iosPubMu, &ts);
#endif
    }
    pthread_mutex_unlock(&g_iosPubMu);
}


GARNET_INTERNAL void rdna4_vs_note_submit(void) {
    if (rdna4_is_ws() && gm_surface_ensure_init()) {
        gm_vs_cache_note_submit(&g_vsCache, rdna4_now());
    }
}
