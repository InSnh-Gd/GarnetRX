/*
 * garnet_metal_internal.h - Slim cross-TU ObjC ABI coordination header for GarnetMetal.
 * Exposes the RDNA4R facade struct and GARNET_INTERNAL_EXTERN entry points consumed by
 * the 21+ untouched native Metal 3/4/RT/MetalFX/ICB/Arguments ObjC compilation units,
 * backed internally by the C Core modules (core/gm_*.{h,c}).
 */
#ifndef GARNET_METAL_INTERNAL_H
#define GARNET_METAL_INTERNAL_H

#ifndef GARNET_METAL_MODULAR_BUILD
#define GARNET_INTERNAL        static
#define GARNET_INTERNAL_EXTERN static
#else
#define GARNET_INTERNAL        __attribute__((visibility("hidden")))
#define GARNET_INTERNAL_EXTERN extern __attribute__((visibility("hidden")))
#endif

/* Direct ObjC dispatch for hot internal non-protocol, non-@selector helpers. */
#if defined(__APPLE__) && defined(__clang__) && defined(__OBJC__)
#  if __has_attribute(objc_direct)
#    define GM_OBJC_DIRECT __attribute__((objc_direct))
#  else
#    define GM_OBJC_DIRECT
#  endif
#  if __has_attribute(objc_externally_retained)
#    define GM_OBJC_EXT_RETAINED __attribute__((objc_externally_retained))
#  else
#    define GM_OBJC_EXT_RETAINED
#  endif
#else
#  define GM_OBJC_DIRECT
#  define GM_OBJC_EXT_RETAINED
#endif

#ifndef RDNA4_LAZY
#define RDNA4_LAZY 1
#endif
#ifndef RDNA4_9D
#define RDNA4_9D 1
#endif
#ifndef RDNA4_RELEASE
#define RDNA4_RELEASE 0
#endif
#ifndef RDNA4_BINARY_ARCHIVE_IMPL_INC
#define RDNA4_BINARY_ARCHIVE_IMPL_INC 1
#endif

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "core/gm_res_sync.h"

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <objc/message.h>
#endif

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES 1
#endif
#include <vulkan/vulkan.h>

/* Vulkan ICD function pointers resolved dynamically from libvulkan_radeon.dylib
 * when GarnetDevice opens the RADV instance/device (no direct ICD global imports). */
#define GARNET_VK_PROC_LIST(X) \
    X(vkGetDeviceProcAddr) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceImageFormatProperties) \
    X(vkDeviceWaitIdle) \
    X(vkQueueSubmit) \
    X(vkQueueWaitIdle) \
    X(vkQueueBindSparse) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkMapMemory) \
    X(vkUnmapMemory) \
    X(vkFlushMappedMemoryRanges) \
    X(vkInvalidateMappedMemoryRanges) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkBindBufferMemory) \
    X(vkGetBufferMemoryRequirements) \
    X(vkGetBufferMemoryRequirements2) \
    X(vkGetBufferDeviceAddress) \
    X(vkCreateImage) \
    X(vkDestroyImage) \
    X(vkBindImageMemory) \
    X(vkGetImageMemoryRequirements) \
    X(vkGetImageMemoryRequirements2) \
    X(vkGetImageSubresourceLayout) \
    X(vkCreateImageView) \
    X(vkDestroyImageView) \
    X(vkCreateSampler) \
    X(vkDestroySampler) \
    X(vkCreateShaderModule) \
    X(vkDestroyShaderModule) \
    X(vkCreatePipelineCache) \
    X(vkDestroyPipelineCache) \
    X(vkGetPipelineCacheData) \
    X(vkMergePipelineCaches) \
    X(vkCreateDescriptorSetLayout) \
    X(vkDestroyDescriptorSetLayout) \
    X(vkGetDescriptorSetLayoutSupport) \
    X(vkCreatePipelineLayout) \
    X(vkDestroyPipelineLayout) \
    X(vkCreateRenderPass) \
    X(vkDestroyRenderPass) \
    X(vkCreateFramebuffer) \
    X(vkDestroyFramebuffer) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreateComputePipelines) \
    X(vkDestroyPipeline) \
    X(vkCreateDescriptorPool) \
    X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) \
    X(vkResetCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkFreeCommandBuffers) \
    X(vkResetCommandBuffer) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkCreateFence) \
    X(vkDestroyFence) \
    X(vkWaitForFences) \
    X(vkResetFences) \
    X(vkGetFenceStatus) \
    X(vkCreateSemaphore) \
    X(vkDestroySemaphore) \
    X(vkWaitSemaphores) \
    X(vkSignalSemaphore) \
    X(vkGetSemaphoreCounterValue) \
    X(vkCreateQueryPool) \
    X(vkDestroyQueryPool) \
    X(vkGetQueryPoolResults) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdPushConstants) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdCopyBuffer) \
    X(vkCmdCopyImage) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCmdFillBuffer) \
    X(vkCmdBlitImage) \
    X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkCmdSetDepthBias) \
    X(vkCmdSetStencilCompareMask) \
    X(vkCmdSetStencilWriteMask) \
    X(vkCmdSetStencilReference) \
    X(vkCmdSetBlendConstants) \
    X(vkCmdBindVertexBuffers) \
    X(vkCmdBindIndexBuffer) \
    X(vkCmdDraw) \
    X(vkCmdDrawIndexed) \
    X(vkCmdDrawIndirect) \
    X(vkCmdDrawIndexedIndirect) \
    X(vkCmdDispatch) \
    X(vkCmdDispatchIndirect) \
    X(vkCmdResetQueryPool) \
    X(vkCmdBeginQuery) \
    X(vkCmdEndQuery) \
    X(vkCmdCopyQueryPoolResults)

#define GARNET_DECL_VK_PROC(name) GARNET_INTERNAL_EXTERN PFN_##name name;
GARNET_VK_PROC_LIST(GARNET_DECL_VK_PROC)
#undef GARNET_DECL_VK_PROC

#include "core/gm_common.h"
#include "core/gm_gate_policy.h"
#include "core/gm_vk_device.h"
#include "core/gm_timeline_wait.h"
#include "core/gm_memory_pool.h"
#include "core/gm_bytes_ring.h"
#include "core/gm_managed_lifecycle.h"
#include "core/gm_texture_format.h"
#include "core/gm_surface_display.h"
#include "core/gm_shader_cache.h"
#include "core/gm_pipeline_core.h"
#include "core/gm_binding_encode.h"
#include "core/gm_draw_dirty.h"
#include "core/gm_command_sched.h"
#include "core/gm_render_compute_encode.h"
#include "core/gm_sdma_blit.h"
#include "core/gm_states_residency.h"
#include "core/gm_timeline_sync.h"
#include "core/gm_dynamic_render.h"
#include "core/gm_shader_object.h"
#include "core/gm_desc_buffer.h"
#include "core/gm_hotpath_dispatch.h"
#include "core/gm_hazard.h"
#include "core/gm_pretranslate.h"

/* Pre-merge 'GRNT' ABI 2.2 mirror matching src/garnet/src/GarnetNativeABI.h byte-for-byte.
 * Skipped automatically once GarnetNativeABI.h defines RDNA4N_CAP_IOACCEL_RES. */
#ifndef RDNA4N_CAP_IOACCEL_RES
#define RDNA4N_CAP_IOACCEL_RES                      (1u << 23)
#define GARNET_CAP_IOACCEL_RES                      RDNA4N_CAP_IOACCEL_RES
#define RDNA4N_SEL_IOACCEL_RES_IMPORT               59u
#define RDNA4N_SEL_IOACCEL_RES_SYNC_STATE           60u
#define RDNA4N_SEL_COUNT_2_2                        61u

#define RDNA4N_IOACCEL_RES_OK                       0u
#define RDNA4N_IOACCEL_RES_ERR_DISABLED             1u
#define RDNA4N_IOACCEL_RES_ERR_NOT_FOUND            2u
#define RDNA4N_IOACCEL_RES_ERR_NOT_PERM             3u
#define RDNA4N_IOACCEL_RES_ERR_BAD_ARG              4u
#define RDNA4N_IOACCEL_RES_ERR_NO_MEM               5u
#define RDNA4N_IOACCEL_RES_ERR_SDMA                 6u
#define RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED          7u

#define RDNA4N_IOACCEL_IMPORT_F_EXPECT_CPU_CONTENTS (1u << 0)
#define RDNA4N_IOACCEL_IMPORT_F_WRITABLE            (1u << 1)

#define RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE        1u
#define RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED            2u
#define RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ           (1u << 0)
#define RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN             (1u << 1)
#define RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON           (1u << 2)
#define RDNA4N_IOACCEL_SYNC_F_FOR_WRITE             (1u << 3)
#define RDNA4N_IOACCEL_SYNC_F_PAGEON_DONE           (1u << 0)
#define RDNA4N_IOACCEL_SYNC_F_GPU_DIRTY             (1u << 1)
#define RDNA4N_IOACCEL_SYNC_F_VRAM_VALID            (1u << 2)
#define RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE         (1u << 3)
#define RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE       (1u << 4)

struct rdna4n_ioaccel_res_import_in {
    uint32_t iosurface_id;
    uint32_t ioaccel_resource_id;
    uint32_t cur_seed;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t bpr;
    uint32_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_import_in) == 32u,
                     "rdna4n_ioaccel_res_import_in must be 32 B");

struct rdna4n_ioaccel_res_import_out {
    uint32_t bo_handle;
    uint32_t vram_pitch;
    uint64_t bo_size;
    uint64_t fence_export_token;
    uint64_t fence_value;
    uint32_t synced_seed;
    uint32_t status;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_import_out) == 40u,
                     "rdna4n_ioaccel_res_import_out must be 40 B");

struct rdna4n_ioaccel_res_sync_in {
    uint32_t op;
    uint32_t flags;
    uint32_t iosurface_id;
    uint32_t ioaccel_resource_id;
    uint32_t cur_seed;
    uint32_t syncobj_handle;
    uint64_t fence_export_token;
    uint64_t fence_value;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_sync_in) == 40u,
                     "rdna4n_ioaccel_res_sync_in must be 40 B");

struct rdna4n_ioaccel_res_sync_out {
    uint64_t fence_export_token;
    uint64_t fence_value;
    uint32_t synced_seed;
    uint32_t flags;
    uint32_t status;
    uint32_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_sync_out) == 32u,
                     "rdna4n_ioaccel_res_sync_out must be 32 B");
#endif /* RDNA4N_CAP_IOACCEL_RES */

/* RADV Darwin bridge entry points resolved via dlsym in garnet_backend.m. */
typedef int (*rdna4_darwin_rdna4n_call_fn)(VkDevice device,
                                           uint32_t sel,
                                           const uint64_t *sin,
                                           uint32_t nsin,
                                           const void *stin,
                                           size_t stinsz,
                                           uint64_t *sout,
                                           uint32_t *nsout,
                                           void *stout,
                                           size_t *stoutsz);

