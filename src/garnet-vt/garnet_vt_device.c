#include "garnet_vt_device.h"
#include "garnet_vt_gate.h"
#include "garnet_video_plan.h"

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <time.h>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static _Atomic(garnet_metal_video_device_fn) metal_device;

#define GARNET_VT_MAX_ACTIVE_DEVICES 64u
#define GARNET_VT_MAX_SHARED_DEVICES 16u

static pthread_mutex_t active_devices_lock = PTHREAD_MUTEX_INITIALIZER;
static struct garnet_vt_device *active_devices[GARNET_VT_MAX_ACTIVE_DEVICES];

struct garnet_vt_shared_device {
    struct garnet_vt_device device;
    VkQueueFlagBits direction;
    bool needTransfer;
    garnet_metal_video_device_fn share;
    PFN_vkGetInstanceProcAddr proc;
    uint32_t refCount;
};

static pthread_mutex_t shared_devices_lock = PTHREAD_MUTEX_INITIALIZER;
static struct garnet_vt_shared_device *shared_devices[GARNET_VT_MAX_SHARED_DEVICES];

static pthread_mutex_t *select_queue_lock(struct garnet_vt_device *device, VkQueue queue) {
    if (!device || !device->queueLocksInitialized || !queue) return NULL;
    if (queue == device->handles.videoQueue) {
        return device->direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR
            ? &device->encodeQueueLock : &device->decodeQueueLock;
    }
    if (queue == device->handles.graphicsQueue) return &device->transferQueueLock;
    return NULL;
}

VkResult garnet_vt_queue_submit(struct garnet_vt_device *device, VkQueue queue,
                                uint32_t submitCount, const VkSubmitInfo *submits, VkFence fence) {
    if (!device || !device->rawSubmit) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_t *lock = select_queue_lock(device, queue);
    if (!lock) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_lock(lock);
    const VkResult result = device->rawSubmit(queue, submitCount, submits, fence);
    pthread_mutex_unlock(lock);
    return result;
}

VkResult garnet_vt_queue_wait_idle(struct garnet_vt_device *device, VkQueue queue) {
    if (!device || !queue) return VK_ERROR_INITIALIZATION_FAILED;
    pthread_mutex_t *lock = select_queue_lock(device, queue);
    if (!lock) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkQueueWaitIdle waitIdle = device->rawWaitIdle;
    if (!waitIdle && device->handles.getDeviceProcAddr && device->handles.device)
        waitIdle = (PFN_vkQueueWaitIdle)device->handles.getDeviceProcAddr(device->handles.device, "vkQueueWaitIdle");
    if (!waitIdle) return VK_ERROR_FEATURE_NOT_PRESENT;
    pthread_mutex_lock(lock);
    const VkResult result = waitIdle(queue);
    pthread_mutex_unlock(lock);
    return result;
}

static VKAPI_ATTR VkResult VKAPI_CALL locked_submit_trampoline(VkQueue queue, uint32_t submitCount,
                                                               const VkSubmitInfo *submits, VkFence fence) {
    struct garnet_vt_device *owner = NULL;
    pthread_mutex_lock(&active_devices_lock);
    for (uint32_t i = 0; i < GARNET_VT_MAX_ACTIVE_DEVICES; ++i) {
        struct garnet_vt_device *cand = active_devices[i];
        if (cand && (cand->handles.videoQueue == queue || cand->handles.graphicsQueue == queue)) {
            owner = cand;
            break;
        }
    }
    pthread_mutex_unlock(&active_devices_lock);
    return owner ? garnet_vt_queue_submit(owner, queue, submitCount, submits, fence)
                 : VK_ERROR_INITIALIZATION_FAILED;
}

