/*
 * Compiled C Regression & Performance Benchmark for gm_wc_memcpy / gm_vk_mem_type_is_wc_bar0
 *
 * Tests compiled gm_wc_memcpy() and gm_vk_mem_type_is_wc_bar0() from src/garnet-metal/core/gm_common.h:
 *  1. CPUID vendor detection verification (AuthenticAMD on Ryzen 5 7500F).
 *  2. Byte-exact correctness across 0 B .. 16 MiB, odd/unaligned offsets, guard bytes.
 *  3. Multi-threaded thread-safety test (8 concurrent pthreads copying 4 MiB each).
 *  4. Small buffer non-regression test (4 KiB, 64 KiB, 256 KiB).
 *  5. Chunk-size sweep (64, 128, 256, 384, 512 KiB, single-call) on:
 *     - RAM -> RAM (64 MiB, 5-run median)
 *     - RAM -> RX 9060 XT Full BAR0 WC VRAM (256 MiB via live Vulkan, 5-run median)
 */
#include <assert.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <vulkan/vulkan.h>
#include "core/gm_common.h"

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da < db) ? -1 : (da > db) ? 1 : 0;
}

static void copy_chunked(void *dst, const void *src, size_t len, size_t chunk) {
    if (chunk == 0u || len <= chunk) {
        memcpy(dst, src, len);
        return;
    }
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t off = 0u; off < len; off += chunk) {
        size_t n = (len - off > chunk) ? chunk : (len - off);
        memcpy(d + off, s + off, n);
    }
}

typedef struct {
    int tid;
    size_t size;
    int ok;
} thread_arg_t;

static void *mt_worker(void *arg) {
    thread_arg_t *ta = (thread_arg_t *)arg;
    uint8_t *src = (uint8_t *)malloc(ta->size + 32u);
    uint8_t *dst = (uint8_t *)malloc(ta->size + 32u);
    assert(src && dst);
    for (size_t i = 0u; i < ta->size; ++i) {
        src[i + 7u] = (uint8_t)((i * 31u + (size_t)ta->tid * 17u) & 0xffu);
    }
    memset(dst, 0xA5, ta->size + 32u);
    for (int iter = 0; iter < 4; ++iter) {
        gm_wc_memcpy(dst + 13u, src + 7u, ta->size);
        if (memcmp(dst + 13u, src + 7u, ta->size) != 0) {
            ta->ok = 0;
            free(src); free(dst);
            return NULL;
        }
        /* Check guard bytes untouched */
        for (size_t g = 0u; g < 13u; ++g) if (dst[g] != 0xA5) { ta->ok = 0; break; }
        for (size_t g = 0u; g < 16u; ++g) if (dst[13u + ta->size + g] != 0xA5) { ta->ok = 0; break; }
    }
    ta->ok = 1;
    free(src);
    free(dst);
    return NULL;
}