typedef VkResult (*rdna4_darwin_import_vram_bo_fn)(VkDevice dev,
                                                   uint32_t bo_handle,
                                                   uint64_t bo_size,
                                                   bool writable,
                                                   VkDeviceMemory *out_mem);

typedef VkResult (*rdna4_darwin_import_vram_bo_v2_fn)(VkDevice dev,
                                                      uint32_t bo_handle,
                                                      uint64_t bo_size,
                                                      bool writable,
                                                      bool allow_dcc,
                                                      VkDeviceMemory *out_mem);

/* Startup RADV VK_IMAGE_TILING_LINEAR capability probe bits for IOAccelResource2 ioaccel_vram. */
#define GM_IOACCEL_LIN_FMT_BGRA8      (1u << 0)
#define GM_IOACCEL_LIN_FMT_RGBA8      (1u << 1)
#define GM_IOACCEL_LIN_FMT_BGR10A2    (1u << 2)
#define GM_IOACCEL_LIN_FMT_RGBA16F    (1u << 3)
#define GM_IOACCEL_LIN_FMT_R8         (1u << 4)
#define GM_IOACCEL_LIN_FMT_RG8        (1u << 5)
#define GM_IOACCEL_LIN_FMT_BGRA8_SRGB (1u << 6)
#define GM_IOACCEL_LIN_FMT_RGBA8_SRGB (1u << 7)
#define GM_IOACCEL_LIN_FMT_RGB10A2    (1u << 8)

#include "garnet_devcaps.h"
#include "garnet_gate.h"
#include "garnet_m2vrt.h"
#include "garnet_m2vrt_loader.h"
#include "garnet_m2vrt_bind.h"
#include "garnet_heapalloc.h"
#include "garnet_heap_backing.h"
#include "garnet_pool.h"
#include "garnet_impcache.h"
#include "garnet_vram_surf.h"
#include "garnet_drawcache.h"
#include "garnet_depth.h"
#include "garnet_intfmt.h"
#include "garnet_texdesc.h"
#include "garnet_nocopy.h"
#include "garnet_gpl.h"
#include "garnet_gpl_cache.h"
#include "garnet_async_pso.h"
#include "garnet_t1.h"
#include "garnet_occ.h"
#include "garnet_ledger.h"
#include "garnet_ioalias.h"
#include "garnet_cblog.h"
#include "garnet_plane.h"
#include "garnet_msl_cache.h"
#include "garnet_census.h"
#include "garnet_residency_set.h"
#include "garnet_spvrefl.h"
#include "garnet_argument_capacity.h"
#include "garnet_argument_limit_snapshot.h"
#include "garnet_null_shape.h"
#include "garnet_fencewait.h"
#include "garnet_res_complete.h"
#include "garnet_tessellation.h"
#include "garnet_dgc_pure.h"
#include "garnet_icb_abi.h"
#include "garnet_workgroup_spec.h"
#include "garnet_mps_wmma.h"
#include "core/gm_mlx_wmma.h"
#include "garnet_radv_v021_pure.h"
#include "garnet_rt_sbt.h"
#include "garnet_rt_runtime.h"
#include "garnet_dynlib_vft.h"

/* Shared logging macros (verbose logs quiet in release builds; errors always logged). */
#if RDNA4_RELEASE
#define RDNA4LOG(...) ((void)0)
#else
#define RDNA4LOG(...) rdna4_verbose_log(__VA_ARGS__)
#endif
#define RDNA4LOGR(...) RDNA4LOG(__VA_ARGS__)
#define RDNA4LOG_WARN(...) RDNA4LOG(__VA_ARGS__)
#define RDNA4LOG_ERR(...) rdna4_verbose_log(__VA_ARGS__)
#define RDNA4_ONCE(...) do { \
    static _Atomic int _rdna4_once_flag = 0; \
    if (!atomic_exchange_explicit(&_rdna4_once_flag, 1, memory_order_relaxed)) { \
        RDNA4LOG(__VA_ARGS__); \
    } \
} while (0)
/* Default-visible rate-limited failure/fallback diagnostics (first 8 hits + powers of two). */
#define RDNA4LOG_DIAG_RL(fmt, ...) do { \
    static _Atomic uint64_t _rdna4_diag_rl_cnt = 0ull; \
    uint64_t _rdna4_diag_rl_n = 0ull; \
    if (gm_diag_rate_limit_hit(&_rdna4_diag_rl_cnt, &_rdna4_diag_rl_n)) { \
        rdna4_diag_log("[#%llu] " fmt, (unsigned long long)_rdna4_diag_rl_n, ##__VA_ARGS__); \
    } \
} while (0)

#define RDNA4_OPT_NOZERO ((MTLResourceOptions)(1u << 24))
#define RDNA4_OPT_HOST_CACHED ((MTLResourceOptions)(1u << 25))
#define RDNA4_OPT_GTT_ONLY ((MTLResourceOptions)(1u << 26))
#define RDNA4_OPT_TRUSTED_IOSURFACE_LOCK ((MTLResourceOptions)(1u << 27))
#define RDNA4_OPT_INTERNAL_MASK \
    (RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED | RDNA4_OPT_GTT_ONLY | RDNA4_OPT_TRUSTED_IOSURFACE_LOCK)
#define RDNA4_PIPELINE_OPT_FAIL_ON_ARCHIVE_MISS ((NSUInteger)(1u << 2))

typedef struct {
    uint64_t bits;
} GMReflectionFlags;
#define RDNA4_ARGUMENT_NULL_IMAGES 48u
#ifndef RDNA4X_MAX_SPV
#define RDNA4X_MAX_SPV GM_XLATE_MAX_SPV
#endif