static VkResult init_queue_locks(struct garnet_vt_device *device, VkQueueFlagBits direction,
                                 PFN_vkQueueSubmit rawSubmit, PFN_vkQueueWaitIdle rawWaitIdle) {
    if (!device || !rawSubmit) return VK_ERROR_INITIALIZATION_FAILED;
    if (pthread_mutex_init(&device->decodeQueueLock, NULL) != 0) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (pthread_mutex_init(&device->encodeQueueLock, NULL) != 0) {
        pthread_mutex_destroy(&device->decodeQueueLock);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    if (pthread_mutex_init(&device->transferQueueLock, NULL) != 0) {
        pthread_mutex_destroy(&device->encodeQueueLock);
        pthread_mutex_destroy(&device->decodeQueueLock);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    device->queueLocksInitialized = true;
    device->direction = direction;
    device->rawSubmit = rawSubmit;
    device->rawWaitIdle = rawWaitIdle;

    uint32_t assigned = 0;
    pthread_mutex_lock(&active_devices_lock);
    for (uint32_t i = 0; i < GARNET_VT_MAX_ACTIVE_DEVICES; ++i) {
        if (!active_devices[i]) {
            active_devices[i] = device;
            assigned = i + 1u;
            break;
        }
    }
    pthread_mutex_unlock(&active_devices_lock);
    if (!assigned) {
        pthread_mutex_destroy(&device->transferQueueLock);
        pthread_mutex_destroy(&device->encodeQueueLock);
        pthread_mutex_destroy(&device->decodeQueueLock);
        device->queueLocksInitialized = false;
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    device->registrySlot = assigned;
    device->handles.submit = &locked_submit_trampoline;
    return VK_SUCCESS;
}

void garnet_vt_attach_metal_v2(garnet_metal_video_device_fn share) {
    atomic_store_explicit(&metal_device, share, memory_order_release);
#ifdef __APPLE__
    if (share) {
        garnet_vt_register_decoders_v1();
        garnet_vt_register_encoders_v1();
    }
#endif
}

#ifdef __APPLE__
void garnet_vt_attach_standalone_v1(void) {
    garnet_vt_register_decoders_v1();
    garnet_vt_register_encoders_v1();
}
#endif

void garnet_vt_close_device(struct garnet_vt_device *device) {
    if (!device) return;
    if (device->registrySlot && device->registrySlot <= GARNET_VT_MAX_ACTIVE_DEVICES) {
        pthread_mutex_lock(&active_devices_lock);
        if (active_devices[device->registrySlot - 1u] == device)
            active_devices[device->registrySlot - 1u] = NULL;
        pthread_mutex_unlock(&active_devices_lock);
        device->registrySlot = 0;
    }
    if (device->destroyDevice && device->handles.device) device->destroyDevice(device->handles.device, NULL);
    if (device->destroyInstance && device->handles.instance) device->destroyInstance(device->handles.instance, NULL);
    if (device->queueLocksInitialized) {
        pthread_mutex_destroy(&device->transferQueueLock);
        pthread_mutex_destroy(&device->encodeQueueLock);
        pthread_mutex_destroy(&device->decodeQueueLock);
    }
    /* Keep RADV mapped for process lifetime so Mesa's atexit handlers never jump into unmapped text. */
    *device = (struct garnet_vt_device){0};
}

void garnet_vt_release_device(struct garnet_vt_device *device) {
    garnet_vt_close_device(device);
}

VkResult garnet_vt_acquire_shared_device(VkQueueFlagBits direction, bool needTransfer,
                                         garnet_metal_video_device_fn share,
                                         PFN_vkGetInstanceProcAddr proc,
                                         struct garnet_vt_shared_device **outShared) {
    if (!outShared) return VK_ERROR_INITIALIZATION_FAILED;
    *outShared = NULL;
    if (direction != VK_QUEUE_VIDEO_DECODE_BIT_KHR && direction != VK_QUEUE_VIDEO_ENCODE_BIT_KHR)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    pthread_mutex_lock(&shared_devices_lock);
    for (uint32_t i = 0; i < GARNET_VT_MAX_SHARED_DEVICES; ++i) {
        struct garnet_vt_shared_device *cur = shared_devices[i];
        if (cur && cur->direction == direction && cur->share == share && cur->proc == proc &&
            (!needTransfer || cur->needTransfer)) {
            ++cur->refCount;
            *outShared = cur;
            pthread_mutex_unlock(&shared_devices_lock);
            return VK_SUCCESS;
        }
    }
    pthread_mutex_unlock(&shared_devices_lock);

    struct garnet_vt_shared_device *created = calloc(1, sizeof(*created));
    if (!created) return VK_ERROR_OUT_OF_HOST_MEMORY;
    const VkResult res = garnet_vt_acquire_device(&created->device, share, proc, direction, needTransfer);
    if (res != VK_SUCCESS) {
        free(created);
        return res;
    }
    created->direction = direction;
    created->needTransfer = needTransfer;
    created->share = share;
    created->proc = proc;
    created->refCount = 1;

    pthread_mutex_lock(&shared_devices_lock);
    for (uint32_t i = 0; i < GARNET_VT_MAX_SHARED_DEVICES; ++i) {
        struct garnet_vt_shared_device *cur = shared_devices[i];
        if (cur && cur->direction == direction && cur->share == share && cur->proc == proc &&
            (!needTransfer || cur->needTransfer)) {
            ++cur->refCount;
            *outShared = cur;
            pthread_mutex_unlock(&shared_devices_lock);
            garnet_vt_close_device(&created->device);
            free(created);
            return VK_SUCCESS;
        }
    }
    bool placed = false;
    for (uint32_t i = 0; i < GARNET_VT_MAX_SHARED_DEVICES; ++i) {
        if (!shared_devices[i]) {
            shared_devices[i] = created;
            placed = true;
            break;
        }
    }
    pthread_mutex_unlock(&shared_devices_lock);
    if (!placed) {
        garnet_vt_close_device(&created->device);
        free(created);
        return VK_ERROR_TOO_MANY_OBJECTS;
    }
    *outShared = created;
    return VK_SUCCESS;
}

void garnet_vt_retain_shared_device(struct garnet_vt_shared_device *shared) {
    if (!shared) return;
    pthread_mutex_lock(&shared_devices_lock);
    ++shared->refCount;
    pthread_mutex_unlock(&shared_devices_lock);
}

struct garnet_vt_shared_device *garnet_vt_retain_shared_for_device(struct garnet_vt_device *device) {
    if (!device) return NULL;
    struct garnet_vt_shared_device *found = NULL;
    pthread_mutex_lock(&shared_devices_lock);
    for (uint32_t i = 0; i < GARNET_VT_MAX_SHARED_DEVICES; ++i) {
        struct garnet_vt_shared_device *cur = shared_devices[i];
        if (cur && &cur->device == device) {
            ++cur->refCount;
            found = cur;
            break;
        }
    }
    pthread_mutex_unlock(&shared_devices_lock);
    return found;
}

void garnet_vt_release_shared_device(struct garnet_vt_shared_device *shared) {
    if (!shared) return;
    bool destroy = false;
    pthread_mutex_lock(&shared_devices_lock);
    if (shared->refCount > 0) --shared->refCount;
    if (shared->refCount == 0) {
        for (uint32_t i = 0; i < GARNET_VT_MAX_SHARED_DEVICES; ++i) {
            if (shared_devices[i] == shared) {
                shared_devices[i] = NULL;
                break;
            }
        }
        destroy = true;
    }
    pthread_mutex_unlock(&shared_devices_lock);
    if (destroy) {
        garnet_vt_close_device(&shared->device);
        free(shared);
    }
}

struct garnet_vt_device *garnet_vt_shared_device_get(struct garnet_vt_shared_device *shared) {
    return shared ? &shared->device : NULL;
}

uint32_t garnet_vt_shared_device_refcount(const struct garnet_vt_shared_device *shared) {
    if (!shared) return 0;
    pthread_mutex_lock(&shared_devices_lock);
    const uint32_t count = shared->refCount;
    pthread_mutex_unlock(&shared_devices_lock);
    return count;
}

bool garnet_vt_radv_path(const char *bridge, char *path, size_t capacity) {
    static const char bridgeSuffix[] = "/Contents/MacOS/libgarnetvt.dylib";
    static const char radvSuffix[] = "/Contents/Resources/libvulkan_radeon.dylib";
    static const char vaDriverSuffix[] = "/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver";
    static const char metalRadvSuffix[] = "/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib";
    if (!bridge || !path || !capacity || bridge[0] != '/') return false;
    const size_t bytes = strlen(bridge);
    const size_t vaSuffixBytes = sizeof(vaDriverSuffix) - 1;
    if (bytes > vaSuffixBytes && !strcmp(bridge + bytes - vaSuffixBytes, vaDriverSuffix)) {
        const size_t prefix = bytes - vaSuffixBytes;
        if (prefix >= capacity || sizeof(metalRadvSuffix) > capacity - prefix) return false;
        memcpy(path, bridge, prefix);
        memcpy(path + prefix, metalRadvSuffix, sizeof(metalRadvSuffix));
        return true;
    }
    const size_t suffixBytes = sizeof(bridgeSuffix) - 1;
    if (bytes <= suffixBytes) return false;
    const size_t prefix = bytes - suffixBytes;
    if (strcmp(bridge + prefix, bridgeSuffix) || prefix >= capacity || sizeof(radvSuffix) > capacity - prefix) return false;
    memcpy(path, bridge, prefix);
    memcpy(path + prefix, radvSuffix, sizeof(radvSuffix));
    return true;
}

size_t garnet_vt_radv_candidates(const char *bridge, char *primary, size_t primaryCap,
                                 char *fallback, size_t fallbackCap) {
    char legacy[PATH_MAX];
    if (!garnet_vt_radv_path(bridge, legacy, sizeof(legacy))) return 0u;
    static const char standalone[] = GARNET_VT_STANDALONE_RADV_PATH;
    if (!primary || primaryCap < sizeof(standalone)) return 0u;
    memcpy(primary, standalone, sizeof(standalone));
    size_t count = 1u;
    if (fallback && fallbackCap > 0u) {
        const size_t legacyLen = strlen(legacy) + 1u;
        if (legacyLen <= fallbackCap && strcmp(legacy, standalone) != 0) {
            memcpy(fallback, legacy, legacyLen);
            count = 2u;
        }
    }
    return count;
}

static bool allowed_cache_hit(uint64_t packed, uint64_t nowNs, uint64_t ttlNs, bool *allowedOut) {
    if ((packed & 1ull) == 0ull || ttlNs == 0ull) return false;
    const uint64_t qNow = nowNs & ~3ull;
    const uint64_t cachedNs = packed & ~3ull;
    if (qNow < cachedNs || (qNow - cachedNs) >= ttlNs) return false;
    *allowedOut = (packed & 2ull) != 0ull;
    return true;
}

/* Lock-free monotonic TTL cache for garnet_vt_video_allowed() so per-frame
 * decode checks do not invoke stat()/open()/lstat() on every frame while still
 * observing kill-file or denylist updates within ttlNs. */
bool garnet_vt_allowed_cache_eval(struct garnet_vt_allowed_cache *cache,
                                  uint64_t nowNs, uint64_t ttlNs, bool forceRefresh,
                                  garnet_vt_allowed_eval_fn evalFn, void *ctx) {
    if (!evalFn) return false;
    if (!cache) return evalFn(forceRefresh, ctx);

    if (!forceRefresh) {
        bool cached = false;
        const uint64_t packed = atomic_load_explicit(&cache->packed, memory_order_acquire);
        if (allowed_cache_hit(packed, nowNs, ttlNs, &cached)) return cached;
    }

    pthread_mutex_lock(&cache->lock);
    if (!forceRefresh) {
        bool cached = false;
        const uint64_t packed = atomic_load_explicit(&cache->packed, memory_order_acquire);
        if (allowed_cache_hit(packed, nowNs, ttlNs, &cached)) {
            pthread_mutex_unlock(&cache->lock);
            return cached;
        }
    }
    const bool allowed = evalFn(forceRefresh, ctx);
    const uint64_t nextPacked = (nowNs & ~3ull) | (allowed ? 2ull : 0ull) | 1ull;
    atomic_store_explicit(&cache->packed, nextPacked, memory_order_release);
    pthread_mutex_unlock(&cache->lock);
    return allowed;
}

#ifdef __APPLE__
extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
#ifndef SANDBOX_FILTER_PATH
#define SANDBOX_FILTER_PATH     1
#endif
#ifndef SANDBOX_CHECK_NO_REPORT
#define SANDBOX_CHECK_NO_REPORT 0x40000000
#endif

static int garnet_vt_darwin_sandbox_check(void *ctx, const char *op, const char *path) {
    (void)ctx;
    if (!op || !path || !path[0]) return 0;
    return sandbox_check(getpid(), op, SANDBOX_FILTER_PATH | SANDBOX_CHECK_NO_REPORT, path);
}

static int garnet_vt_darwin_stat_cb(const char *path, void *ctx) {
    struct stat *st = (struct stat *)ctx;
    return stat(path, st);
}

static pthread_mutex_t denylist_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    struct stat file;
    char identifier[512];
    char process[PATH_MAX];
    bool allowed;
} denylist_snapshot;

static bool same_denylist(const struct stat *left, const struct stat *right) {
    return left->st_dev == right->st_dev && left->st_ino == right->st_ino &&
           left->st_size == right->st_size && left->st_uid == right->st_uid && left->st_mode == right->st_mode &&
           left->st_ctimespec.tv_sec == right->st_ctimespec.tv_sec && left->st_ctimespec.tv_nsec == right->st_ctimespec.tv_nsec &&
           left->st_mtimespec.tv_sec == right->st_mtimespec.tv_sec && left->st_mtimespec.tv_nsec == right->st_mtimespec.tv_nsec;
}

static void check_denylist(gm_proc_class_t cls, const char *identifier, const char *process,
                           gm_deny_kind_t *denyHitOut, int *denyErrOut) {
    *denyHitOut = GM_DENY_NONE;
    *denyErrOut = 0;
    if (garnet_vt_denylist_builtin_match(identifier, process)) {
        *denyHitOut = GM_DENY_BUILTIN;
        return;
    }
    const bool primaryMetaAllowed = garnet_vt_sandbox_allows_path(
        garnet_vt_darwin_sandbox_check, NULL, "file-read-metadata", GARNET_VT_DENYLIST_PRIMARY);
    if (!garnet_vt_sandbox_allows_path(
            garnet_vt_darwin_sandbox_check, NULL, "file-read-data", GARNET_VT_DENYLIST_PRIMARY)) {
        if (primaryMetaAllowed) {
            struct stat current;
            pthread_mutex_lock(&denylist_lock);
            const bool matchedSnapshot = !strcmp(denylist_snapshot.identifier, identifier) &&
                                         !strcmp(denylist_snapshot.process, process) &&
                                         !lstat(GARNET_VT_DENYLIST_PRIMARY, &current) &&
                                         same_denylist(&denylist_snapshot.file, &current);
            const bool snapshotAllowed = denylist_snapshot.allowed;
            pthread_mutex_unlock(&denylist_lock);
            if (matchedSnapshot) {
                if (!snapshotAllowed) *denyHitOut = GM_DENY_PROC;
                return;
            }
        }
        *denyErrOut = EPERM;
        return;
    }
    const int descriptor = open(GARNET_VT_DENYLIST_PRIMARY, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) {
        const int error = errno;
        if (error == EPERM || error == EACCES) {
            if (primaryMetaAllowed) {
                struct stat current;
                pthread_mutex_lock(&denylist_lock);
                const bool matchedSnapshot = !strcmp(denylist_snapshot.identifier, identifier) &&
                                             !strcmp(denylist_snapshot.process, process) &&
                                             !lstat(GARNET_VT_DENYLIST_PRIMARY, &current) &&
                                             same_denylist(&denylist_snapshot.file, &current);
                const bool snapshotAllowed = denylist_snapshot.allowed;
                pthread_mutex_unlock(&denylist_lock);
                if (matchedSnapshot) {
                    if (!snapshotAllowed) *denyHitOut = GM_DENY_PROC;
                    return;
                }
            }
            *denyErrOut = error;
            return;
        }
        if (error != ENOENT && error != ENOTDIR) {
            *denyErrOut = error;
            return;
        }
        int legacyError = 0;
        *denyHitOut = garnet_vt_denylist_eval_checked(
            cls, GARNET_VT_DENYLIST_LEGACY, identifier, process,
            garnet_vt_darwin_sandbox_check, NULL, &legacyError);
        *denyErrOut = legacyError;
        return;
    }
    FILE *stream = fdopen(descriptor, "r");
    if (!stream) {
        close(descriptor);
        *denyErrOut = EBADF;
        return;
    }
    struct stat before, after, current;
    const bool validFile = !fstat(descriptor, &before) && S_ISREG(before.st_mode) && before.st_uid == 0 &&
                           !(before.st_mode & (S_IWGRP | S_IWOTH));
    const gm_deny_kind_t hit = validFile ? garnet_vt_denylist_check_stream(stream, identifier, process) : GM_DENY_NONE;
    const bool fdIntact = validFile && !ferror(stream) && !fstat(descriptor, &after) &&
                          same_denylist(&before, &after);
    const bool intact = fdIntact &&
                        (!primaryMetaAllowed ||
                         (!lstat(GARNET_VT_DENYLIST_PRIMARY, &current) && same_denylist(&after, &current)));
    fclose(stream);
    if (!intact) {
        *denyErrOut = EBADF;
        return;
    }
    const bool allowed = hit == GM_DENY_NONE;
    pthread_mutex_lock(&denylist_lock);
    if (strlcpy(denylist_snapshot.identifier, identifier, sizeof(denylist_snapshot.identifier)) < sizeof(denylist_snapshot.identifier) &&
        strlcpy(denylist_snapshot.process, process, sizeof(denylist_snapshot.process)) < sizeof(denylist_snapshot.process)) {
        denylist_snapshot.file = after;
        denylist_snapshot.allowed = allowed;
    }
    pthread_mutex_unlock(&denylist_lock);
    *denyHitOut = hit;
}

static pthread_mutex_t kernel_probe_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    bool valid;
    uint32_t abiMinor;
    uint32_t infoFlags;
} kernel_probe_cache;

static bool probe_kernel_video_info(uint32_t *abiMinorOut, uint32_t *infoFlagsOut) {
    *abiMinorOut = 0;
    *infoFlagsOut = 0;
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(GARNET_VT_SVC_ACCEL));
    if (!svc) return false;
    io_connect_t conn = 0;
    kern_return_t kr = KERN_FAILURE;
    for (int tries = 0;; ++tries) {
        kr = IOServiceOpen(svc, mach_task_self(), GM_GRNT_MAGIC, &conn);
        if (!garnet_vt_probe_retry((uint32_t)kr, tries)) break;
        usleep(10000);
    }
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return false;

    uint64_t in[2] = { (uint64_t)GARNET_NATIVE_ABI_VERSION, GM_GRNT_HELLO_MINOR_CAP }, out[4] = { 0 };
    uint32_t outCnt = 4;
    kern_return_t hk = IOConnectCallScalarMethod(conn, GM_GRNT_SEL_HELLO, in, 2, out, &outCnt);
    if (hk != KERN_SUCCESS && GARNET_NATIVE_ABI_VERSION > 1u) {
        in[0] = 1ull;
        outCnt = 4;
        memset(out, 0, sizeof(out));
        hk = IOConnectCallScalarMethod(conn, GM_GRNT_SEL_HELLO, in, 2, out, &outCnt);
    }
    uint32_t abiMajor = 0, abiMinor = 0, infoFlags = 0, budgetFlags = 0;
    kern_return_t ik = KERN_FAILURE;
    if (hk == KERN_SUCCESS) {
        abiMajor = (uint32_t)(out[0] & 0xFFFFu);
        abiMinor = (uint32_t)(out[0] >> 16);
        struct rdna4n_info info;
        size_t isz = sizeof(info);
        memset(&info, 0, sizeof(info));
        ik = IOConnectCallStructMethod(conn, GM_GRNT_SEL_QUERYINFO, NULL, 0, &info, &isz);
        if (ik == KERN_SUCCESS && isz >= GM_GRNT_QUERYINFO_BYTES) {
            infoFlags = info.flags;
            budgetFlags = info.reserved[RDNA4N_INFO_R_BUDGET_FLAGS];
            if (info.abi_version > abiMajor) abiMajor = info.abi_version;
            const uint32_t infoMinor = info.reserved[2];
            if (infoMinor > abiMinor) abiMinor = infoMinor;
            abiMinor = garnet_vt_effective_abi_minor(abiMajor, abiMinor);
        } else if (ik == KERN_SUCCESS) {
            ik = KERN_FAILURE;
        }
    }
    IOServiceClose(conn);
    if (hk != KERN_SUCCESS || ik != KERN_SUCCESS) return false;
    if ((infoFlags & GM_GRNT_INFO_FLAG_HUNG) != 0u || (budgetFlags & GARNET_VT_BUDGET_APP) == 0u) return false;
    *abiMinorOut = abiMinor;
    *infoFlagsOut = infoFlags;
    return true;
}