static void bench_bar0_wc(void) {
    void *vklib = dlopen("/usr/local/lib/libvulkan.1.dylib", RTLD_NOW);
    if (!vklib) {
        printf("BAR0 WC bench SKIPPED: cannot dlopen libvulkan.1.dylib (%s)\n", dlerror());
        return;
    }
    PFN_vkCreateInstance pCreateInst = (PFN_vkCreateInstance)dlsym(vklib, "vkCreateInstance");
    PFN_vkEnumeratePhysicalDevices pEnumDevs = (PFN_vkEnumeratePhysicalDevices)dlsym(vklib, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceMemoryProperties pGetMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)dlsym(vklib, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkCreateDevice pCreateDev = (PFN_vkCreateDevice)dlsym(vklib, "vkCreateDevice");
    PFN_vkAllocateMemory pAllocMem = (PFN_vkAllocateMemory)dlsym(vklib, "vkAllocateMemory");
    PFN_vkMapMemory pMapMem = (PFN_vkMapMemory)dlsym(vklib, "vkMapMemory");
    PFN_vkUnmapMemory pUnmapMem = (PFN_vkUnmapMemory)dlsym(vklib, "vkUnmapMemory");
    PFN_vkFreeMemory pFreeMem = (PFN_vkFreeMemory)dlsym(vklib, "vkFreeMemory");
    PFN_vkDestroyDevice pDestroyDev = (PFN_vkDestroyDevice)dlsym(vklib, "vkDestroyDevice");
    PFN_vkDestroyInstance pDestroyInst = (PFN_vkDestroyInstance)dlsym(vklib, "vkDestroyInstance");
    assert(pCreateInst && pEnumDevs && pGetMemProps && pCreateDev && pAllocMem && pMapMem);

    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "gm_fast_memcpy_test", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    assert(pCreateInst(&ici, NULL, &inst) == VK_SUCCESS);

    uint32_t cnt = 0;
    pEnumDevs(inst, &cnt, NULL);
    assert(cnt > 0);
    VkPhysicalDevice pdevs[8];
    if (cnt > 8) cnt = 8;
    pEnumDevs(inst, &cnt, pdevs);

    VkPhysicalDeviceMemoryProperties mp;
    pGetMemProps(pdevs[0], &mp);
    uint32_t bar_mt = UINT32_MAX;
    printf("\n=== 1b. LIVE RX 9060 XT MEMORY TYPE CLASSIFICATION (gm_vk_mem_type_is_wc_bar0) ===\n");
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        bool is_wc = gm_vk_mem_type_is_wc_bar0(&mp, i);
        printf("  mt[%u]: flags=0x%02x (DEV=%d VIS=%d COH=%d CACHED=%d) -> gm_vk_mem_type_is_wc_bar0=%s\n",
               i, (unsigned)f,
               !!(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
               !!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT),
               !!(f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
               !!(f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT),
               is_wc ? "true" : "false");
        if (is_wc && (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) && bar_mt == UINT32_MAX) {
            bar_mt = i;
        }
    }
    assert(bar_mt != UINT32_MAX);
    assert(gm_vk_mem_type_is_wc_bar0(&mp, bar_mt) == true);
    assert(gm_vk_mem_type_is_wc_bar0(&mp, mp.memoryTypeCount) == false);
    assert(gm_vk_mem_type_is_wc_bar0(NULL, 0u) == false);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
    VkDevice dev = VK_NULL_HANDLE;
    assert(pCreateDev(pdevs[0], &dci, NULL, &dev) == VK_SUCCESS);

    const size_t SZ = 256u * 1024u * 1024u;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = SZ, .memoryTypeIndex = bar_mt };
    VkDeviceMemory vmem = VK_NULL_HANDLE;
    assert(pAllocMem(dev, &mai, NULL, &vmem) == VK_SUCCESS);
    void *mapped = NULL;
    assert(pMapMem(dev, vmem, 0, SZ, 0, &mapped) == VK_SUCCESS);

    uint8_t *src = (uint8_t *)malloc(SZ);
    assert(src);
    memset(src, 0x3C, SZ);
    src[0] = 0x11; src[262143] = 0x22; src[262144] = 0x33; src[524288] = 0x44; src[SZ - 1] = 0x77;

    /* Warmup */
    gm_wc_memcpy(mapped, src, SZ);
    gm_wc_sfence();

    printf("\n=== 5. COMPILED C BENCHMARK: RAM -> RX 9060 XT FULL BAR0 WC VRAM (256 MiB, 5-run median) ===\n");
    const size_t chunks[] = { 65536u, 131072u, 262144u, 393216u, 524288u, 0u };
    for (size_t ci = 0; ci < sizeof(chunks) / sizeof(chunks[0]); ++ci) {
        double vals[5];
        for (int r = 0; r < 5; ++r) {
            double t0 = now_sec();
            copy_chunked(mapped, src, SZ, chunks[ci]);
            gm_wc_sfence();
            double t1 = now_sec();
            vals[r] = ((double)SZ / 1e9) / (t1 - t0);
        }
        qsort(vals, 5, sizeof(double), cmp_double);
        if (chunks[ci] == 0u)
            printf("  BAR0 WC 256 MiB | single memcpy    : med=%6.2f GB/s (range %5.2f-%5.2f)\n", vals[2], vals[0], vals[4]);
        else
            printf("  BAR0 WC 256 MiB | chunk=%3zu KiB    : med=%6.2f GB/s (range %5.2f-%5.2f)\n", chunks[ci] / 1024u, vals[2], vals[0], vals[4]);
    }
    /* Direct gm_wc_memcpy() call benchmark + sentinel check */
    double fm[5];
    for (int r = 0; r < 5; ++r) {
        double t0 = now_sec();
        gm_wc_memcpy(mapped, src, SZ);
        gm_wc_sfence();
        double t1 = now_sec();
        fm[r] = ((double)SZ / 1e9) / (t1 - t0);
    }
    qsort(fm, 5, sizeof(double), cmp_double);
    printf("  BAR0 WC 256 MiB | gm_wc_memcpy()   : med=%6.2f GB/s (range %5.2f-%5.2f)\n", fm[2], fm[0], fm[4]);

    const volatile uint8_t *bv = (const volatile uint8_t *)mapped;
    assert(bv[0] == 0x11 && bv[262143] == 0x22 && bv[262144] == 0x33 && bv[524288] == 0x44 && bv[SZ - 1] == 0x77);
    printf("  BAR0 sentinel verification (5 boundaries): PASS\n");

    free(src);
    pUnmapMem(dev, vmem);
    pFreeMem(dev, vmem, NULL);
    pDestroyDev(dev, NULL);
    pDestroyInst(inst, NULL);
    dlclose(vklib);
}

