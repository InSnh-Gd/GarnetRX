#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "garnet_video_device.h"

#define GARNET_VT_ALLOWED_CACHE_TTL_NS 2000000000ull

struct garnet_vt_allowed_cache {
    _Atomic uint64_t packed; /* bit 0: valid, bit 1: allowed, bits 63..2: checkedNs & ~3ull */
    pthread_mutex_t lock;
};

#define GARNET_VT_ALLOWED_CACHE_INIT { .packed = 0, .lock = PTHREAD_MUTEX_INITIALIZER }

typedef bool (*garnet_vt_allowed_eval_fn)(bool forceRefresh, void *ctx);

struct garnet_vt_device {
    struct garnet_video_device handles;
    PFN_vkDestroyInstance destroyInstance;
    PFN_vkDestroyDevice destroyDevice;
    PFN_vkQueueSubmit rawSubmit;
    PFN_vkQueueWaitIdle rawWaitIdle;
    VkQueueFlagBits direction;
    pthread_mutex_t decodeQueueLock;
    pthread_mutex_t encodeQueueLock;
    pthread_mutex_t transferQueueLock;
    bool queueLocksInitialized;
    uint32_t registrySlot;
    void *library;
};

struct garnet_vt_shared_device;

__attribute__((visibility("default")))
void garnet_vt_attach_metal_v2(garnet_metal_video_device_fn share);
#ifdef __APPLE__
/* Registers the codecs for a Metal backend without a Vulkan device; each session opens its own. */
__attribute__((visibility("default")))
void garnet_vt_attach_standalone_v1(void);
#endif
#define GARNET_VT_STANDALONE_RADV_PATH "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib"

bool garnet_vt_radv_path(const char *bridge, char *path, size_t capacity);
size_t garnet_vt_radv_candidates(const char *bridge, char *primary, size_t primaryCap,
                                 char *fallback, size_t fallbackCap);
VkResult garnet_vt_acquire_device(struct garnet_vt_device *device, garnet_metal_video_device_fn share,
                                  PFN_vkGetInstanceProcAddr proc, VkQueueFlagBits direction, bool needTransfer);
void garnet_vt_close_device(struct garnet_vt_device *device);
void garnet_vt_release_device(struct garnet_vt_device *device);

VkResult garnet_vt_acquire_shared_device(VkQueueFlagBits direction, bool needTransfer,
                                         garnet_metal_video_device_fn share,
                                         PFN_vkGetInstanceProcAddr proc,
                                         struct garnet_vt_shared_device **outShared);
void garnet_vt_retain_shared_device(struct garnet_vt_shared_device *shared);
struct garnet_vt_shared_device *garnet_vt_retain_shared_for_device(struct garnet_vt_device *device);
void garnet_vt_release_shared_device(struct garnet_vt_shared_device *shared);
struct garnet_vt_device *garnet_vt_shared_device_get(struct garnet_vt_shared_device *shared);
uint32_t garnet_vt_shared_device_refcount(const struct garnet_vt_shared_device *shared);

VkResult garnet_vt_queue_submit(struct garnet_vt_device *device, VkQueue queue,
                                uint32_t submitCount, const VkSubmitInfo *submits, VkFence fence);
VkResult garnet_vt_queue_wait_idle(struct garnet_vt_device *device, VkQueue queue);
bool garnet_vt_allowed_cache_eval(struct garnet_vt_allowed_cache *cache,
                                  uint64_t nowNs, uint64_t ttlNs, bool forceRefresh,
                                  garnet_vt_allowed_eval_fn evalFn, void *ctx);
#ifdef __APPLE__
bool garnet_vt_video_allowed(void);
bool garnet_vt_video_allowed_refresh(void);
bool garnet_vt_videotoolbox_loaded(void);
int32_t garnet_vt_register_decoders_v1(void);
int32_t garnet_vt_register_encoders_v1(void);
#endif