static bool video_allowed_internal(bool forceRefresh) {
    const char *process = getprogname();
    const gm_proc_class_t cls = garnet_vt_classify_process(process, geteuid());
    const char *optIn = getenv("GARNET_VT");
    const char *disabled = getenv("GARNET_NO_VT");
    if (!process || cls != GM_PROC_OTHER || (disabled && !strcmp(disabled, "1")))
        return false;

    struct stat status;
    int primaryError = 0;
    const int primary = garnet_vt_probe_path_checked(
        GM_PATH_KILL_PRIMARY, garnet_vt_darwin_sandbox_check, NULL,
        garnet_vt_darwin_stat_cb, &status, &primaryError);
    const gm_kill_state_t killState = garnet_vt_kill_state(primary, primaryError);
    const int killErr = primaryError;
    if (killState == GM_KILL_PRESENT) return false;

    char identifier[512] = {0};
    CFBundleRef main = CFBundleGetMainBundle();
    CFStringRef bundleID = main ? CFBundleGetIdentifier(main) : NULL;
    if (bundleID && !CFStringGetCString(bundleID, identifier, sizeof(identifier), kCFStringEncodingUTF8))
        return false;
    gm_deny_kind_t denyHit = GM_DENY_NONE;
    int denyErr = 0;
    check_denylist(cls, identifier, process, &denyHit, &denyErr);
    if (denyHit != GM_DENY_NONE) return false;

    bool haveProbe = false;
    uint32_t abiMinor = 0, infoFlags = 0;
    pthread_mutex_lock(&kernel_probe_lock);
    if (!forceRefresh && kernel_probe_cache.valid) {
        haveProbe = true;
        abiMinor = kernel_probe_cache.abiMinor;
        infoFlags = kernel_probe_cache.infoFlags;
    }
    pthread_mutex_unlock(&kernel_probe_lock);
    if (!haveProbe) {
        haveProbe = probe_kernel_video_info(&abiMinor, &infoFlags);
        pthread_mutex_lock(&kernel_probe_lock);
        kernel_probe_cache.valid = haveProbe;
        kernel_probe_cache.abiMinor = abiMinor;
        kernel_probe_cache.infoFlags = infoFlags;
        pthread_mutex_unlock(&kernel_probe_lock);
    }
    return garnet_vt_gate_allows(cls, optIn, disabled, killState, killErr, denyHit, denyErr,
                                 haveProbe, abiMinor, infoFlags);
}

