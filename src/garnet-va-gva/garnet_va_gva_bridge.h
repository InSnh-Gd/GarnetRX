#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "garnet_va_gva_abi.h"

struct garnet_va_gva_context_desc {
    enum garnet_avd_route route;
    uint32_t width;
    uint32_t height;
    uint32_t bitDepth;
    uint32_t srcFourCC;
    uint32_t dstFourCC;
};

struct garnet_va_gva_submit_desc {
    enum garnet_avd_route route;
    void *backendContext;
    const void *codecParams;
    const void *chainedOutput;
    const void *bitstreamData;
    uint32_t bitstreamOffset;
    uint32_t bitstreamBytes;
    uint8_t *ownedBitstream;
    uint32_t poolType;
    uint32_t poolIndex;
    bool hasPoolRef;
    uint32_t outputSurfaceId;
    void *outputSurfaceRef;
    uint32_t inputSurfaceId;
    void *inputSurfaceRef;
    uint32_t tileOffsetX;
    uint32_t tileOffsetY;
    uint32_t picWidth;
    uint32_t picHeight;
    uint8_t nalLengthSize;
    uint32_t sliceCount;
    uint32_t sliceOffsets[GARNET_AVD_MAX_SLICES];
    bool forceKeyframe;
    uint32_t encodeQp;                /* 0 when the client gave none */
    uint32_t encodeProfileIdc;        /* H.264 profile_idc, 0 when the client gave none */
    uint8_t *encodeOutData;
    uint32_t encodeOutCapacity;
    uint32_t *encodeRingDst;          /* {start, end} of the frame in the output ring; NULL for HEVC */
    uint32_t *encodeFeedbackBitsDst;
};

/*
 * Injectable backend seam connecting GarnetVADriver.bundle to Garnet's VCN5
 * Vulkan Video / garnet-vt core (or to a deterministic host test mock).
 * Returning non-zero on probe or open fails AVD_CreateAVDAccelerator closed.
 */
struct garnet_va_gva_backend {
    void *userCtx;
    bool (*probe)(void *userCtx,
                  uint32_t service,
                  struct garnet_gva_probe_state *outState,
                  uint32_t *outRendererId,
                  bool *outAllowEncode);
    int32_t (*open_device)(void *userCtx, uint32_t service, void **outDev);
    void (*close_device)(void *userCtx, void *dev);
    int32_t (*create_context)(void *userCtx,
                              void *dev,
                              const struct garnet_va_gva_context_desc *desc,
                              void **outCtx);
    void (*destroy_context)(void *userCtx, void *dev, void *ctx);
    int32_t (*submit_command)(void *userCtx,
                              void *dev,
                              const struct garnet_va_gva_submit_desc *desc,
                              uint64_t *outFence);
    int32_t (*query_fence)(void *userCtx,
                           void *dev,
                           uint64_t fence,
                           bool wait,
                           uint32_t *outStatus);
    void (*release_fence)(void *userCtx, void *dev, uint64_t fence);
    void (*notify_decode_failure)(void *userCtx,
                                  void *dev,
                                  enum garnet_avd_route route,
                                  const void *codecParams,
                                  const struct garnet_avd_command *chainedOutputCmd,
                                  uint32_t width,
                                  uint32_t height,
                                  uint32_t dstFourCC);
};

/* Geometry for writing neutral black into an NV12 (8-bit) or P010 (10-bit) surface. */
struct garnet_avd_black_fill_geometry {
    uint32_t width;
    uint32_t height;
    uint64_t planeOffset[2];
    uint32_t planePitch[2];
    uint64_t backingBytes;
    bool is10Bit;
    bool fullRange;
};

/*
 * Fill luma with black and chroma with neutral value across both planes.
 * 10-bit P010 samples are 16-bit MSB-aligned (code << 6): limited black luma
 * 64 -> 0x1000, full-range black luma 0, neutral chroma 512 -> 0x8000.
 */