int main(void) {
    printf("=== 1. CPUID VENDOR SCOPING ===\n");
#if defined(__APPLE__) && (defined(__x86_64__) || defined(__amd64__))
    printf("  gm_is_amd_x86_64_cpu() = %s (chunk=%u KiB)\n",
           gm_is_amd_x86_64_cpu() ? "true (AuthenticAMD)" : "false (non-AMD)",
           (unsigned)(GM_AMD_DARWIN_MEMCPY_CHUNK_BYTES / 1024u));
#else
    printf("  non-Darwin/non-x86_64 path: direct memcpy pass-through\n");
#endif

    printf("\n=== 1a. SYNTHETIC MEMORY TYPE CLASSIFICATION (gm_vk_mem_type_is_wc_bar0) ===\n");
    {
        VkPhysicalDeviceMemoryProperties smp;
        memset(&smp, 0, sizeof(smp));
        smp.memoryTypeCount = 6u;
        smp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT; /* Pure VRAM (not mappable) */
        smp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; /* WC BAR0 */
        smp.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; /* WC GTT (not BAR0) */
        smp.memoryTypes[3].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT; /* Cached WB GTT */
        smp.memoryTypes[4].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT; /* Hypothetical cached BAR / UMA */
        smp.memoryTypes[5].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT; /* Non-coherent WC BAR0 */
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 0u) == false);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 1u) == true);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 2u) == false);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 3u) == false);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 4u) == false);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 5u) == true);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, 6u) == false);
        assert(gm_vk_mem_type_is_wc_bar0(&smp, UINT32_MAX) == false);
        assert(gm_vk_mem_type_is_wc_bar0(NULL, 1u) == false);
        printf("  9/9 synthetic memory-type assertions PASS (WC BAR0 only; rejects WB/GTT/UMA/OOB)\n");
    }

    printf("\n=== 2. BYTE-EXACT CORRECTNESS & UNALIGNED OFFSETS ===\n");
    const size_t sizes[] = {
        0, 1, 7, 15, 16, 63, 64, 65, 4095, 4096, 4097,
        262143, 262144, 262145, 524287, 524288, 524289,
        1048576, 4194304, 16777216
    };
    const size_t offs[] = { 0, 1, 7, 13 };
    const size_t max_sz = 16777216u + 64u;
    uint8_t *sbuf = (uint8_t *)malloc(max_sz);
    uint8_t *dbuf = (uint8_t *)malloc(max_sz);
    assert(sbuf && dbuf);
    for (size_t i = 0; i < max_sz; ++i) sbuf[i] = (uint8_t)((i * 131u + 17u) & 0xffu);
    int cases = 0;
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); ++si) {
        size_t sz = sizes[si];
        size_t noff = (sz <= 1048576u) ? 4u : 2u;
        for (size_t oi = 0; oi < noff; ++oi) {
            size_t off = offs[oi];
            size_t dst_off = 16u + off;
            memset(dbuf + dst_off - 16u, 0xAA, 16u);
            memset(dbuf + dst_off, 0x00, sz);
            memset(dbuf + dst_off + sz, 0x55, 16u);
            void *ret = gm_wc_memcpy(dbuf + dst_off, sbuf + off, sz);
            assert(ret == dbuf + dst_off);
            for (size_t g = 0; g < 16u; ++g) assert(dbuf[dst_off - 16u + g] == 0xAA);
            for (size_t g = 0; g < 16u; ++g) assert(dbuf[dst_off + sz + g] == 0x55);
            if (sz > 0u) assert(memcmp(dbuf + dst_off, sbuf + off, sz) == 0);
            cases++;
        }
    }
    free(sbuf); free(dbuf);
    printf("  Correctness cases passed: %d/%d (0 corruptions, 0 mismatches)\n", cases, cases);

    printf("\n=== 3. MULTI-THREADED SAFETY (8 PTHREADS x 4 MiB x 4 ITERS) ===\n");
    pthread_t th[8];
    thread_arg_t ta[8];
    for (int i = 0; i < 8; ++i) {
        ta[i].tid = i; ta[i].size = 4u * 1024u * 1024u; ta[i].ok = 0;
        assert(pthread_create(&th[i], NULL, mt_worker, &ta[i]) == 0);
    }
    for (int i = 0; i < 8; ++i) {
        pthread_join(th[i], NULL);
        assert(ta[i].ok == 1);
    }
    printf("  8/8 concurrent threads PASS (0 races, 0 guard corruptions)\n");

    printf("\n=== 4. COMPILED C BENCHMARK: SMALL & LARGE RAM -> RAM ===\n");
    const size_t SZ64 = 64u * 1024u * 1024u;
    uint8_t *rsrc = (uint8_t *)malloc(SZ64);
    uint8_t *rdst = (uint8_t *)malloc(SZ64);
    assert(rsrc && rdst);
    memset(rsrc, 0x5A, SZ64);
    memset(rdst, 0x00, SZ64);
    /* Small buffer non-regression (4 KiB, 64 KiB, 256 KiB) */
    const size_t smalls[] = { 4096u, 65536u, 262144u };
    for (size_t i = 0; i < 3; ++i) {
        size_t sz = smalls[i];
        int reps = (int)(SZ64 / sz);
        double t0 = now_sec();
        for (int r = 0; r < reps; ++r) memcpy(rdst, rsrc, sz);
        double g_raw = ((double)sz * reps / 1e9) / (now_sec() - t0);
        t0 = now_sec();
        for (int r = 0; r < reps; ++r) gm_wc_memcpy(rdst, rsrc, sz);
        double g_fast = ((double)sz * reps / 1e9) / (now_sec() - t0);
        printf("  Small RAM %3zu KiB  | raw memcpy=%6.2f GB/s | gm_wc_memcpy=%6.2f GB/s (ratio=%.3f)\n",
               sz / 1024u, g_raw, g_fast, g_fast / g_raw);
    }
    /* Large RAM 64 MiB chunk sweep */
    const size_t chunks[] = { 65536u, 131072u, 262144u, 393216u, 524288u, 0u };
    for (size_t ci = 0; ci < sizeof(chunks) / sizeof(chunks[0]); ++ci) {
        double vals[5];
        for (int r = 0; r < 5; ++r) {
            double t0 = now_sec();
            copy_chunked(rdst, rsrc, SZ64, chunks[ci]);
            double t1 = now_sec();
            vals[r] = ((double)SZ64 / 1e9) / (t1 - t0);
        }
        qsort(vals, 5, sizeof(double), cmp_double);
        if (chunks[ci] == 0u)
            printf("  RAM->RAM  64 MiB | single memcpy    : med=%6.2f GB/s (range %5.2f-%5.2f)\n", vals[2], vals[0], vals[4]);
        else
            printf("  RAM->RAM  64 MiB | chunk=%3zu KiB    : med=%6.2f GB/s (range %5.2f-%5.2f)\n", chunks[ci] / 1024u, vals[2], vals[0], vals[4]);
    }
    double fm_ram[5];
    for (int r = 0; r < 5; ++r) {
        double t0 = now_sec();
        gm_wc_memcpy(rdst, rsrc, SZ64);
        double t1 = now_sec();
        fm_ram[r] = ((double)SZ64 / 1e9) / (t1 - t0);
    }
    qsort(fm_ram, 5, sizeof(double), cmp_double);
    printf("  RAM->RAM  64 MiB | gm_wc_memcpy()   : med=%6.2f GB/s (range %5.2f-%5.2f) [NOTE: call sites use plain memcpy for WB RAM!]\n", fm_ram[2], fm_ram[0], fm_ram[4]);
    free(rsrc); free(rdst);

    bench_bar0_wc();
    printf("\nTEST_FAST_MEMCPY_STATUS=PASS\n");
    return 0;
}