static struct garnet_vt_allowed_cache video_allowed_cache = GARNET_VT_ALLOWED_CACHE_INIT;

static bool monotonic_now_ns(uint64_t *outNs) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_sec < 0 || ts.tv_nsec < 0) return false;
    *outNs = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    return true;
}

static bool video_allowed_eval_cb(bool forceRefresh, void *ctx) {
    (void)ctx;
    return video_allowed_internal(forceRefresh);
}

bool garnet_vt_video_allowed(void) {
    uint64_t nowNs = 0;
    if (!monotonic_now_ns(&nowNs)) return video_allowed_internal(false);
    return garnet_vt_allowed_cache_eval(&video_allowed_cache, nowNs, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        false, video_allowed_eval_cb, NULL);
}

bool garnet_vt_video_allowed_refresh(void) {
    uint64_t nowNs = 0;
    if (!monotonic_now_ns(&nowNs)) {
        atomic_store_explicit(&video_allowed_cache.packed, 0ull, memory_order_release);
        return video_allowed_internal(true);
    }
    return garnet_vt_allowed_cache_eval(&video_allowed_cache, nowNs, GARNET_VT_ALLOWED_CACHE_TTL_NS,
                                        true, video_allowed_eval_cb, NULL);
}

bool garnet_vt_videotoolbox_loaded(void) {
    const uint32_t count = _dyld_image_count();
    for (uint32_t index = 0; index < count; ++index) {
        const char *name = _dyld_get_image_name(index);
        if (name && strstr(name, "/VideoToolbox.framework/")) return true;
    }
    return false;
}