/* Unrecognized-selector diagnostic hook for Metal protocol classes. */
#define RDNA4_DNR(cls) \
    - (void)doesNotRecognizeSelector:(SEL)sel { \
        RDNA4LOG("%s: unrecognized selector -%s", #cls, sel_getName(sel)); \
        [super doesNotRecognizeSelector:sel]; \
    }

/* Shared resource ivars macro used by native Metal 3/4/RT/VFT resource subclasses. */
#define RDNA4_RES_IVARS \
    id _hpHeap; \
    NSUInteger _hpOff; \
    NSUInteger _hpSize; \
    NSUInteger _hpBindOff; \
    NSUInteger _hpPhysSize; \
    uint64_t _hpId; \
    uint64_t _hpLease; \
    uint64_t _hpBlk; \
    BOOL _hpDedicated; \
    BOOL _hpAl; \
    uint32_t _hpEncodeRefs; \
    BOOL _aliasable; \
    NSUInteger _purgeState; \
    uint64_t _resUid; \
    _Atomic uint64_t _uid; \
    gm_res_sync_t _resSync;

#define RDNA4_HEAP_RETIRE do { _hpAl = YES; _aliasable = YES; } while (0)

GARNET_INTERNAL_EXTERN BOOL rdna4_res_is_complete(gm_res_sync_t *s);
GARNET_INTERNAL_EXTERN BOOL rdna4_res_is_write_complete(gm_res_sync_t *s);
GARNET_INTERNAL_EXTERN void rdna4_res_wait_until_complete(gm_res_sync_t *s);

#define RDNA4_RESOURCE_SPI_CUSTOM(uidExpr, syncPtrExpr) \
    - (id)heap { return _hpHeap; } \
    - (NSUInteger)heapOffset { return _hpOff; } \
    - (BOOL)isAliasable { return _aliasable; } \
    - (void)makeAliasable { \
        if (!_aliasable) { \
            _aliasable = YES; \
            if ([self respondsToSelector:@selector(rdna4ResourceMakeAliasable)]) \
                ((void (*)(id, SEL))objc_msgSend)(self, @selector(rdna4ResourceMakeAliasable)); \
        } \
    } \
    - (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)st { \
        uint32_t cur = (uint32_t)_purgeState; \
        uint32_t prev = gm_heap_set_purgeable(&cur, (uint32_t)st); \
        _purgeState = (NSUInteger)cur; \
        return (NSUInteger)prev; \
    } \
    - (BOOL)isPurgeable { return _purgeState == GM_PURGEABLE_VOLATILE || _purgeState == GM_PURGEABLE_EMPTY; } \
    - (int)setOwnerWithIdentity:(uint32_t)o { (void)o; return 0; } \
    - (BOOL)doesAliasResource:(id)o { \
        if (o == self) return YES; \
        if (_hpHeap && _hpSize && [o respondsToSelector:@selector(heap)] && [o heap] == _hpHeap && \
            [o respondsToSelector:@selector(heapOffset)] && [o respondsToSelector:@selector(allocatedSize)]) { \
            NSUInteger oOff = [o heapOffset]; \
            NSUInteger oSz = [o allocatedSize]; \
            return oSz && (_hpOff < oOff + oSz) && (oOff < _hpOff + _hpSize); \
        } \
        return NO; \
    } \
    - (BOOL)doesAliasAnyResources:(const id __unsafe_unretained *)o count:(NSUInteger)n { \
        for (NSUInteger i = 0; i < n; i++) if ([self doesAliasResource:o[i]]) return YES; return NO; \
    } \
    - (BOOL)doesAliasAllResources:(const id __unsafe_unretained *)o count:(NSUInteger)n { \
        for (NSUInteger i = 0; i < n; i++) if (![self doesAliasResource:o[i]]) return NO; return n > 0; \
    } \
    - (BOOL)isComplete { return rdna4_res_is_complete((syncPtrExpr)); } \
    - (BOOL)isWriteComplete { return rdna4_res_is_write_complete((syncPtrExpr)); } \
    - (void)waitUntilComplete { rdna4_res_wait_until_complete((syncPtrExpr)); } \
    - (NSUInteger)protectionOptions { return 0; } \
    - (int)responsibleProcess { return 0; } \
    - (void)setResponsibleProcess:(int)p { (void)p; } \
    - (NSUInteger)unfilteredResourceOptions { return (NSUInteger)[self resourceOptions]; } \
    - (uint64_t)uniqueIdentifier { return (uidExpr); } \
    - (MTLResourceID)gpuResourceID API_AVAILABLE(macos(13.0)) { return (MTLResourceID){ ._impl = (uidExpr) }; }

#define RDNA4_RESOURCE_SPI_CUSTOM_UID(uidExpr) RDNA4_RESOURCE_SPI_CUSTOM((uidExpr), &_resSync)

#define RDNA4_RESOURCE_SPI RDNA4_RESOURCE_SPI_CUSTOM_UID(rdna4_resource_uid(&_uid))

/* Compact memory allocation handle bridged to gm_mem_alloc_t. */
typedef struct {
    VkDeviceMemory mem;
    VkDeviceSize   off;
    VkDeviceSize   size;
    uint32_t       mt;
    void          *map;
    BOOL           pooled;
    BOOL           devLocal;
    BOOL           hostImported;
    BOOL           readOnly;
    gm_mem_alloc_t core;
} RDNA4Mem;

/* Format record bridged to gm_fmt_info_t. */
typedef struct {
    uint32_t           mtl;
    VkFormat           vk;
    VkFormat           srgb;
    VkFormat           storageVk;
    uint8_t            bpp;
    uint8_t            blockDim;
    uint8_t            channels;
    uint32_t           flags;
    VkImageAspectFlags viewAspect;
    VkImageAspectFlags barrierAspect;
    VkImageAspectFlags copyAspect;
} RDNA4Fmt;

#define RDNA4F_A8 (1u << 0)
#define RDNA4F_BC (1u << 1)

/* Dynamic render state dirty bits (canonical definitions live in garnet_vkpool.h). */
#include "garnet_vkpool.h"

/* Global pool facade (read by native .m units). */
typedef struct {
    BOOL on;
    BOOL bmr2;
    gm_memory_pool_t core;
} RDNA4PoolFacade;

/* Global runtime facade RDNA4R (exact 90+ capability/handle fields read by untouched native .m units). */
typedef struct {
    BOOL ok;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue q;
    uint32_t qfi;
    VkQueue computeQ;
    uint32_t computeQfi;
    VkQueue transferQ;
    uint32_t transferQfi;
    VkCommandPool opool;
    VkPipelineCache pc;
    VkPhysicalDeviceLimits lim;
    VkPhysicalDeviceMemoryProperties mp;

    uint32_t vkApiVersion;
    unsigned vulkan14Paths;
    BOOL asyncComputeOn;
    BOOL asyncTransferOn;
    uint32_t sdmaRingFlags;
    BOOL bufferAddress;
    VkPhysicalDeviceVulkan12Properties descriptorLimits;
    uint32_t maxPerSetDescriptors;
    BOOL pushDescExt;
    uint32_t maxPushDesc;
    BOOL nullDescriptors;
    BOOL unifiedLayouts;
    BOOL dynamicRendering;
    BOOL dynamicRenderingLocalRead;
    BOOL shaderObject;
    BOOL extendedDynamicState3;
    BOOL descriptorBuffer;
    BOOL pipelineBinary;
    BOOL variablePointers;
    BOOL scalarBlockLayout;
    BOOL maintenance4;
    BOOL synchronization2;
    PFN_vkCmdPipelineBarrier2 cmdPipelineBarrier2;
    PFN_vkCmdPushDescriptorSetKHR cmdPushDescSet;
    BOOL vulkanMemoryModel;
    BOOL vulkanMemoryModelDeviceScope;
    BOOL shaderInt64;
    BOOL shaderFloat16;
    BOOL shaderInt16;
    BOOL shaderInt8;
    BOOL shaderIntegerDotProduct;
    BOOL storageBuffer16BitAccess;
    BOOL storageBuffer8BitAccess;
    BOOL storageImageExtFormats;
    BOOL storageImageReadWithoutFormat;
    BOOL storageImageWriteWithoutFormat;
    BOOL zeroInitWorkgroupMemory;
    BOOL pipelineRobustness;
    BOOL robustTexelBuffers;
    BOOL robustBufferAccessUAB;
    BOOL robustImageAccess2;
    BOOL atomicInt64;
    BOOL atomicFloat;
    BOOL atomicFloat2;
    BOOL barycentric;
    BOOL rayQuery;
    BOOL rtPositionFetch;
    BOOL deferredHostOps;
    BOOL shaderResourceResidency;
    BOOL shaderSplitBarrier;
    BOOL fragmentStoresAndAtomics;
    BOOL vertexStoresAndAtomics;
    BOOL descriptorIndexing;
    BOOL sparseBinding;
    BOOL sparseResidencyBuffer;
    BOOL sparseResidencyImage2D;
    BOOL sparseResidencyImage3D;
    BOOL timestampQuery;
    BOOL occOK;
    BOOL hostExt;
    BOOL drmModExt;
    BOOL vertexDivisorExt;
    BOOL vertexZeroDivisor;
    uint32_t maxVertexDivisor;
    BOOL sampleRateShading;
    BOOL uniformTexelBuffers;
    BOOL storageTexelBuffers;
    BOOL nonUniformSampledImages;
    BOOL nonUniformStorageImages;
    BOOL nonUniformBuffers;
    BOOL samplerAnisotropy;
    BOOL samplerMirrorClamp;
    uint32_t subgroupSize;
    BOOL subgroupSizeControl;
    BOOL computeFullSubgroups;
    uint32_t minSubgroupSize;
    uint32_t maxSubgroupSize;
    BOOL computeDerivativesLinear;
    BOOL computeDerivativesQuads;
    BOOL tessellation;
    uint32_t maxTessPatchSize;
    BOOL objectShader;
    BOOL meshShader;
    BOOL accelStruct;
    BOOL tracePipeline;
    BOOL multiLevelRayTracing;
    BOOL gpuArgumentTables;
    BOOL dgcOn;
    BOOL dgcComputeIesOn;
    uint32_t dgcMaxPipelines;
    uint32_t dgcMaxSequences;
    uint32_t dgcMaxStride;
    uint32_t dgcMaxTokenOffset;
    uint32_t dgcMaxTokens;
    PFN_vkGetCalibratedTimestampsKHR calibratedTimestamps;
    BOOL timestampComputeAndGraphics;
    float timestampPeriod;
    uint32_t timestampValidBits;
    unsigned fsrSearchWave;
    BOOL depthClamp;
    BOOL depthClipEnable;
    BOOL dualSrcBlend;
    BOOL fillModeNonSolid;
    BOOL indirectFirstInstance;
    uint32_t maxViewports;
    BOOL multiDrawIndirect;
    BOOL orderedColorAccess;
    BOOL fragInterlock;
    BOOL pipelineCreationFeedback;
    BOOL sampleLocationsExt;
    uint32_t sampleLocationCounts;
    BOOL a8UnormNative;
    BOOL tensorMatrixWave32;
    BOOL logicOp;
    BOOL eds2LogicOp;
    BOOL eds3LogicOpEnable;
    BOOL eds3SampleMask;
    BOOL eds3ProvokingVertexMode;
    BOOL provokingVertex;
    BOOL provokingVertexLast;
    BOOL customBorderColors;
    BOOL customBorderColorWithoutFormat;

    /* Dynamic state 3 / extended dynamic state dispatch pointers. */
    PFN_vkCmdSetCullMode cmdSetCullMode;
    PFN_vkCmdSetFrontFace cmdSetFrontFace;
    PFN_vkCmdSetPrimitiveTopology cmdSetPrimitiveTopology;
    PFN_vkCmdSetPrimitiveRestartEnable cmdSetPrimitiveRestartEnable;
    PFN_vkCmdSetPolygonModeEXT cmdSetPolygonMode;
    PFN_vkCmdSetDepthClampEnableEXT cmdSetDepthClampEnable;
    PFN_vkCmdSetDepthClipEnableEXT cmdSetDepthClipEnable;
    PFN_vkCmdSetDepthTestEnable cmdSetDepthTestEnable;
    PFN_vkCmdSetStencilOp cmdSetStencilOp;
    PFN_vkCmdSetLogicOpEXT cmdSetLogicOp;
    PFN_vkCmdSetLogicOpEnableEXT cmdSetLogicOpEnable;
    PFN_vkCmdSetSampleMaskEXT cmdSetSampleMask;
    PFN_vkCmdSetProvokingVertexModeEXT cmdSetProvokingVertexMode;

    /* Ray tracing & Device Generated Commands function pointers. */
    PFN_vkCmdTraceRaysKHR cmdTraceRays;
    PFN_vkCreateRayTracingPipelinesKHR createTracePipeline;
    PFN_vkGetRayTracingShaderGroupHandlesKHR traceGroupHandles;
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR traceProperties;
    VkPhysicalDeviceLimits traceLimits;

    PFN_vkCmdExecuteGeneratedCommandsEXT vkCmdExecuteGeneratedCommandsEXT;
    PFN_vkCmdPreprocessGeneratedCommandsEXT vkCmdPreprocessGeneratedCommandsEXT;
    PFN_vkCreateIndirectCommandsLayoutEXT vkCreateIndirectCommandsLayoutEXT;
    PFN_vkCreateIndirectExecutionSetEXT vkCreateIndirectExecutionSetEXT;
    PFN_vkDestroyIndirectCommandsLayoutEXT vkDestroyIndirectCommandsLayoutEXT;
    PFN_vkDestroyIndirectExecutionSetEXT vkDestroyIndirectExecutionSetEXT;
    PFN_vkGetGeneratedCommandsMemoryRequirementsEXT vkGetGeneratedCommandsMemoryRequirementsEXT;
    PFN_vkUpdateIndirectExecutionSetPipelineEXT vkUpdateIndirectExecutionSetPipelineEXT;

    /* Core C engines owned by runtime facade. */
    gm_vk_device_t        coreDev;
    gm_managed_mgr_t      managedMgr;
    gm_bytes_pool_t       bytesPool;
    gm_pipeline_mgr_t     pipeMgr;
    gm_sampler_mgr_t      samplerMgr;
    gm_shader_xlate_ctx_t xlateCtx;
    gm_pretranslate_pool_t pretranslate;
    gm_bindless_heap_t    bindlessHeap;
    gm_bindless_heap_t    samplerBindlessHeap;
    gm_cache_tier_plan_t  cachePlan;
    gm_grnt_probe_t       grntProbe;
    gm_seqno_page_t       seqnoPage;
    gm_timeline_sync_t    timelineSync;
    gm_vram_pressure_state_t vramPressure;
    gm_umq_session_t      umqSession;
    gm_so_mgr_t           shaderObjMgr;
    gm_desc_buf_mgr_t     descBufMgr;
    gm_pm4_shader_cache_t pm4ShaderCache;
    gm_hotpath_router_t   hotpathRouter;
    BOOL                  pm4CacheReady;
    VkBuffer              pm4CodeBuf;
    VkDeviceMemory        pm4CodeMem;
    void                 *pm4CodePtr;
    uint64_t              pm4CodeVa;
    VkBuffer              pm4IbBuf;
    VkDeviceMemory        pm4IbMem;
    void                 *pm4IbPtr;
    uint64_t              pm4IbVa;
    uint32_t              pm4IbSize;
    uint32_t              pm4CtxId;
    gm_pm4_ib_ring_t      pm4IbRing;
    rdna4_darwin_rdna4n_call_fn       radvRdna4nCall;
    rdna4_darwin_import_vram_bo_fn    radvImportVramBo;
    rdna4_darwin_import_vram_bo_v2_fn radvImportVramBoV2;
    uint32_t              ioAccelLinearFmtMask;
    char                  osVersion[64];
    char                  radvUuid8[16];
    gm2vrt_runtime_handle_t m2vrt;
} RDNA4RuntimeFacade;

/* Per-stage Vulkan descriptor binding record populated from SPIR-V reflection. */
typedef struct {
    uint32_t binding;
    VkDescriptorType type;
    uint32_t count;
    uint8_t addressTable;
    uint8_t stageResourceMetadata;
    uint8_t nullShapeAccess[RDNA4NS_MAX_SHAPES];
    uint16_t nullShapeCount;
    uint32_t nullShapeRemap[RDNA4NS_MAX_SHAPES];
} RDNA4PB;

/* Pipeline-wide GPU argument table state shared across render/compute/mesh pipelines. */
typedef struct {
    VkDescriptorSetLayout dsl[3];
    uint32_t capacity[3];
    BOOL variable[3];
    BOOL active;
    BOOL imageQueries;
    BOOL comparisonSamplers;
    BOOL samplerCoordinates;
    BOOL tokenTableSeen;
    BOOL tokenTableNormalized;
    uint64_t nullImages;
    BOOL shapeRegistry;
    BOOL abi10;
    BOOL texel[2];
    uint32_t texelComponents[2];
    BOOL dynamicTexel[2];
    BOOL texelVariable[2];
    uint32_t texelCapacity[2];
    BOOL imageTable[3];
    uint32_t tableStages[3];
    uint32_t texelStages[2];
    rdna4ns_registry nullShapes;
    rdna4_argument_descriptor_usage ordinaryUsage;
    uint32_t fragmentColorAttachments;
    BOOL descriptorBudgetReady;
} RDNA4ArgumentTables;

/* Context for bounded-slice Vulkan fence waits (garnet_fencewait.h). */
typedef struct {
    VkFence fence;
    uint64_t cbid;
    uint64_t t1;
} rdna4_fence_wait_ctx;

GARNET_INTERNAL_EXTERN int rdna4_fence_wait_slice(void *ctx, uint64_t sliceNs);
GARNET_INTERNAL_EXTERN void rdna4_fence_wait_pending(void *ctx, int slices);

GARNET_INTERNAL_EXTERN RDNA4RuntimeFacade RDNA4R;
GARNET_INTERNAL_EXTERN RDNA4PoolFacade RDNA4P;
GARNET_INTERNAL_EXTERN rdna4_argument_limit_snapshot RDNA4ALS;
GARNET_INTERNAL_EXTERN _Atomic int rdna4_argument_limit_full_open_state;
GARNET_INTERNAL_EXTERN void rdna4_argument_limit_prepare(const rdna4dc_native_memory *nativeMemory);

GARNET_INTERNAL_EXTERN _Atomic uint64_t rdna4_alloc_total;
GARNET_INTERNAL_EXTERN _Atomic uint64_t rdna4_vram_alloc_total;
GARNET_INTERNAL_EXTERN _Atomic uint64_t rdna4_heap_reserved;
GARNET_INTERNAL_EXTERN _Atomic uint64_t rdna4_pipes_new;
GARNET_INTERNAL_EXTERN _Atomic int      rdna4_submit_fault;
GARNET_INTERNAL_EXTERN garnet_res_waiter_t RDNA4ResWait;
GARNET_INTERNAL_EXTERN PFN_vkCmdSetSampleLocationsEXT rdna4_vkCmdSetSampleLocationsEXT;
GARNET_INTERNAL_EXTERN struct rdna4t1_global T1;
GARNET_INTERNAL_EXTERN BOOL rdna4_heap_reserve_capacity(uint64_t bytes, uint64_t budget);

/* Core runtime helpers (GARNET_INTERNAL_EXTERN). */
GARNET_INTERNAL_EXTERN const char *garnet_getenv(const char *name);
GARNET_INTERNAL_EXTERN BOOL rdna4_is_ws(void);
static inline VkResult rdna4_wait_timelines(uint32_t count, const VkSemaphore *sems, const uint64_t *vals) {
    return gm_tl_wait_all(&RDNA4R.coreDev, &RDNA4R.seqnoPage, rdna4_is_ws(), count, sems, vals);
}
static inline VkResult rdna4_wait_fence(VkFence fence) {
    return gm_tl_wait_fence(&RDNA4R.coreDev, &RDNA4R.seqnoPage, rdna4_is_ws(), fence);
}
GARNET_INTERNAL_EXTERN BOOL rdna4_allow(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_kext_compatible_for_port(uint32_t port);
GARNET_INTERNAL_EXTERN BOOL rdna4_headless(uint32_t port);
GARNET_INTERNAL_EXTERN rdna4dc_caps rdna4_device_caps(void);
GARNET_INTERNAL_EXTERN rdna4dc_metal3_caps rdna4_metal3_caps(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_radv_open(NSError **err);
GARNET_INTERNAL_EXTERN GM_COLD void rdna4_quarantine(id obj, VkResult fault);
/* While the device is quarantined, probe in the background whether it can take work again. */
GARNET_INTERNAL_EXTERN GM_COLD void rdna4_schedule_recovery(void);
static inline void rdna4_recover_if_quarantined(void) {
    if (gm_vk_is_quarantined(&RDNA4R.coreDev)) rdna4_schedule_recovery();
}
GARNET_INTERNAL_EXTERN uint64_t rdna4_now(void);
GARNET_INTERNAL_EXTERN uint64_t rdna4_resource_uid(_Atomic uint64_t *slot);
GARNET_INTERNAL_EXTERN uint64_t rdna4_managed_any_dirty_count(void);
GARNET_INTERNAL_EXTERN GM_COLD void rdna4_verbose_log(const char *fmt, ...);
GARNET_INTERNAL_EXTERN GM_COLD void rdna4_diag_log(const char *fmt, ...);
GARNET_INTERNAL_EXTERN int  rdna4_find_mem(uint32_t bits, VkMemoryPropertyFlags req);
GARNET_INTERNAL_EXTERN BOOL rdna4_requirements2(VkBuffer buf, VkImage img,
                                                VkMemoryRequirements *mrOut,
                                                BOOL *prefersDed, BOOL *requiresDed,
                                                BOOL isImage);
GARNET_INTERNAL_EXTERN VkDeviceAddress rdna4_vkGetBufferAddress(VkDevice dev,
                                                                const VkBufferDeviceAddressInfo *info);
GARNET_INTERNAL_EXTERN BOOL rdna4_oneshot(NSError **err, void (^block)(VkCommandBuffer cmd), BOOL *unresolved);
GARNET_INTERNAL_EXTERN void rdna4_full_barrier(VkCommandBuffer cmd);
GARNET_INTERNAL_EXTERN void rdna4_full_barrier_for_queue(VkCommandBuffer cmd, BOOL isComputeQueue);
GARNET_INTERNAL_EXTERN void rdna4_host_visibility_barrier(VkCommandBuffer cmd);
GARNET_INTERNAL_EXTERN void rdna4_qlock(void);
GARNET_INTERNAL_EXTERN void rdna4_qunlock(void);
GARNET_INTERNAL_EXTERN void rdna4_compute_qlock(void);
GARNET_INTERNAL_EXTERN void rdna4_compute_qunlock(void);
GARNET_INTERNAL_EXTERN void rdna4_attach_video_bridge(void);
GARNET_INTERNAL_EXTERN PFN_vkVoidFunction rdna4_gipa(VkInstance inst, const char *name);
GARNET_INTERNAL_EXTERN void rdna4_pc_maybe_save_after_compile(uint64_t elapsedNs, const char *reason);
GARNET_INTERNAL_EXTERN void rdna4_pc_save(const char *reason);
GARNET_INTERNAL_EXTERN void rdna4_pm4_register_timeline_sem(uint32_t khandle, VkSemaphore sem);
GARNET_INTERNAL_EXTERN void rdna4_pm4_unregister_timeline_sem(uint32_t khandle);
GARNET_INTERNAL_EXTERN uint32_t rdna4_pm4_reclaim_ib_ring_timelines(void);
GARNET_INTERNAL_EXTERN void rdna4_dp_prewarm(unsigned depth);
GARNET_INTERNAL_EXTERN void rdna4_schedule_kick(void);
GARNET_INTERNAL_EXTERN void rdna4_note_gfx_or_rt_encoded(void);
GARNET_INTERNAL_EXTERN NSString *rdna4_sha256hex(NSData *data);
GARNET_INTERNAL_EXTERN const RDNA4Fmt *rdna4_fmt(NSUInteger pf);
GARNET_INTERNAL_EXTERN const RDNA4Fmt *rdna4_fmt_ds(NSUInteger pf);
GARNET_INTERNAL_EXTERN VkFormatFeatureFlags rdna4_fmt_feats(const RDNA4Fmt *f);
GARNET_INTERNAL_EXTERN VkPrimitiveTopology rdna4_topo(NSUInteger mtlPrim);
GARNET_INTERNAL_EXTERN uint32_t rdna4_ms_mask(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_ioaccel_linear_fmt_supported(VkFormat vkFmt);

static inline int rdna4pc_over_cap(size_t bytes, size_t cap) {
    return (cap > 0u && bytes > cap) ? 1 : 0;
}

static inline int rdna4pc_vk_header_ok(const void *data, size_t len,
                                       const uint8_t uuid[16],
                                       uint32_t vendor_id, uint32_t device_id) {
    if (!data || len < 32u || !uuid) return 0;
    const uint8_t *b = (const uint8_t *)data;
    uint32_t hdr_size = 0, hdr_ver = 0, vid = 0, did = 0;
    memcpy(&hdr_size, b + 0, 4);
    memcpy(&hdr_ver,  b + 4, 4);
    memcpy(&vid,      b + 8, 4);
    memcpy(&did,      b + 12, 4);
    if (hdr_size < 32u || hdr_ver != 1u || vid != vendor_id || did != device_id) return 0;
    return memcmp(b + 16, uuid, 16) == 0 ? 1 : 0;
}

/* Depth/stencil dynamic snapshot shared across render/mesh/ICB/DGC encoders. */
typedef struct {
    uint32_t fail;
    uint32_t dfail;
    uint32_t pass;
    uint32_t cmp;
} RDNA4StencilFace;

typedef struct {
    BOOL write;
    uint32_t cmp;
    uint32_t fRead;
    uint32_t bRead;
    uint32_t fWrite;
    uint32_t bWrite;
    RDNA4StencilFace f;
    RDNA4StencilFace b;
} RDNA4DSInfo;

static inline void rdna4pc_derive_key_v3(uint32_t vendor_id, uint32_t device_id,
                                         const uint8_t *uuid, size_t uuid_len,
                                         char *out, size_t out_cap) {
    if (!out || out_cap < 65u) return;
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, &vendor_id, sizeof(vendor_id));
    gm_sha256_update(&ctx, &device_id, sizeof(device_id));
    if (uuid && uuid_len) gm_sha256_update(&ctx, uuid, uuid_len);
    uint8_t dig[32];
    gm_sha256_final(&ctx, dig);
    gm_hex_encode(dig, 32u, out);
}

#ifdef __OBJC__
/* Apple Metal framework runtime base classes (pure forward ABI declarations). */
@interface _MTLObjectWithLabel : NSObject
@property (copy) NSString *label;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface MTLIOAccelResource : _MTLResource {
@protected
    void *_res;
}
- (instancetype)initStandinWithDevice:(id)device;
- (unsigned int)resourceID;
- (void *)resourceRef;
- (uint64_t)gpuAddress;
@end

@interface MTLIOAccelTexture : MTLIOAccelResource {
@protected
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    NSUInteger _width;
    NSUInteger _height;
    MTLPixelFormat _pixelFormat;
    MTLTextureType _textureType;
    MTLTextureUsage _usage;
    BOOL _framebufferOnly;
    BOOL _isDrawable;
    BOOL _shareable;
}
- (instancetype)initWithDevice:(id)device
                    descriptor:(MTLTextureDescriptor *)descriptor
                     iosurface:(IOSurfaceRef)iosurface
                         plane:(NSUInteger)plane
                         field:(unsigned int)field
                          args:(void *)args
                      argsSize:(unsigned long long)argsSize;
- (id)newSharedTextureHandle;
- (BOOL)isDrawable;
@end

@interface _MTLHeap : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id<MTLDevice>)device;
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(id)descriptor;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retainedReferences;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLRenderPipelineState : NSObject
@end

@interface _MTLDevice : NSObject
- (id)compiler;
- (id<MTLLibrary>)newDefaultLibrary;
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle
                                        error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data
                               error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url
                              error:(NSError **)error;
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath
                               error:(NSError **)error;
@end

@interface MTLIOAccelDevice : _MTLDevice
- (instancetype)initWithAcceleratorPort:(unsigned int)port;
- (unsigned int)acceleratorPort;
- (void *)sharedRef;
- (void)lazyInitialize;
@end

@class GarnetDevice;
@class RDNA4Buffer;
@class RDNA4Texture;
@class RDNA4Heap;
@class RDNA4HeapBacking;
@class RDNA4CommandQueue;
@class RDNA4CommandBuffer;
@class RDNA4CommandSegment;
@class RDNA4RenderEncoder;
@class RDNA4ComputeEncoder;
@class RDNA4BlitEncoder;
@class RDNA4RenderPipelineState;
@class RDNA4ComputePipelineState;
@class RDNA4ResourceBindings;
@class RDNA4SamplerState;
@class RDNA4SamplerStorage;
@class RDNA4DepthStencilState;
@class RDNA4Fence;
@class RDNA4FenceCheckpoint;
@class RDNA4ResidencySet;
@class RDNA4ResidencySnapshot;
@class RDNA4LinkCtx;

GARNET_INTERNAL_EXTERN NSError *rdna4_err(NSInteger code, NSString *msg);
GARNET_INTERNAL_EXTERN void rdna4_add_protocols(Class cls, const char * const *names, size_t count, const char *tag);
GARNET_INTERNAL_EXTERN NSString *rdna4_fn_sha(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN NSString *rdna4_fn_sha_with_opts(id<MTLFunction> fn, uint32_t extraOptFlags);
GARNET_INTERNAL_EXTERN NSData *rdna4_fn_bitcode_data(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN void rdna4_pretranslate_retain_device(void);
GARNET_INTERNAL_EXTERN void rdna4_pretranslate_release_device(void);
GARNET_INTERNAL_EXTERN void rdna4_pretranslate_shutdown_all(void);
GARNET_INTERNAL_EXTERN void rdna4_pretranslate_enqueue_library(id<MTLLibrary> lib);
GARNET_INTERNAL_EXTERN BOOL rdna4_number_u64(CFTypeRef value, uint64_t *out);

/* Resource & sync cross-TU helpers. */
GARNET_INTERNAL_EXTERN void rdna4_buf_reg_add(RDNA4Buffer *b);
GARNET_INTERNAL_EXTERN void rdna4_buf_reg_remove(RDNA4Buffer *b);
GARNET_INTERNAL_EXTERN RDNA4Buffer *rdna4_mtl4_lookup_buffer(id dev, uint64_t gpuAddr, uint64_t reqBytes, VkDeviceSize *outOff);
GARNET_INTERNAL_EXTERN RDNA4Buffer *rdna4_mtl4_tensor_matrix_range(RDNA4Buffer *descriptor, NSUInteger type, uint64_t *address, uint64_t *size);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_v4_lookup_texture(uint64_t resId, id dev);
GARNET_INTERNAL_EXTERN RDNA4SamplerState *rdna4_v4_lookup_sampler(uint64_t resId, id dev);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_texture_resource_id(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN uint32_t rdna4_v4_texture_att_view_slot(RDNA4Texture *tex, VkImageView attView);
GARNET_INTERNAL_EXTERN uint32_t rdna4_v4_texture_att_view_slot_ex(RDNA4Texture *tex, VkImageView attView,
                                                                  NSUInteger level, NSUInteger slice,
                                                                  NSUInteger layerCount);
GARNET_INTERNAL_EXTERN uint32_t rdna4_v4_texture_level_base(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_texture_release(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_register_sampler_state(RDNA4SamplerState *smp, uint64_t token);
GARNET_INTERNAL_EXTERN uint64_t rdna4_v4_sampler_storage_resource_id(id st);
GARNET_INTERNAL_EXTERN void rdna4_v4_release_constexpr_sampler(uint32_t idx, VkSampler samp);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_texture(uint32_t slot, VkImageView view, VkImageLayout layout, BOOL hasStorage);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_texture_ex(uint32_t slot, VkImageView sampledView, VkImageLayout layout, VkImageView storageView, BOOL alphaInRed);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_texel(uint32_t slot, VkBufferView tv, BOOL writable);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_storage_slot(uint32_t slot, VkImageView storageView);
GARNET_INTERNAL_EXTERN uint32_t rdna4_v4_bindless_alloc_level_run(const VkImageView *views, uint32_t count, BOOL alphaInRed,
                                                                  uint64_t completedSerial, uint32_t *outRunId);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_retire_level_run(uint32_t runId, uint64_t retireSerial);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_sampler(uint32_t slot, VkSampler sampler);
GARNET_INTERNAL_EXTERN void rdna4_v4_bindless_write_sampler_triad(uint32_t slot, VkSampler plain, VkSampler cmp, VkSampler intSmp);
GARNET_INTERNAL_EXTERN uint32_t rdna4_v4_bindless_alloc_slot(gm_bindless_heap_t *heap, const char *kind);
GARNET_INTERNAL_EXTERN VkResult rdna4_fence_take(VkFence *out);
GARNET_INTERNAL_EXTERN uint64_t rdna4_mtl_fence_take(RDNA4Fence *f);
GARNET_INTERNAL_EXTERN void rdna4_fence_give(VkFence f);
GARNET_INTERNAL_EXTERN BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_is_shared(id ev);
GARNET_INTERNAL_EXTERN uint64_t rdna4_event_value(id ev);
GARNET_INTERNAL_EXTERN void rdna4_event_set_value(id ev, uint64_t val);
GARNET_INTERNAL_EXTERN gm_timeline_wait_rc_t rdna4_event_await_timeline(id ev, uint64_t target, uint64_t timeoutNs);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_failed(id ev, uint64_t val);
GARNET_INTERNAL_EXTERN void rdna4_event_fail_signals(NSArray *unsignaled);
GARNET_INTERNAL_EXTERN VkSemaphore rdna4_event_vk_timeline(id ev);
GARNET_INTERNAL_EXTERN void rdna4_tex_to(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout);
GARNET_INTERNAL_EXTERN void rdna4_tex_to_compute(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout);
GARNET_INTERNAL_EXTERN void rdna4_tex_mark_written(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN void rdna4_ioaccel_vram_sync_tex_state(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN void gm_ioaccel_vram_note_tex_written(RDNA4Texture *root);
GARNET_INTERNAL_EXTERN BOOL rdna4_tex_needs_host_upload_for_cb(RDNA4Texture *tex, uint64_t cbId);
GARNET_INTERNAL_EXTERN BOOL rdna4_tex_needs_host_upload(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN void rdna4_tex_sync_host_upload_for_cb(VkCommandBuffer cmd, RDNA4Texture *tex, BOOL isComputeQueue, uint64_t cbId);
GARNET_INTERNAL_EXTERN void rdna4_tex_sync_linear_in_pass_for_cb(RDNA4Texture *tex, uint64_t cbId);
GARNET_INTERNAL_EXTERN void rdna4_tex_sync_host_upload_for_queue(VkCommandBuffer cmd, RDNA4Texture *tex, BOOL isComputeQueue);
GARNET_INTERNAL_EXTERN void rdna4_tex_sync_host_upload(VkCommandBuffer cmd, RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN MTLAccelerationStructureSizes rdna4_rt_device_sizes(id dev, MTLAccelerationStructureDescriptor *descriptor);
GARNET_INTERNAL_EXTERN VkImageLayout rdna4_use_layout(RDNA4Texture *tex, VkImageLayout wanted);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_tex_root(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN BOOL rdna4_is_identity_map(const VkComponentMapping *cm);
GARNET_INTERNAL_EXTERN VkComponentMapping rdna4_view_map(const RDNA4Fmt *f, MTLTextureSwizzleChannels swz);
GARNET_INTERNAL_EXTERN BOOL rdna4_ios_touch(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                            BOOL inEnc, BOOL writable, void (^endPass)(void));
GARNET_INTERNAL_EXTERN BOOL rdna4_ioaccel_res_sync_seed_flags(RDNA4Texture *tex,
                                                              BOOL skipPageon,
                                                              BOOL forWrite,
                                                              VkSemaphore *outWaitSem,
                                                              uint64_t *outWaitVal,
                                                              BOOL *outDidPageon,
                                                              BOOL *outExternalWrite);
GARNET_INTERNAL_EXTERN BOOL rdna4_ioaccel_res_sync_seed_ex(RDNA4Texture *tex,
                                                            BOOL skipPageon,
                                                            VkSemaphore *outWaitSem,
                                                            uint64_t *outWaitVal,
                                                            BOOL *outDidPageon,
                                                            BOOL *outExternalWrite);
GARNET_INTERNAL_EXTERN BOOL rdna4_ioaccel_res_sync_seed(RDNA4Texture *tex,
                                                        VkSemaphore *outWaitSem,
                                                        uint64_t *outWaitVal);
GARNET_INTERNAL_EXTERN BOOL rdna4_ioaccel_res_publish_write(RDNA4Texture *tex,
                                                            uint32_t syncobjHandle,
                                                            uint64_t fenceValue);
GARNET_INTERNAL_EXTERN VkResult rdna4_create_image_view(const VkImageViewCreateInfo *ci,
                                                        VkImageUsageFlags usage,
                                                        VkImageCreateFlags flags,
                                                        const RDNA4Fmt *fmt,
                                                        VkImageView *out);
GARNET_INTERNAL_EXTERN void rdna4_destroy_sampler(VkSampler smp, const VkAllocationCallbacks *alloc);
GARNET_INTERNAL_EXTERN BOOL rdna4_region_ok(RDNA4Texture *tex, MTLRegion r, NSUInteger mip,
                                            NSUInteger slice, const char *op);
GARNET_INTERNAL_EXTERN void rdna4_argument_note_dirty_range(id buffer, NSRange range);

typedef struct {
    uint32_t kind;
    uint32_t layers;
    uint32_t layersIvar;
    uint32_t samples;
    uint32_t viewType;
} rdna4td_plan_t;

typedef struct {
    VkImageCreateInfo create;
    VkImageFormatListCreateInfo fmtList;
    VkFormat fmtListVals[2];
    const RDNA4Fmt *fmt;
    rdna4td_plan_t td;
    BOOL canRT;
    BOOL isDS;
    BOOL wantSt;
    BOOL is1D;
    BOOL arr1D;
    BOOL is3D;
    NSUInteger levels;
    NSUInteger depth;
    NSUInteger samples;
    VkImageAspectFlags aspects;
} RDNA4HeapImagePlan;
typedef RDNA4HeapImagePlan rdna4_heap_image_plan;
GARNET_INTERNAL_EXTERN BOOL rdna4_heap_image_plan_make(MTLTextureDescriptor *d, BOOL forHeap,
                                                       RDNA4HeapImagePlan *plan, NSError **err);

/* Shader translation cross-TU helpers (implemented in garnet_shaders.m). */
GARNET_INTERNAL_EXTERN BOOL rdna4x_active(void);
GARNET_INTERNAL_EXTERN rdna4x_v4_device_profile_t rdna4_v4_device_profile(void);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_profile_fingerprint(uint8_t out32[32]);
GARNET_INTERNAL_EXTERN NSString *rdna4x_v4_user_dir(void);
GARNET_INTERNAL_EXTERN NSArray<NSString *> *rdna4_spv_dirs(void);
GARNET_INTERNAL_EXTERN const rdna4x_v4_xlib *rdna4x_v4_ensure_xlib(NSError **err);
GARNET_INTERNAL_EXTERN const rdna4x_v5_xlib *rdna4x_v5_ensure_xlib(void);
GARNET_INTERNAL_EXTERN rdna4x_v5_device_profile_t rdna4x_v5_device_profile(void);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v5_profile_fingerprint(uint8_t out32[32]);
GARNET_INTERNAL_EXTERN void rdna4hs_register(id target, NSArray<NSString *> *shas, BOOL isCompute,
                                             NSString *label, BOOL (^rebuild)(id target));
GARNET_INTERNAL_EXTERN int rdna4x_run_on_worker_stack(void *(*fn)(void *), void *arg);
GARNET_INTERNAL_EXTERN BOOL rdna4x_translate_fn_with_samples_out(id<MTLFunction> fn, const char *stageKind,
                                                                  uint64_t deadlineNs, NSData **spvOut,
                                                                  NSDictionary **metaOut, NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_translate_fn_with_error(id<MTLFunction> fn, const char *role,
                                                           uint64_t deadlineNs, NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_translate_render_pair(id descriptor,
                                                            NSData **vsSpv, NSData **fsSpv,
                                                            NSData **vsMetaData, NSData **fsMetaData,
                                                            NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v5_translate_render_pair_variant(id descriptor, NSData *variantJson,
                                                                    NSData **vsSpv, NSData **fsSpv,
                                                                    NSData **vsMetaData, NSData **fsMetaData,
                                                                    NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v5_translate_tile_pipeline(id descriptor, id<MTLFunction> tileFn,
                                                              RDNA4LinkCtx *lctx, NSData *variantJson,
                                                              NSData **spvOut, NSData **metaDataOut,
                                                              NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v5_translate_mesh_pipeline(id descriptor,
                                                              id<MTLFunction> objFn, RDNA4LinkCtx *olk,
                                                              id<MTLFunction> meshFn, RDNA4LinkCtx *mlk,
                                                              id<MTLFunction> fragFn, RDNA4LinkCtx *flk,
                                                              NSData *variantJson,
                                                              NSData **objSpvOut, NSData **meshSpvOut,
                                                              NSData **fragSpvOut, NSData **metaDataOut,
                                                              NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4x_v5_translate_compute_variant(id fn, RDNA4LinkCtx *lctx,
                                                                 id descriptorOrNil, uint32_t extraOpts,
                                                                 NSData *variantJson,
                                                                 NSData **spvOut, NSData **metaDataOut,
                                                                 NSDictionary **metaOut, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4x_v5_parse_facts_from_meta(NSData *metaData, rdna4x_v5_runtime_facts_t *outFacts);
GARNET_INTERNAL_EXTERN id rdna4_tile_device_new_pipeline(id dev, id desc, NSUInteger options,
                                                         MTLRenderPipelineReflection **refl, NSError **error);
GARNET_INTERNAL_EXTERN void rdna4_tile_device_new_pipeline_async(id dev, id desc, NSUInteger options,
                                                                 void (^handler)(id, id, NSError *));
GARNET_INTERNAL_EXTERN BOOL rdna4x_v4_translate_matmul2d(id<MTLFunction> fn,
                                                         NSData **spvOut, NSData **metaDataOut,
                                                         NSDictionary **metaOut, NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4_fn_is_glir(id fn);
GARNET_INTERNAL_EXTERN MTLRenderPipelineReflection *rdna4_glir_render_reflection(id vfn, id ffn, NSError **err);
GARNET_INTERNAL_EXTERN MTLComputePipelineReflection *rdna4_glir_compute_reflection(id cfn, NSError **err);
GARNET_INTERNAL_EXTERN MTLComputePipelineReflection *rdna4_glir_compute_reflection_ex(id cfn, BOOL openCLMode, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4x_linkage_compute(id desc);
GARNET_INTERNAL_EXTERN void rdna4x_linkage_render(id desc);
GARNET_INTERNAL_EXTERN void rdna4_lk_install(uint32_t stage, RDNA4LinkCtx *ctx);
GARNET_INTERNAL_EXTERN RDNA4LinkCtx *rdna4_lk_for(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN NSError *rdna4_lk_error(id<MTLFunction> fn);
static inline void rdna4_lk_scope_cleanup(int *unused) {
    (void)unused;
    rdna4_lk_install(0u, nil);
    rdna4_lk_install(1u, nil);
    rdna4_lk_install(2u, nil);
}
#define RDNA4_LK_SCOPE __attribute__((cleanup(rdna4_lk_scope_cleanup))) int _rdna4_lk_guard = 0
GARNET_INTERNAL_EXTERN NSData *rdna4_function_reflection_data(id<MTLFunction> fn);
GARNET_INTERNAL_EXTERN void rdna4_vs_set_layout(uint64_t vsId, VkImageLayout layout);
GARNET_INTERNAL_EXTERN VkImageLayout rdna4_vs_get_layout(uint64_t vsId);
GARNET_INTERNAL_EXTERN void rdna4_vs_note_write(uint64_t vsId, BOOL isGfxAtt);
GARNET_INTERNAL_EXTERN void rdna4_vs_set_last_writer_gfx_att(uint64_t vsId, BOOL isGfxAtt);
GARNET_INTERNAL_EXTERN void rdna4_vs_sync_tex_state(RDNA4Texture *tex);
GARNET_INTERNAL_EXTERN void rdna4_vs_note_barrier(RDNA4Texture *tex, VkImageLayout layout, BOOL clearGfxAtt);
GARNET_INTERNAL_EXTERN void rdna4_vs_note_submit(void);
GARNET_INTERNAL_EXTERN void rdna4_vs_note_write_seed(uint64_t vsId, uint32_t seed);
GARNET_INTERNAL_EXTERN void rdna4_vs_update_vram_pressure(uint32_t level);
GARNET_INTERNAL_EXTERN void rdna4_ios_begin_pending_publish(uint64_t token, const uint32_t *sids, uint32_t count);
GARNET_INTERNAL_EXTERN void rdna4_ios_end_pending_publish(uint64_t token);
GARNET_INTERNAL_EXTERN void rdna4_ios_wait_pending_publish(uint32_t sid);
GARNET_INTERNAL_EXTERN BOOL rdna4_is_capture_surface_caller(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_classify_disp_surface(IOSurfaceRef surf, NSUInteger usage,
                                                        NSUInteger texW, NSUInteger texH,
                                                        NSUInteger plane);
GARNET_INTERNAL_EXTERN BOOL rdna4_linimg_acquire_hostptr_ex(IOSurfaceRef surface, uint32_t plane,
                                                            void *hostBase, size_t hostAllocBytes,
                                                            uint32_t w, uint32_t h,
                                                            uint32_t mtlFmt, uint32_t bpr,
                                                            VkImage *imgOut, VkDeviceMemory *memOut,
                                                            BOOL *initedOut);
GARNET_INTERNAL_EXTERN void rdna4_linimg_mark_inited(VkDeviceMemory mem);
GARNET_INTERNAL_EXTERN uint32_t rdna4_linimg_evict_idle(uint64_t nowNs);
GARNET_INTERNAL_EXTERN uint32_t rdna4_linimg_flush_idle(void);
GARNET_INTERNAL_EXTERN uint32_t rdna4_ioaccel_vram_evict_idle(uint64_t nowNs, uint32_t pressureLevel);
GARNET_INTERNAL_EXTERN uint32_t rdna4_ioaccel_vram_evict_all_sync(void);
GARNET_INTERNAL_EXTERN uint32_t rdna4_ios_staging_evict_all_sync(void);
GARNET_INTERNAL_EXTERN void rdna4_mem_zero_poll(void);
GARNET_INTERNAL_EXTERN id rdna4x_prop(id obj, const char *selName);
GARNET_INTERNAL_EXTERN BOOL rdna4x_bool_prop(id obj, const char *selName);
GARNET_INTERNAL_EXTERN BOOL rdna4x_array_nonempty(id obj, const char *key);
GARNET_INTERNAL_EXTERN BOOL rdna4x_file_path(char *out, size_t cap, const char *dir,
                                             const char *sha, const char *ext);
GARNET_INTERNAL_EXTERN BOOL rdna4x_file_uuid(const char *path, uint8_t uuidOut[16]);

/* Core ObjC Resource Interfaces (thin ABI shells over gm_* C11 state). */
@interface RDNA4Buffer : _MTLResource {
@public
    id _dev;
    NSString *_lbl;
    NSUInteger _len;
    NSUInteger _sm;
    NSUInteger _cm;
    NSUInteger _hz;
    MTLResourceOptions _opts;
    BOOL _noacct;
    VkBuffer _buf;
    VkBuffer _vkbuf;
    RDNA4Mem _mem;
    VkDeviceAddress _va;
    VkDeviceAddress _gpuAddress;
    void *_ptr;
    void *_origHostPtr;
    BOOL _hostReadOnly;
    BOOL _isImported;
    BOOL _hasManaged;
    BOOL _isRingChunk;
    _Atomic bool _argScanCached;
    VkDeviceSize _vkoff;
    NSUInteger _heapOff;
    uint64_t _heapAllocId;
    IOSurfaceRef _ios;
    void (^_deallocator)(void *pointer, NSUInteger length);
    gm_managed_buf_t _managed;
    RDNA4_RES_IVARS
}
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                         bytes:(const void *)bytes noCopy:(BOOL)noCopy readOnly:(BOOL)ro
                          heap:(RDNA4Heap *)heap;
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                          heap:(RDNA4Heap *)heap placementOffset:(NSUInteger)offset;
- (instancetype)initWithDevice:(id)dev bytesNoCopy:(void *)ptr length:(NSUInteger)len
                       options:(MTLResourceOptions)opts
                   deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
                         error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts
                          heap:(RDNA4Heap *)heap offset:(NSUInteger)offset error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev bytesRingChunk:(const gm_bytes_chunk_t *)chunk;
- (id)device;
- (NSUInteger)length;
- (NSUInteger)allocatedSize;
- (IOSurfaceRef)iosurface;
- (uint64_t)virtualAddress;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLResourceOptions)resourceOptions;
- (id)heap;
- (NSUInteger)heapOffset;
- (BOOL)isAliasable;
- (void)makeAliasable;
- (BOOL)rdna4ResourceAliasable;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)st;
- (int)setOwnerWithIdentity:(uint32_t)o;
- (BOOL)isComplete;
- (BOOL)isWriteComplete;
- (void)waitUntilComplete;
- (instancetype)initWithDevice:(id)dev length:(NSUInteger)len options:(MTLResourceOptions)opts error:(NSError **)err;
- (void *)contents;
- (uint64_t)gpuAddress;
- (uint64_t)rdna4InternalGpuAddress GM_OBJC_DIRECT;
- (VkBuffer)vkBuffer;
- (VkDeviceSize)rdna4VkOffset;
- (uint32_t)rdna4BackingGen GM_OBJC_DIRECT;
- (BOOL)rdna4HostReadOnly;
- (BOOL)rdna4ManagedDual GM_OBJC_DIRECT;
- (BOOL)rdna4ManagedHasDirty GM_OBJC_DIRECT;
- (void)didModifyRange:(NSRange)range;
- (void)rdna4NotePreEncodeWrite:(BOOL)isWrite optimalTex:(BOOL)isOptTex GM_OBJC_DIRECT;
- (void)rdna4NotePreEncodeComputeRead GM_OBJC_DIRECT;
- (uint32_t)rdna4WriteGen GM_OBJC_DIRECT;
- (void)rdna4BumpWriteGen GM_OBJC_DIRECT;
@end

@interface RDNA4Texture : MTLIOAccelTexture {
@public
    id _dev;
    NSString *_lbl;
    MTLTextureType _tt;
    MTLPixelFormat _pf;
    const RDNA4Fmt *_fmt;
    NSUInteger _w, _h, _d, _mips, _arr, _samples, _gmUsage, _sm;
    MTLTextureSwizzleChannels _swz;
    MTLResourceOptions _opts;
    BOOL _is1D;
    BOOL _arr1D;
    BOOL _is3D;
    uint32_t _layers;
    uint32_t _tdk;
    NSUInteger _levels;
    NSUInteger _depth;
    VkImageAspectFlags _aspects;
    VkImageCreateFlags _imageFlags;
    VkImageUsageFlags _vkUsage;
    BOOL _hasStorageUsage;
    BOOL _viewSwz;
    _Atomic uint32_t _v4HeapIdx;
    _Atomic uint32_t _v4LevelBase;
    uint32_t _v4LevelRunCount;
    NSMutableDictionary *_lvViews;
    NSMutableDictionary *_stViews;
    VkImage _img;
    VkImageView _view;
    VkImageLayout _layout;
    BOOL _writtenDirty;
    _Atomic bool _gpuDirty;
    _Atomic bool _hicHostDirty;
    RDNA4Mem _mem;
    IOSurfaceRef _ios;
    uint32_t _iosId;
    uint64_t _shadowFenceToken;
    uint64_t _shadowFenceValue;
    VkSemaphore _shadowWaitSem;
    uint64_t _shadowWaitVal;
    BOOL _shadowFenceHeld;
    _Atomic uint32_t _iosLastSeed;
    NSUInteger _iosPlane;
    NSUInteger _iosBpr;
    BOOL _iosLinear;
    BOOL _bufLinear;
    BOOL _hostReadOnly;
    BOOL _isView;
    BOOL _gmFramebufferOnly;
    BOOL _lastWriterWasGfxAttachment;
    BOOL _disp;
    BOOL _captureSurface;
    BOOL _dispImgOnly;
    NSUInteger _parentLevel;
    NSUInteger _parentSlice;
    NSUInteger _bufOff;
    NSUInteger _bufBpr;
    RDNA4Texture *_parentTex;
    RDNA4Buffer *_parentBuf;
    RDNA4Buffer *_iosStaging;
    VkBufferView _texelView;
    VkDeviceMemory _iosLinearMem;
    BOOL _iosLinearCached;
    BOOL _vsOwned;
    BOOL _allowGpuOpt;
    BOOL _memoryless;
    gm_image_layout_tracker_t _layoutTracker;
    uint32_t _swizzlePacked;
    uint64_t _vsId;
    uint64_t _vsSyncedWriteGen;
    _Atomic uint64_t _v4ResId;
    uint64_t _heapAllocId;
    BOOL _trackedHeapTex;
    BOOL _superIosMirrored;
    BOOL _ioAccelSharedVram;
    uint32_t _ioAccelResId;
    uint32_t _ioAccelBoHandle;
    uint32_t _ioAccelPitch;
    uint32_t _ioAccelSwizzleMode;
    uint64_t _ioAccelBoSize;
    uint64_t _ioAccelSyncFenceToken;
    uint64_t _ioAccelSyncFenceVal;
    _Atomic uint64_t _iosWritebackLatestGen;
    RDNA4_RES_IVARS
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap
               placementOffset:(NSUInteger)offset error:(NSError **)err;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                     iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (instancetype)initIOAccelSurfaceBufferWithDevice:(id)dev surface:(id)surface buffer:(NSUInteger)buffer;
- (instancetype)initWithBuffer:(RDNA4Buffer *)buf descriptor:(MTLTextureDescriptor *)d
                        offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr;
- (id)device;
- (MTLTextureType)textureType;
- (MTLPixelFormat)pixelFormat;
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)arrayLength;
- (NSUInteger)sampleCount;
- (MTLTextureUsage)usage;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLResourceOptions)resourceOptions;
- (NSUInteger)allocatedSize;
- (BOOL)isShareable;
- (BOOL)isFramebufferOnly;
- (MTLTextureSwizzleChannels)swizzle;
- (id<MTLResource>)rootResource;
- (BOOL)allowGPUOptimizedContents;
- (NSUInteger)bufferOffset;
- (NSUInteger)bufferBytesPerRow;
- (VkImage)vkImage;
- (VkImageView)vkView;
- (VkImageView)rdna4AttachmentViewLevel:(NSUInteger)level slice:(NSUInteger)slice layerCount:(NSUInteger)layerCount GM_OBJC_DIRECT;
- (VkImageView)rdna4StorageViewForMip:(uint32_t)lv GM_OBJC_DIRECT;
- (BOOL)rdna4IsIOS;
- (BOOL)rdna4IOSLinear;
- (BOOL)rdna4HostReadOnly;
- (BOOL)rdna4IsDS;
- (BOOL)rdna4IsUInt;
- (BOOL)rdna4IsSInt;
- (BOOL)rdna4IsTexel GM_OBJC_DIRECT;
- (BOOL)rdna4TexelWritable GM_OBJC_DIRECT;
- (RDNA4Buffer *)rdna4TexelBuffer GM_OBJC_DIRECT;
- (uint32_t)rdna4Samples;
- (void)gmPopulateDescFields:(MTLTextureDescriptor *)descriptor heap:(RDNA4Heap *)heap GM_OBJC_DIRECT;
- (uint32_t)rdna4Layers GM_OBJC_DIRECT;
- (BOOL)isCompressed;
- (BOOL)isSparse;
- (NSUInteger)bytesPerPixel;
- (VkImageAspectFlags)rdna4CopyAspect GM_OBJC_DIRECT;
- (void *)rdna4IBase;
- (NSUInteger)rdna4IOSBytesPerRow;
- (NSUInteger)rdna4MipLevel:(NSUInteger)l GM_OBJC_DIRECT;
- (NSUInteger)rdna4Slice:(NSUInteger)s GM_OBJC_DIRECT;
- (VkImageLayout)layout;
- (void)rdna4SetLastWriterWasGfxAttachment:(BOOL)v GM_OBJC_DIRECT;
- (BOOL)rdna4IsDisp;
- (BOOL)rdna4DispImgOnly;
- (VkBufferView)rdna4TexelView GM_OBJC_DIRECT;
- (IOSurfaceRef)rdna4UCSurface;
- (VkImageAspectFlags)rdna4Aspects GM_OBJC_DIRECT;
- (BOOL)rdna4LastWriterWasGfxAttachment GM_OBJC_DIRECT;
- (BOOL)rdna4BufLinear;
- (BOOL)rdna4IsWritableUsage;
- (BOOL)rdna4IsIOAccelSharedVram;
- (BOOL)rdna4LinearNeedsInit GM_OBJC_DIRECT;
- (void)rdna4LinearDidSubmit GM_OBJC_DIRECT;
@end

static inline BOOL rdna4_texture_shader_writable(RDNA4Texture *texture) {
    return (texture->_gmUsage & MTLTextureUsageShaderWrite) ||
           (texture->_gmUsage == MTLTextureUsageUnknown && texture->_hasStorageUsage);
}

@interface RDNA4Heap : _MTLHeap {
@public
    id _dev;
    NSString *_lbl;
    NSUInteger _size;
    NSUInteger _sm;
    NSUInteger _cm;
    NSUInteger _hz;
    NSUInteger _type;
    NSHashTable *_members;
    NSHashTable *_liveTextures;
    _Atomic uint32_t _liveTextureCount;
    pthread_mutex_t _allocMu;
    gm_fast_mutex_t _membersMu;
    gm_heap_alloc_t _alloc;
    gm_heap_alias_gate_t _aliasGate;
    gm_heap_placement_t _placement;
    RDNA4Mem _backing;
    RDNA4HeapBacking *_hb;
    NSUInteger _purgeState;
}
GARNET_INTERNAL_EXTERN void rdna4_heap_defer_span_free(RDNA4Heap *heap, uint64_t allocId, uint64_t retireSerial);
- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc;
- (id)device;
- (NSUInteger)size;
- (NSUInteger)allocatedSize;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (MTLStorageMode)storageMode;
- (MTLResourceOptions)resourceOptions;
- (NSUInteger)unfilteredResourceOptions;
- (uint64_t)gpuAddress;
- (MTLHeapType)type;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options atOffset:(NSUInteger)offset;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc atOffset:(NSUInteger)offset;
- (void)rdna4TrackResource:(id)resource GM_OBJC_DIRECT;
- (void)rdna4UntrackTexture GM_OBJC_DIRECT;
- (BOOL)rdna4HasLiveTextures GM_OBJC_DIRECT;
- (NSArray *)rdna4LiveTextures GM_OBJC_DIRECT;
- (void)rdna4EvictRetiredBlocksLocked GM_OBJC_DIRECT;
- (NSArray *)rdna4LiveResources;
- (BOOL)rdna4Block:(uint64_t)block offset:(NSUInteger)off size:(NSUInteger)sz aliases:(id)other;
- (void)rdna4CloseBackingHandle:(uint64_t)block GM_OBJC_DIRECT;
- (void)rdna4AbandonBacking:(uint64_t)lease GM_OBJC_DIRECT;
- (void)rdna4Free:(uint64_t)allocId GM_OBJC_DIRECT;
- (void)rdna4UseHeapAcquire GM_OBJC_DIRECT;
- (void)rdna4UseHeapRelease GM_OBJC_DIRECT;
- (void)rdna4ReleaseAliasSpan:(uint64_t)allocId immediateIfIdle:(BOOL)immediate GM_OBJC_DIRECT;
- (BOOL)rdna4ReserveRequirements:(VkMemoryRequirements)mr offset:(NSUInteger *)offOut id:(uint64_t *)idOut GM_OBJC_DIRECT;
- (BOOL)rdna4AcquireBackingForBuffer:(VkBuffer)buf image:(VkImage)img requirements:(VkMemoryRequirements)mr
                           dedicated:(BOOL)dedicated hostImport:(BOOL)hostImport
                                 mem:(VkDeviceMemory *)memOut offset:(uint64_t *)offOut
                                 map:(uint8_t **)mapOut block:(uint64_t *)blockOut
                               lease:(uint64_t *)leaseOut rangeSize:(uint64_t *)rangeOut error:(NSError **)err GM_OBJC_DIRECT;
- (BOOL)rdna4AcquirePlacementBackingForBuffer:(VkBuffer)buf image:(VkImage)img requirements:(VkMemoryRequirements)mr
                                       offset:(NSUInteger)offset hostImport:(BOOL)hostImport
                            requiresDedicated:(BOOL)requiresDedicated
                                          mem:(VkDeviceMemory *)memOut offset:(uint64_t *)offOut
                                          map:(uint8_t **)mapOut block:(uint64_t *)blockOut
                                        lease:(uint64_t *)leaseOut rangeSize:(uint64_t *)rangeOut error:(NSError **)err GM_OBJC_DIRECT;
- (BOOL)rdna4BindSucceeded:(uint64_t)block lease:(uint64_t)lease owner:(id)owner GM_OBJC_DIRECT;
- (void)rdna4DetachBacking:(id)backing block:(uint64_t)block lease:(uint64_t)lease GM_OBJC_DIRECT;
- (BOOL)rdna4EnsureBackingReady GM_OBJC_DIRECT;
- (uint64_t)rdna4TrackPlacementOffset:(uint64_t)offset extent:(uint64_t)extent reqSize:(uint64_t)reqSize GM_OBJC_DIRECT;
@end

@interface RDNA4HeapBacking : NSObject {
@public
    BOOL _handleOpen;
    BOOL _detached;
    RDNA4Mem _mem;
    VkBuffer _buf;
    VkImage _img;
    VkImageView _view;
}
- (instancetype)initWithBuffer:(VkBuffer)buf image:(VkImage)img view:(VkImageView)view;
- (void)destroyHandles;
@end

@interface RDNA4SamplerState : NSObject {
@public
    id _dev;
    NSString *_lbl;
    VkSampler _smp;
    VkSampler _smpCmp;
    VkSampler _smpInt;
    gm_sampler_key_t _key;
    uint64_t _v4ResId;
    BOOL _supportArgumentBuffers;
    RDNA4SamplerStorage *_storage;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLSamplerDescriptor *)d;
- (void)setLabel:(NSString *)l;
- (BOOL)supportArgumentBuffers;
- (VkSampler)vkSampler;
- (uint64_t)rdna4ResourceId GM_OBJC_DIRECT;
- (id)rdna4ArgumentIdentity;
- (BOOL)rdna4PixelCoordinates GM_OBJC_DIRECT;
- (VkSampler)rdna4SamplerComparison:(BOOL)cmp normalizedCoordinates:(BOOL)norm error:(NSError **)err GM_OBJC_DIRECT;
- (VkSampler)rdna4SamplerComparison:(BOOL)cmp error:(NSError **)err GM_OBJC_DIRECT;
- (RDNA4SamplerState *)rdna4Binding:(NSError **)err GM_OBJC_DIRECT;
- (RDNA4SamplerState *)rdna4BindingWithLODMinClamp:(float)a lodMaxClamp:(float)b error:(NSError **)err GM_OBJC_DIRECT;
- (RDNA4SamplerState *)rdna4BindingWithLODMinClamp:(float)a lodMaxClamp:(float)b lodBias:(float)bias error:(NSError **)err GM_OBJC_DIRECT;
@end

typedef RDNA4SamplerState RDNA4SamplerBinding;

@interface RDNA4DepthStencilState : NSObject {
@public
    id _dev;
    NSString *_lbl;
    gm_depth_stencil_state_t _state;
    RDNA4DSInfo _info;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLDepthStencilDescriptor *)d;
- (void)setLabel:(NSString *)l;
- (const gm_depth_stencil_state_t *)rdna4State GM_OBJC_DIRECT;
- (const RDNA4DSInfo *)rdna4Info GM_OBJC_DIRECT;
@end

@interface RDNA4Fence : NSObject {
@public
    id _dev;
    NSString *_lbl;
    _Atomic uint64_t _serial;
    pthread_mutex_t _mu;
    RDNA4FenceCheckpoint *_latestCheckpoint;
}
- (instancetype)initWithDevice:(id)dev;
- (RDNA4FenceCheckpoint *)rdna4UpdateCheckpointForCB:(uint64_t)cbId GM_OBJC_DIRECT;
- (RDNA4FenceCheckpoint *)rdna4WaitCheckpoint GM_OBJC_DIRECT;
@end

@interface RDNA4FenceCheckpoint : NSObject {
@public
    uint64_t _serial;
    uint64_t _producerCBId;
    BOOL _ready;
    BOOL _failed;
    _Atomic int state;
    _Atomic int fault;
    pthread_mutex_t _waitMu;
    pthread_cond_t _waitCond;
    VkSemaphore _gpuSem;
    uint64_t _gpuVal;
    id _gpuQueueOwner;
    BOOL _gpuSubmitted;
}
- (void)rdna4PublishGpuSignalSem:(VkSemaphore)sem val:(uint64_t)val queue:(id)queue GM_OBJC_DIRECT;
- (void)rdna4CompleteWithOk:(BOOL)ok fault:(int)faultCode GM_OBJC_DIRECT;
- (BOOL)rdna4IsSubmittedOrComplete GM_OBJC_DIRECT;
- (int)rdna4AwaitSubmittedOrCompleteSem:(VkSemaphore *)semOut val:(uint64_t *)valOut timeoutNs:(uint64_t)timeoutNs GM_OBJC_DIRECT;
@end

enum {
    RDNA4FenceCheckpointPending = 0,
    RDNA4FenceCheckpointReady = 1,
    RDNA4FenceCheckpointSignaled = 1,
    RDNA4FenceCheckpointFailed = 2,
};

@interface RDNA4ResidencySnapshot : NSObject {
@public
    gm_residency_snapshot_t _core;
    NSArray *_retainedAllocs;
    NSArray *_nonAsyncTextures;
    NSArray *_heaps;
}
- (BOOL)rdna4NeedsPerDispatchScan GM_OBJC_DIRECT;
- (uint64_t)rdna4Generation;
@end

@interface RDNA4ResidencySet : NSObject {
@public
    id _dev;
    NSString *_lbl;
    pthread_mutex_t _mu;
    rdna4rs_set_t _set;
    NSMutableDictionary<NSNumber *, id> *_stagedObjs;
    NSMutableDictionary<NSNumber *, id> *_committedObjs;
    RDNA4ResidencySnapshot *_snapshot;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)err;
- (RDNA4ResidencySnapshot *)rdna4Snapshot;
- (RDNA4ResidencySnapshot *)rdna4CommittedSnapshot GM_OBJC_DIRECT;
@end

@interface GarnetDevice : MTLIOAccelDevice {
@public
    NSString *_name;
    uint32_t _gmAccelPort;
    _Atomic bool _superLazyInited;
    _Atomic bool _lazyDone;
    pthread_mutex_t _lazyMu;
    BOOL _lazyMuInited;
    BOOL _superLazyRunning;
    uint64_t _regId;
    rdna4dc_caps _caps;
    rdna4dc_native_memory _nativeMemory;
    BOOL _nativeMemoryValid;
    BOOL _ws;
    BOOL _gpuReady;
    garnet_msl_cache_t _mslCache;
    BOOL _mslCacheInited;
    BOOL _pretranslateRetained;
    pthread_mutex_t _mslMu;
    BOOL _mslMuInited;
    char _mslDeviceTag[96];
    char _mslCacheDir[GM_XLATE_PATH_MAX];
}
+ (instancetype)sharedGarnetDevice;
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (rdna4dc_caps)rdna4MemoryCaps;
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor;
- (NSUInteger)iosurfaceTextureAlignmentBytes;
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes;
- (NSUInteger)minLinearTexturePitchAlignmentForDescriptor:(MTLTextureDescriptor *)desc mustMatchExactly:(NSUInteger *)mustMatchExactly;
- (BOOL)supportsSharedStorageHeapResources;
- (id<MTLTexture>)newTextureWithSurface:(id)surface buffer:(NSUInteger)buffer;
@end
#define RDNA4_COMPUTE_ICB_ENABLED 1
@protocol RDNA4ComputeICBInternal;

#endif /* __OBJC__ */

#endif /* GARNET_METAL_INTERNAL_H */