static inline bool garnet_avd_fill_neutral_black(uint8_t *base,
                                                 const struct garnet_avd_black_fill_geometry *geom) {
    if (!base || !geom || geom->width == 0u || geom->height == 0u) return false;
    const uint64_t sampleBytes = geom->is10Bit ? 2ull : 1ull;
    const uint64_t lumaRowBytes = (uint64_t)geom->width * sampleBytes;
    const uint64_t chromaCols = (((uint64_t)geom->width + 1ull) >> 1) * 2ull;
    const uint64_t chromaRowBytes = chromaCols * sampleBytes;
    const uint64_t chromaHeight = ((uint64_t)geom->height + 1ull) >> 1;
    if ((uint64_t)geom->planePitch[0] < lumaRowBytes ||
        (uint64_t)geom->planePitch[1] < chromaRowBytes) return false;

    const uint64_t lumaSpan = (uint64_t)(geom->height - 1u) * (uint64_t)geom->planePitch[0] + lumaRowBytes;
    const uint64_t chromaSpan = (chromaHeight - 1ull) * (uint64_t)geom->planePitch[1] + chromaRowBytes;
    if (geom->planeOffset[0] > geom->backingBytes ||
        lumaSpan > geom->backingBytes - geom->planeOffset[0]) return false;
    if (geom->planeOffset[1] > geom->backingBytes ||
        chromaSpan > geom->backingBytes - geom->planeOffset[1]) return false;
    const uint64_t lumaEnd = geom->planeOffset[0] + lumaSpan;
    const uint64_t chromaEnd = geom->planeOffset[1] + chromaSpan;
    if (!(lumaEnd <= geom->planeOffset[1] || chromaEnd <= geom->planeOffset[0])) return false;

    if (!geom->is10Bit) {
        const uint8_t luma = geom->fullRange ? 0x00u : 0x10u;
        const uint8_t chroma = 0x80u;
        for (uint32_t row = 0u; row < geom->height; ++row) {
            memset(base + geom->planeOffset[0] + (uint64_t)row * geom->planePitch[0],
                   luma, (size_t)lumaRowBytes);
        }
        for (uint64_t row = 0u; row < chromaHeight; ++row) {
            memset(base + geom->planeOffset[1] + row * geom->planePitch[1],
                   chroma, (size_t)chromaRowBytes);
        }
        return true;
    }

    const uint16_t luma16 = geom->fullRange ? 0x0000u : 0x1000u;
    const uint8_t lumaBytes[2] = { (uint8_t)(luma16 & 0xffu), (uint8_t)(luma16 >> 8) };
    const uint8_t chromaBytes[2] = { 0x00u, 0x80u };
    for (uint32_t row = 0u; row < geom->height; ++row) {
        uint8_t *dst = base + geom->planeOffset[0] + (uint64_t)row * geom->planePitch[0];
        for (uint32_t x = 0u; x < geom->width; ++x) {
            dst[x * 2u] = lumaBytes[0];
            dst[x * 2u + 1u] = lumaBytes[1];
        }
    }
    for (uint64_t row = 0u; row < chromaHeight; ++row) {
        uint8_t *dst = base + geom->planeOffset[1] + row * geom->planePitch[1];
        for (uint64_t x = 0u; x < chromaCols; ++x) {
            dst[x * 2u] = chromaBytes[0];
            dst[x * 2u + 1u] = chromaBytes[1];
        }
    }
    return true;
}

/* Override the active backend (pass NULL to restore the platform default). */
void garnet_va_gva_set_backend(const struct garnet_va_gva_backend *backend);
#ifdef __APPLE__
struct garnet_va_gva_backend garnet_va_gva_apple_backend(void);
#endif

/* Bounded safe-read/write seams (vm_read_overwrite/vm_write on macOS, injectable hooks for tests). */
typedef bool (*garnet_avd_safe_read_fn)(void *userCtx,
                                        const void *src,
                                        void *dst,
                                        size_t len);
typedef bool (*garnet_avd_safe_write_fn)(void *userCtx,
                                         void *dst,
                                         const void *src,
                                         size_t len);
void garnet_va_gva_set_safe_read_hook(garnet_avd_safe_read_fn fn, void *userCtx);
void garnet_va_gva_set_safe_write_hook(garnet_avd_safe_write_fn fn, void *userCtx);
bool garnet_avd_safe_read(const void *src, void *dst, size_t len);
bool garnet_avd_safe_write(void *dst, const void *src, size_t len);
bool garnet_avd_safe_read_at(const void *base, size_t offset, void *dst, size_t len);
int32_t garnet_avd_safe_read_slice_table(const void *tablePtr,
                                         uint32_t sliceCount,
                                         size_t entryBytes,
                                         void *outBuf,
                                         size_t outCapBytes);

/* Explicit per-context buffer pool ownership helpers (keyed by mediaContext). */
int32_t garnet_avd_allocate_context_buffer_pool(struct garnet_avd_data_path *dp,
                                                void *mediaContext,
                                                struct garnet_avd_buffer_pool_alloc *io);
int32_t garnet_avd_free_context_buffer_pool(struct garnet_avd_data_path *dp,
                                            void *mediaContext,
                                            uint32_t poolType);

/* Exported AppleGVA vendor bundle entry points (resolved by PluginConnect). */
__attribute__((visibility("default")))
int32_t AVD_CreateAVDAccelerator(struct garnet_avd_accelerator **outAccelerator,
                                 const struct garnet_avd_create_input *createInput,
                                 struct garnet_avd_driver_capability *outCapability);

__attribute__((visibility("default")))
int32_t AVD_DestroyAVDAccelerator(struct garnet_avd_accelerator *accelerator);