static PFN_vkGetInstanceProcAddr open_bundled_radv(struct garnet_vt_device *device) {
    if (!garnet_vt_video_allowed()) return NULL;

    Dl_info ownImage;
    char primary[PATH_MAX];
    char fallback[PATH_MAX];
    if (!dladdr((const void *)&garnet_vt_attach_metal_v2, &ownImage)) return NULL;
    const size_t nCandidates = garnet_vt_radv_candidates(
        ownImage.dli_fname, primary, sizeof(primary), fallback, sizeof(fallback));
    if (nCandidates == 0u) return NULL;
    const char *candidates[2] = { primary, fallback };
    for (size_t i = 0u; i < nCandidates; ++i) {
        device->library = dlopen(candidates[i], RTLD_LOCAL | RTLD_NOW | RTLD_FIRST | RTLD_NODELETE);
        if (device->library) break;
    }
    if (!device->library) return NULL;
    PFN_vkGetInstanceProcAddr proc =
        (PFN_vkGetInstanceProcAddr)dlsym(device->library, "radv_darwin_internal_get_instance_proc_addr");
    if (!proc) {
        proc = (PFN_vkGetInstanceProcAddr)dlsym(device->library, "vk_icdGetInstanceProcAddr");
    }
    int (*setService)(const char *) = (int (*)(const char *))dlsym(device->library, GARNET_VT_MESA_SETTER);
    if (!proc || !setService || setService(garnet_vt_mesa_service_for_class(GM_PROC_OTHER))) {
        garnet_vt_close_device(device);
        return NULL;
    }
    return proc;
}
#endif

static VkResult create_video_device_on_physical(struct garnet_vt_device *device, VkQueueFlagBits direction,
                                                bool needTransfer) {
    struct garnet_video_device *handles = &device->handles;
    PFN_vkGetInstanceProcAddr proc = handles->getInstanceProcAddr;
#define InstanceProc(name) (PFN_##name)proc(handles->instance, #name)
    device->destroyDevice = InstanceProc(vkDestroyDevice);
    PFN_vkEnumerateDeviceExtensionProperties enumerateExtensions = InstanceProc(vkEnumerateDeviceExtensionProperties);
    PFN_vkGetPhysicalDeviceQueueFamilyProperties queryFamilies = InstanceProc(vkGetPhysicalDeviceQueueFamilyProperties);
    PFN_vkGetPhysicalDeviceFeatures2 queryFeatures = InstanceProc(vkGetPhysicalDeviceFeatures2);
    PFN_vkCreateDevice createDevice = InstanceProc(vkCreateDevice);
    handles->getDeviceProcAddr = InstanceProc(vkGetDeviceProcAddr);
#undef InstanceProc
    VkQueueFamilyProperties *families = NULL;
    VkExtensionProperties *extensions = NULL;
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    if (!device->destroyDevice || !enumerateExtensions || !queryFamilies || !queryFeatures ||
        !createDevice || !handles->getDeviceProcAddr) goto done;

    const VkPhysicalDevice physical = handles->physicalDevice;
    uint32_t extensionCount = 0, familyCount = 0;
    if (enumerateExtensions(physical, NULL, &extensionCount, NULL) != VK_SUCCESS || !extensionCount) goto done;
    queryFamilies(physical, &familyCount, NULL);
    if (!familyCount) goto done;
    extensions = calloc(extensionCount, sizeof(*extensions));
    families = calloc(familyCount, sizeof(*families));
    if (!extensions || !families) {
        result = VK_ERROR_OUT_OF_HOST_MEMORY;
        goto done;
    }
    result = enumerateExtensions(physical, NULL, &extensionCount, extensions);
    if (result != VK_SUCCESS) goto done;
    queryFamilies(physical, &familyCount, families);

    result = VK_ERROR_FEATURE_NOT_PRESENT;
    if (!garnet_video_has_extension(extensions, extensionCount, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) goto done;
    struct garnet_video_plan plan;
    garnet_video_plan_init(&plan, physical, queryFeatures, extensions, extensionCount, families, familyCount);
    handles->videoFamily = plan.family[direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR];
    if (handles->videoFamily == UINT32_MAX) goto done;

    handles->graphicsFamily = UINT32_MAX;
    if (needTransfer) {
        for (uint32_t family = 0; family < familyCount; ++family) {
            const VkQueueFlags flags = families[family].queueFlags;
            if (family != handles->videoFamily && families[family].queueCount &&
                !(flags & VK_QUEUE_GRAPHICS_BIT) && (flags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) {
                handles->graphicsFamily = family;
                break;
            }
        }
        if (handles->graphicsFamily == UINT32_MAX) {
            for (uint32_t family = 0; family < familyCount; ++family) {
                const VkQueueFlags flags = families[family].queueFlags;
                if (family != handles->videoFamily && families[family].queueCount &&
                    (flags & (VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))) {
                    handles->graphicsFamily = family;
                    break;
                }
            }
        }
        if (handles->graphicsFamily == UINT32_MAX) goto done;
    }

    VkPhysicalDeviceVulkan13Features supported13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features supported12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &supported13 };
    VkPhysicalDeviceFeatures2 supported = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &supported12 };
    queryFeatures(physical, &supported);
    const bool encode = direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR;
    if (!supported12.timelineSemaphore || !supported13.synchronization2 || (encode && !supported12.hostQueryReset)) goto done;

    VkPhysicalDeviceVulkan13Features enable13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    const VkPhysicalDeviceVulkan12Features enable12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &enable13, .timelineSemaphore = VK_TRUE, .hostQueryReset = encode };
    garnet_video_plan_enable(&plan, &enable13);
    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queues[] = {
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = handles->videoFamily,
          .queueCount = 1, .pQueuePriorities = &priority },
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = handles->graphicsFamily,
          .queueCount = 1, .pQueuePriorities = &priority },
    };
    const char *enableExtensions[1 + sizeof(plan.extensions) / sizeof(plan.extensions[0])] = {
        VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
    };
    for (uint32_t index = 0; index < plan.extensionCount; ++index)
        enableExtensions[index + 1] = plan.extensions[index];
    const VkDeviceCreateInfo deviceInfo = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &enable12,
        .queueCreateInfoCount = needTransfer ? 2u : 1u, .pQueueCreateInfos = queues,
        .enabledExtensionCount = plan.extensionCount + 1, .ppEnabledExtensionNames = enableExtensions };
    result = createDevice(physical, &deviceInfo, NULL, &handles->device);
    if (result != VK_SUCCESS) goto done;
    handles->encodeRgb = direction == VK_QUEUE_VIDEO_ENCODE_BIT_KHR && plan.rgbEncode.videoEncodeRgbConversion;
    PFN_vkGetDeviceQueue getQueue = (PFN_vkGetDeviceQueue)handles->getDeviceProcAddr(handles->device, "vkGetDeviceQueue");
    PFN_vkQueueSubmit rawSubmit = (PFN_vkQueueSubmit)handles->getDeviceProcAddr(handles->device, "vkQueueSubmit");
    PFN_vkQueueWaitIdle rawWaitIdle = (PFN_vkQueueWaitIdle)handles->getDeviceProcAddr(handles->device, "vkQueueWaitIdle");
    if (!getQueue || !rawSubmit) {
        result = VK_ERROR_INITIALIZATION_FAILED;
        goto done;
    }
    getQueue(handles->device, handles->videoFamily, 0, &handles->videoQueue);
    if (needTransfer) getQueue(handles->device, handles->graphicsFamily, 0, &handles->graphicsQueue);
    result = init_queue_locks(device, direction, rawSubmit, rawWaitIdle);

done:
    free(families);
    free(extensions);
    if (result != VK_SUCCESS) garnet_vt_close_device(device);
    return result;
}

VkResult garnet_vt_acquire_device(struct garnet_vt_device *device, garnet_metal_video_device_fn share,
                                  PFN_vkGetInstanceProcAddr proc, VkQueueFlagBits direction, bool needTransfer) {
    *device = (struct garnet_vt_device){0};
    if (direction != VK_QUEUE_VIDEO_DECODE_BIT_KHR && direction != VK_QUEUE_VIDEO_ENCODE_BIT_KHR)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    if (!share) share = atomic_load_explicit(&metal_device, memory_order_acquire);
    if (share) {
        struct garnet_video_device shared = {0};
        if (!share(direction, &shared) || !shared.device || !shared.videoQueue || !shared.submit ||
            (needTransfer && !shared.graphicsQueue)) return VK_ERROR_FEATURE_NOT_PRESENT;
        if (!shared.instance || !shared.physicalDevice || !shared.getInstanceProcAddr) {
            device->handles = shared;
            PFN_vkQueueWaitIdle rawWaitIdle = shared.getDeviceProcAddr
                ? (PFN_vkQueueWaitIdle)shared.getDeviceProcAddr(shared.device, "vkQueueWaitIdle")
                : NULL;
            const VkResult lockRes = init_queue_locks(device, direction, shared.submit, rawWaitIdle);
            if (lockRes != VK_SUCCESS) {
                garnet_vt_close_device(device);
                return lockRes;
            }
            return VK_SUCCESS;
        }
        /* Isolate VideoToolbox onto a dedicated VkDevice on GarnetMetal's VkInstance /
         * VkPhysicalDevice so a VCN submit error cannot trigger radv_queue_set_lost()
         * on GarnetMetal's rendering VkDevice and quarantine the host process. */
        device->handles.instance = shared.instance;
        device->handles.physicalDevice = shared.physicalDevice;
        device->handles.getInstanceProcAddr = shared.getInstanceProcAddr;
        return create_video_device_on_physical(device, direction, needTransfer);
    }
#ifdef __APPLE__
    if (!proc) proc = open_bundled_radv(device);
#endif
    if (!proc) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateInstance createInstance = (PFN_vkCreateInstance)proc(VK_NULL_HANDLE, "vkCreateInstance");
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Garnet Video", .apiVersion = VK_API_VERSION_1_3 };
    const VkInstanceCreateInfo instanceInfo = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    struct garnet_video_device *handles = &device->handles;
    VkResult result = createInstance ? createInstance(&instanceInfo, NULL, &handles->instance) : VK_ERROR_INITIALIZATION_FAILED;
    if (result != VK_SUCCESS) {
        garnet_vt_close_device(device);
        return result;
    }

    device->destroyInstance = (PFN_vkDestroyInstance)proc(handles->instance, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enumerateDevices =
        (PFN_vkEnumeratePhysicalDevices)proc(handles->instance, "vkEnumeratePhysicalDevices");
    handles->getInstanceProcAddr = proc;
    uint32_t physicalCount = 1;
    if (!enumerateDevices ||
        enumerateDevices(handles->instance, &physicalCount, &handles->physicalDevice) != VK_SUCCESS || !physicalCount) {
        garnet_vt_close_device(device);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return create_video_device_on_physical(device, direction, needTransfer);
}
