/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_texture.mm - Pure-native Objective-C++ MTLTexture,
 * MTLSamplerState, MTLDepthStencilState, IOSurface-backed texture sync, and
 * texture<->buffer / texture<->texture blit implementations.
 */
#import "gm_native_objc_texture.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_shell.h"
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "gm_native_hybrid_blit.h"
#include "gm_native_resource_sync_pure.h"
#include "gm_native_tex_usage_pure.h"
#include "gm_native_xr10_pure.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <string>

namespace {

static uint32_t query_iosurface_protection_options(IOSurfaceRef surface) {
    using Fn = uint32_t (*)(IOSurfaceRef);
    static Fn fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "IOSurfaceGetProtectionOptions"));
    return (fn && surface) ? fn(surface) : 0u;
}

static gm::native::TextureType to_surface_tex_type(gm::native::mtl::MtlTextureType t) {
    return static_cast<gm::native::TextureType>(static_cast<uint32_t>(t));
}

static gm::native::PixelFormat to_surface_pixel_format(uint32_t mtl_fmt) {
    return static_cast<gm::native::PixelFormat>(mtl_fmt);
}

static gm::native::NativeTextureDesc make_native_tex_desc(
    const gm::native::mtl::ValidatedTexDesc &v) {
    gm::native::NativeTextureDesc d;
    d.texture_type = to_surface_tex_type(v.texture_type);
    d.pixel_format = to_surface_pixel_format(v.pixel_format);
    d.width = v.width;
    d.height = v.height;
    d.depth = v.depth;
    d.mipmap_levels = v.mipmap_levels;
    d.array_length = v.array_length;
    d.sample_count = v.sample_count;
    d.linear = v.prefer_linear;
    static const char *const kNoDccEnv = std::getenv("GARNET_NATIVE_NO_DCC");
    d.allow_dcc = gm::native::mtl::native_tiled_texture_dcc_allowed(v, kNoDccEnv);
    d.storage_write = (v.usage & static_cast<uint64_t>(gm::native::mtl::MtlTextureUsage::ShaderWrite)) != 0ull;
    return d;
}

static uint32_t iosurface_fourcc_from_mtl_fmt(uint32_t mtl_fmt) {
    switch (mtl_fmt) {
    case 80u:
    case 81u:  return gm::native::kIosFourccBGRA;
    case 70u:
    case 71u:  return gm::native::kIosFourccRGBA;
    case 90u:  return gm::native::kIosFourccAB30;
    case 94u:  return gm::native::kIosFourccL10R;
    case 115u: return gm::native::kIosFourccRGhA;
    case 552u:
    case 553u: return gm::native::kIosFourccW40A;
    case 554u:
    case 555u: return gm::native::kIosFourccW30R;
    default:   return 0u;
    }
}

static void cpu_barrier_release() {
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void cpu_barrier_acquire() {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
}

/* A buffer-backed texture that the GPU cannot use in place has an aligned copy. XR10 rows are also
 * converted, because the copy is RGBA16Float. */
static void gm_copy_buffer_rows_to_shadow(const gm::native::mtl::ValidatedTexDesc &desc,
                                          const uint8_t *buffer, uint64_t bufferPitch,
                                          uint8_t *shadow, uint64_t shadowPitch) {
    const bool xr10 = gm::native::xr10::is_xr10_mtl_format(desc.pixel_format);
    for (uint64_t y = 0; y < desc.height; ++y) {
        const uint8_t *src = buffer + y * bufferPitch;
        uint8_t *dst = shadow + y * shadowPitch;
        if (xr10) gm::native::xr10::transcode_xr10_row_to_rgba16f(desc.pixel_format, src, dst, desc.width);
        else std::memcpy(dst, src, static_cast<size_t>(static_cast<uint64_t>(desc.width) * desc.bpe));
    }
}

static void gm_copy_shadow_rows_to_buffer(const gm::native::mtl::ValidatedTexDesc &desc,
                                          const uint8_t *shadow, uint64_t shadowPitch,
                                          uint8_t *buffer, uint64_t bufferPitch) {
    const bool xr10 = gm::native::xr10::is_xr10_mtl_format(desc.pixel_format);
    for (uint64_t y = 0; y < desc.height; ++y) {
        const uint8_t *src = shadow + y * shadowPitch;
        uint8_t *dst = buffer + y * bufferPitch;
        if (xr10) gm::native::xr10::transcode_rgba16f_row_to_xr10(desc.pixel_format, src, dst, desc.width);
        else std::memcpy(dst, src, static_cast<size_t>(static_cast<uint64_t>(desc.width) * desc.bpe));
    }
}

/* Metal's zero stride means tight packing, including 2D and 3D regions. Keep
 * this normalization at the ObjC boundary so both tiled and linear paths use
 * exactly the same pitch/slice arithmetic. */
static bool normalize_cpu_texture_strides(const gm::native::mtl::ValidatedTexDesc &desc,
                                          const MTLRegion &region,
                                          NSUInteger &bytesPerRow,
                                          NSUInteger &bytesPerImage) {
    const uint64_t bw = desc.blk_w ? desc.blk_w : 1u;
    const uint64_t bh = desc.blk_h ? desc.blk_h : 1u;
    const uint64_t callerBpe = gm::native::xr10::is_xr10_mtl_format(desc.pixel_format)
                                   ? gm::native::xr10::xr10_logical_bpe(desc.pixel_format)
                                   : std::max<uint64_t>(1u, desc.bpe);
    const uint64_t rowBlocks = (static_cast<uint64_t>(region.size.width) + bw - 1u) / bw;
    const uint64_t rows = (static_cast<uint64_t>(region.size.height) + bh - 1u) / bh;
    if (!rowBlocks || !rows || rowBlocks > UINT64_MAX / callerBpe) return false;
    const uint64_t minRow = rowBlocks * callerBpe;
    uint64_t row = bytesPerRow ? bytesPerRow : minRow;
    if (row < minRow) return false;
    if (rows > 1u && (rows - 1u) > (UINT64_MAX - minRow) / row) return false;
    const uint64_t tightImage = (rows - 1u) * row + minRow;
    const uint64_t image = bytesPerImage ? bytesPerImage : tightImage;
    const uint64_t maxNSUInteger = static_cast<uint64_t>(std::numeric_limits<NSUInteger>::max());
    if (image < tightImage || image > maxNSUInteger || row > maxNSUInteger) return false;
    bytesPerRow = static_cast<NSUInteger>(row);
    bytesPerImage = static_cast<NSUInteger>(image);
    return true;
}

static void gm_sync_hw_linear_layout(gm::native::mtl::LinearTexLayout &layout,
                                     const gm::native::mtl::ValidatedTexDesc &desc,
                                     const gm::native::NativeSurfaceLayout &surf) {
    if (!desc.prefer_linear || !surf.valid || !surf.is_linear || !surf.surf_slice_size ||
        layout.mips.empty() || (layout.mips.size() == 1u && desc.effective_slices == 1u && desc.depth == 1u)) {
        return;
    }
    std::vector<uint64_t> offsets(layout.mips.size());
    std::vector<uint32_t> pitches(layout.mips.size());
    for (uint32_t l = 0u; l < layout.mips.size(); ++l) surf.linear_level(l, offsets[l], pitches[l]);
    gm::native::mtl::apply_hw_linear_layout(layout, desc, offsets.data(), pitches.data(), surf.surf_slice_size);
}

static NSInteger status_code(gm::native::mtl::MtlStatus st) {
    switch (st) {
    case gm::native::mtl::MtlStatus::Unsupported:
        return 1;
    case gm::native::mtl::MtlStatus::InvalidArgument:
    case gm::native::mtl::MtlStatus::OutOfBounds:
    case gm::native::mtl::MtlStatus::Overlap:
        return 5;
    default:
        return 4;
    }
}

static bool selector60_bad_argument(bool call_ok, uint32_t status, const std::string &error) {
    if (status == 4u) return true;
    if (call_ok) return false;
    const size_t colon = error.rfind(':');
    if (colon == std::string::npos) return false;
    char *end = nullptr;
    const long rc = std::strtol(error.c_str() + colon + 1u, &end, 10);
    if (end == error.c_str() + colon + 1u) return false;
    return gm::native::ioaccel_sync_retryable_bad_argument(static_cast<int>(rc), status);
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeTexture
 * ------------------------------------------------------------------------- */

static thread_local const void *tSurfaceOwner;
static thread_local uint64_t tParentCopyRun;
SurfaceWriteOwner::SurfaceWriteOwner(const void *owner) : previous(tSurfaceOwner) { tSurfaceOwner = owner; }
SurfaceWriteOwner::~SurfaceWriteOwner() {
    tSurfaceOwner = previous;
    tParentCopyRun = 0ull;
}
void begin_parent_copy_run() {
    static std::atomic<uint64_t> runs{0ull};
    tParentCopyRun = runs.fetch_add(1ull, std::memory_order_relaxed) + 1ull;
}

@implementation GarnetNativeTexture {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeHeap *_parentHeap;
    GarnetNativeBuffer *_parentBuffer;
    NSUInteger _bufferOffset;
    NSUInteger _bufferBytesPerRow;
    uint64_t _heapHandle;
    NSUInteger _heapOffset;
    BOOL _aliasable;
    gm::native::NativeBuffer _bo;
    uint64_t _boOffset;
    BOOL _ownsBO;
    BOOL _isRepitchedShadow;
    BOOL _parentChangesAnnounced;            /* see gmExpectParentChangeNotices */
    std::atomic<bool> _parentChanged;
    std::mutex _repitchMu;
    std::condition_variable _repitchCV;
    uint32_t _repitchWrites;
    uint64_t _parentCopyRun; /* the run that copied last, 0 after a GPU write */
    gm::native::NativeBuffer _hizMetaBO;
    BOOL _ownsHiZMetaBO;
    BOOL _hizNeedsInit;
    gm::native::mtl::ValidatedTexDesc _desc;
    gm::native::mtl::LinearTexLayout _linearLayout;
    gm::native::NativeSurfaceLayout _surfaceLayout;
    gm::native::IoSurfaceImportPlan _iosPlan;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    uint32_t _iosBytesPerRow;
    BOOL _hasIoSurface;
    GarnetNativeTexture *_parentTexture;
    NSUInteger _rootLevel;
    NSUInteger _rootSlice;
    uint64_t _viewOffsetBytes;
    MTLTextureSwizzleChannels _swizzle;
    uint32_t _cachedSqImgRsrc[8];
    BOOL _hasCachedSqImgRsrc;
    BOOL _isIoAccelVram;
    std::shared_ptr<gm::native::NativeIoAccelVramEntry> _ioAccelBacking;
    std::shared_ptr<gm::native::IoAccelVramSurfaceState> _ioAccelState;
    std::shared_ptr<std::mutex> _ioAccelStateMu;
    BOOL _isIoSurfaceHostImport;
    std::shared_ptr<gm::native::NativeHostImportEntry> _hostImportBacking;
    std::shared_ptr<gm::native::HostImportSurfaceState> _iosHostImportState;
    std::shared_ptr<std::mutex> _iosHostImportMu;
    BOOL _isProtectedIoSurface;
    std::atomic<bool> _protectedNeedsGl2Inv;
    BOOL _reportsPrivate; /* private to the application, CPU-visible inside */
    /* CPU mirror of an IOSurface (root texture only). */
    std::mutex _iosMirrorMu;
    std::condition_variable _iosMirrorCV;
    const void *_iosMirrorOwner;   /* submission the pending writes belong to */
    uint32_t _iosMirrorWrites; /* GPU writes not copied to the surface yet */
    uint32_t _iosMirrorSeed;   /* surface seed the mirror matches */
    BOOL _iosMirrorSynced;
    BOOL _iosGpuWritten;       /* the surface has received GPU results from this texture */
    gm::native::NativePurgeableTracker _purgeableState;
    std::mutex _purgeableMu;
    std::shared_ptr<gm::native::mtl::SparseResource> _sparse; /* shared with views */
    std::mutex _pendingGpuWriteMu;
    std::vector<gm::native::PendingGpuTicket> _pendingGpuWrites;
}

struct IoAccelResImportInWire {
    uint32_t iosurface_id;
    uint32_t ioaccel_resource_id;
    uint32_t cur_seed;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t bpr;
    uint32_t reserved;
};
static_assert(sizeof(IoAccelResImportInWire) == 32u, "IoAccelResImportInWire must be 32 B");

struct IoAccelResImportOutWire {
    uint32_t bo_handle;
    uint32_t vram_pitch;
    uint64_t bo_size;
    uint64_t fence_export_token;
    uint64_t fence_value;
    uint32_t synced_seed;
    uint32_t status;
};
static_assert(sizeof(IoAccelResImportOutWire) == 40u, "IoAccelResImportOutWire must be 40 B");

struct IoAccelResSyncInWire {
    uint32_t op;
    uint32_t flags;
    uint32_t iosurface_id;
    uint32_t ioaccel_resource_id;
    uint32_t cur_seed;
    uint32_t syncobj_handle;
    uint64_t fence_export_token;
    uint64_t fence_value;
};
static_assert(sizeof(IoAccelResSyncInWire) == 40u, "IoAccelResSyncInWire must be 40 B");

struct IoAccelResSyncOutWire {
    uint64_t fence_export_token;
    uint64_t fence_value;
    uint32_t synced_seed;
    uint32_t flags;
    uint32_t status;
    uint32_t reserved;
};
static_assert(sizeof(IoAccelResSyncOutWire) == 32u, "IoAccelResSyncOutWire must be 32 B");

static uint64_t ioaccel_monotonic_now_ns() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static bool ioaccel_vram_cache_enabled_for_process() {
    static const bool enabled = gm::native::native_ioaccel_vram_cache_env_enabled(
        std::getenv("GARNET_NO_IOACCEL_VRAM_CACHE"));
    return enabled;
}

static NSUInteger anchor_ret_16(id, SEL) { return 16u; }
static NSUInteger anchor_ret_256(id, SEL) { return 256u; }
static NSUInteger anchor_ret_256_fmt(id, SEL, NSUInteger) { return 256u; }

static id _Nullable get_or_create_ioaccel_anchor_device(gm::native::mtl::GarnetDeviceCore &core) {
    std::lock_guard<std::mutex> lock(core.ioAccelAnchorMutex);
    if (core.ioAccelAnchorDevice || core.ioAccelAnchorTried) {
        return core.ioAccelAnchorDevice;
    }
    core.ioAccelAnchorTried = true;
    Class ioDevCls = NSClassFromString(@"MTLIOAccelDevice");
    if (!ioDevCls) {
        return nil;
    }
    static const char *kAnchorDevClassName = "GarnetPureNativeIoAccelAnchorDevice";
    Class devCls = objc_getClass(kAnchorDevClassName);
    if (!devCls) {
        devCls = objc_allocateClassPair(ioDevCls, kAnchorDevClassName, 0);
        if (!devCls) {
            return nil;
        }
        class_addMethod(devCls, sel_registerName("iosurfaceTextureAlignmentBytes"),
                        reinterpret_cast<IMP>(anchor_ret_16), "Q@:");
        class_addMethod(devCls, sel_registerName("iosurfaceReadOnlyTextureAlignmentBytes"),
                        reinterpret_cast<IMP>(anchor_ret_16), "Q@:");
        class_addMethod(devCls, sel_registerName("linearTextureAlignmentBytes"),
                        reinterpret_cast<IMP>(anchor_ret_256), "Q@:");
        class_addMethod(devCls, sel_registerName("deviceLinearTextureAlignmentBytes"),
                        reinterpret_cast<IMP>(anchor_ret_256), "Q@:");
        class_addMethod(devCls, sel_registerName("deviceLinearReadOnlyTextureAlignmentBytes"),
                        reinterpret_cast<IMP>(anchor_ret_256), "Q@:");
        class_addMethod(devCls, sel_registerName("minimumLinearTextureAlignmentForPixelFormat:"),
                        reinterpret_cast<IMP>(anchor_ret_256_fmt), "Q@:Q");
        class_addMethod(devCls, sel_registerName("minimumTextureBufferAlignmentForPixelFormat:"),
                        reinterpret_cast<IMP>(anchor_ret_256_fmt), "Q@:Q");
        objc_registerClassPair(devCls);
    }
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    if (!svc) {
        return nil;
    }
    SEL initPortSel = sel_registerName("initWithAcceleratorPort:");
    typedef id (*InitPortFn)(id, SEL, uint32_t);
    id devObj = ((InitPortFn)objc_msgSend)([devCls alloc], initPortSel, svc);
    IOObjectRelease(svc);
    SEL lazySel = sel_registerName("lazyInitialize");
    if (devObj && [devObj respondsToSelector:lazySel]) {
        ((void (*)(id, SEL))objc_msgSend)(devObj, lazySel);
    }
    core.ioAccelAnchorDevice = devObj;
    return core.ioAccelAnchorDevice;
}

static id _Nullable create_ioaccel_anchor_texture(id anchorDev,
                                                  MTLTextureDescriptor *td,
                                                  IOSurfaceRef surface,
                                                  NSUInteger plane,
                                                  uint32_t &outResId) {
    outResId = 0u;
    if (!anchorDev || !td || !surface) {
        return nil;
    }
    Class ioTexCls = NSClassFromString(@"MTLIOAccelTexture");
    if (!ioTexCls) {
        return nil;
    }
    SEL initSel = sel_registerName("initWithDevice:descriptor:iosurface:plane:field:args:argsSize:");
    if (![ioTexCls instancesRespondToSelector:initSel]) {
        return nil;
    }
    uint8_t args[256];
    std::memset(args, 0, sizeof(args));
    typedef id (*InitTexFn)(id, SEL, id, id, IOSurfaceRef, NSUInteger, uint32_t, void *, unsigned long long);
    id anchor = ((InitTexFn)objc_msgSend)(
        [ioTexCls alloc], initSel, anchorDev, td, surface, plane, 0u, args,
        static_cast<unsigned long long>(sizeof(args)));
    if (!anchor) {
        return nil;
    }
    SEL resIdSel = sel_registerName("resourceID");
    if (![anchor respondsToSelector:resIdSel]) {
        return nil;
    }
    typedef uint32_t (*ResIdFn)(id, SEL);
    const uint32_t rid = ((ResIdFn)objc_msgSend)(anchor, resIdSel);
    if (rid == 0u) {
        return nil;
    }
    outResId = rid;
    return anchor;
}

static inline MTLTextureSwizzleChannels gm_identity_swizzle() {
    return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                         MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
}

static inline bool gm_swizzle_valid(MTLTextureSwizzleChannels s) {
    return s.red <= MTLTextureSwizzleAlpha && s.green <= MTLTextureSwizzleAlpha &&
           s.blue <= MTLTextureSwizzleAlpha && s.alpha <= MTLTextureSwizzleAlpha;
}

static inline bool gm_swizzle_is_identity(MTLTextureSwizzleChannels s) {
    return s.red == MTLTextureSwizzleRed && s.green == MTLTextureSwizzleGreen &&
           s.blue == MTLTextureSwizzleBlue && s.alpha == MTLTextureSwizzleAlpha;
}

static inline uint32_t gm_pack_swizzle(MTLTextureSwizzleChannels s) {
    return static_cast<uint32_t>(s.red) |
           (static_cast<uint32_t>(s.green) << 8u) |
           (static_cast<uint32_t>(s.blue) << 16u) |
           (static_cast<uint32_t>(s.alpha) << 24u);
}

static inline MTLTextureSwizzle gm_compose_swizzle_ch(MTLTextureSwizzleChannels parent,
                                                      MTLTextureSwizzle view) {
    switch (view) {
    case MTLTextureSwizzleRed:   return parent.red;
    case MTLTextureSwizzleGreen: return parent.green;
    case MTLTextureSwizzleBlue:  return parent.blue;
    case MTLTextureSwizzleAlpha: return parent.alpha;
    default:                     return view;
    }
}

static inline MTLTextureSwizzleChannels gm_compose_swizzle(MTLTextureSwizzleChannels parent,
                                                           MTLTextureSwizzleChannels view) {
    return MTLTextureSwizzleChannelsMake(gm_compose_swizzle_ch(parent, view.red),
                                         gm_compose_swizzle_ch(parent, view.green),
                                         gm_compose_swizzle_ch(parent, view.blue),
                                         gm_compose_swizzle_ch(parent, view.alpha));
}

/* OpenCL channel orders: the shader also writes through the swizzle, as the inverse of reading. */
static inline bool gm_writes_swizzled(MTLTextureDescriptor *td) {
    const SEL sel = NSSelectorFromString(@"writeSwizzleEnabled");
    return [td respondsToSelector:sel] && ((BOOL (*)(id, SEL))objc_msgSend)(td, sel);
}

static inline bool gm_swizzle_allowed(MTLTextureSwizzleChannels s, uint64_t usage, bool write_swizzled,
                                      uint64_t texture_type) {
    if (!gm_swizzle_valid(s)) return false;
    if (gm_swizzle_is_identity(s)) return true;
    if (texture_type == MTLTextureTypeTextureBuffer) return false;
    if (write_swizzled) return (usage & MTLTextureUsageShaderRead) != 0;
    if (usage == MTLTextureUsageUnknown) return false;
    if (usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) return false;
    return true;
}

- (nullable instancetype)initCommonWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                     device:(GarnetDevice *)device
                                 descriptor:(id)descriptor
                                  iosurface:(nullable IOSurfaceRef)surface
                                      plane:(NSUInteger)plane
                                      error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newTextureWithDescriptor requires a valid MTLTextureDescriptor");
        }
        return nil;
    }

    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    in.width = static_cast<uint64_t>(td.width);
    in.height = static_cast<uint64_t>(td.height);
    in.depth = static_cast<uint64_t>(td.depth);
    in.mipmap_levels = static_cast<uint64_t>(td.mipmapLevelCount);
    in.array_length = static_cast<uint64_t>(td.arrayLength);
    in.sample_count = static_cast<uint64_t>(td.sampleCount);
    /* The contents travel through the surface's CPU mapping, so the mirror cannot live in private memory. */
    _reportsPrivate = surface && td.storageMode == MTLStorageModePrivate;
    in.storage_mode = static_cast<uint64_t>(_reportsPrivate ? MTLStorageModeShared : td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);
    in.iosurface_backed = (surface != nullptr);

    std::string err;
    const auto vst = gm::native::mtl::validate_texture_desc(in, core->memoryLimits.dedicated, _desc, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    static const bool kIsWsHostTex = gm::native::mtl::is_current_process_window_server();
    static const char *const kLinearHostTexEnv = std::getenv("GARNET_NATIVE_LINEAR_HOST_TEX");
    if (gm::native::mtl::native_host_texture_prefer_tiled(
            _desc, surface != nullptr, false, false, kIsWsHostTex, kLinearHostTexEnv)) {
        _desc.prefer_linear = false;
    }
    _swizzle = gm_identity_swizzle();
    if (@available(macOS 10.15, *)) {
        const MTLTextureSwizzleChannels reqSwz = td.swizzle;
        if (!gm_swizzle_allowed(reqSwz, in.usage, gm_writes_swizzled(td), in.texture_type)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"invalid or incompatible MTLTextureDescriptor.swizzle");
            }
            return nil;
        }
        _swizzle = reqSwz;
    }

    if (surface != nullptr) {
        const size_t planeCount = std::max<size_t>(1u, IOSurfaceGetPlaneCount(surface));
        if (plane >= planeCount) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(5, @"IOSurface plane index out of bounds");
            }
            return nil;
        }
        const uint32_t bpr = static_cast<uint32_t>(IOSurfaceGetBytesPerRowOfPlane(surface, plane));
        const size_t iosW = IOSurfaceGetWidthOfPlane(surface, plane);
        const size_t iosH = IOSurfaceGetHeightOfPlane(surface, plane);
        const size_t allocSize = IOSurfaceGetAllocSize(surface);
        const uint32_t surfPlaneBpe = static_cast<uint32_t>(IOSurfaceGetBytesPerElementOfPlane(surface, plane));
        const uint32_t iosBpe = gm::native::xr10::is_xr10_mtl_format(_desc.pixel_format)
                                    ? (surfPlaneBpe ? surfPlaneBpe : gm::native::xr10::xr10_logical_bpe(_desc.pixel_format))
                                    : _desc.bpe;
        if (iosW < _desc.width || iosH < _desc.height ||
            bpr < static_cast<uint64_t>(_desc.width) * iosBpe) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"IOSurface dimensions or bytesPerRow smaller than MTLTextureDescriptor");
            }
            return nil;
        }

        static const bool kIsWs = gm::native::mtl::is_current_process_window_server();
        static const bool kZeroCopyOn = gm::native::native_iosurface_zerocopy_ready(
            kIsWs, std::getenv(gm::native::kIosurfaceZeroCopyEnvVar));
        const bool isWs = kIsWs;
        const bool zeroCopyOn = kZeroCopyOn;
        gm::native::IoSurfaceDesc iosDesc;
        iosDesc.iosurface_id = IOSurfaceGetID(surface);
        const uint32_t fourcc = IOSurfaceGetPixelFormat(surface);
        iosDesc.fourcc = fourcc ? fourcc : iosurface_fourcc_from_mtl_fmt(_desc.pixel_format);
        iosDesc.mtl_format = to_surface_pixel_format(_desc.pixel_format);
        iosDesc.width = _desc.width;
        iosDesc.height = _desc.height;
        iosDesc.bytes_per_row = bpr;
        iosDesc.bytes_per_elem = iosBpe;
        iosDesc.plane_count = static_cast<uint32_t>(planeCount);
        iosDesc.plane_index = static_cast<uint32_t>(plane);
        iosDesc.mtl_usage = static_cast<uint32_t>(_desc.usage);
        iosDesc.alloc_size = static_cast<uint64_t>(allocSize);
        iosDesc.is_scanout = true;
        iosDesc.allow_tiled = zeroCopyOn;
        iosDesc.allow_dcc = zeroCopyOn;
        iosDesc.has_srgb_partner = gm::native::pixel_format_has_srgb_partner(iosDesc.mtl_format);
        iosDesc.prefer_dcc_128b = zeroCopyOn;
        iosDesc.enforce_displayable_fourcc = zeroCopyOn;
        iosDesc.protection_options = query_iosurface_protection_options(surface);
        iosDesc.is_windowserver = isWs;

        if (iosDesc.protection_options != 0u && !core->surfaceCtxReady) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"protected IOSurface import requires initialized surface context");
            }
            return nil;
        }
        if (core->surfaceCtxReady) {
            _iosPlan = gm::native::plan_iosurface_import(core->surfaceCtx, iosDesc);
            if (_iosPlan.path == gm::native::IoSurfaceBackingPath::Rejected) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        5, [NSString stringWithFormat:@"IOSurface import rejected: %s",
                                                      _iosPlan.diagnostic.c_str()]);
                }
                return nil;
            }
        }
        _iosBytesPerRow = bpr;
        _iosurfacePlane = plane;
        _iosurface = surface;
        CFRetain(_iosurface);
        _hasIoSurface = YES;

        /* WindowServer-only protected video IOSurface GPU-VM import (selector 62):
         * binds strictly to kernel IOMemoryDescriptor with zero CPU VA exposure and
         * NEVER calls IOSurfaceLock / IOSurfaceGetBaseAddress. Fails closed on error. */
        if (_iosPlan.path == gm::native::IoSurfaceBackingPath::ProtectedGpuOnly) {
            struct ProtectedIoSurfImportInWire {
                uint32_t iosurface_id;
                uint32_t plane_index;
                uint32_t width;
                uint32_t height;
                uint32_t bytes_per_row;
                uint32_t flags;
                uint64_t plane_offset;
                uint64_t plane_size;
            };
            struct ProtectedIoSurfImportOutWire {
                uint32_t bo_handle;
                uint32_t status;
                uint64_t bo_size;
                uint64_t plane_offset_in_bo;
                uint64_t alloc_size;
            };
            static_assert(sizeof(ProtectedIoSurfImportInWire) == 40u,
                          "ProtectedIoSurfImportInWire must match GarnetNativeABI.h");
            static_assert(sizeof(ProtectedIoSurfImportOutWire) == 32u,
                          "ProtectedIoSurfImportOutWire must match GarnetNativeABI.h");

            ProtectedIoSurfImportInWire inRec = {};
            inRec.iosurface_id = iosDesc.iosurface_id;
            inRec.plane_index = static_cast<uint32_t>(plane);
            inRec.width = iosDesc.width;
            inRec.height = iosDesc.height;
            inRec.bytes_per_row = iosDesc.bytes_per_row;
            inRec.flags = 0u;
            inRec.plane_offset = 0ull;
            inRec.plane_size = 0ull;

            ProtectedIoSurfImportOutWire outRec = {};
            size_t outSz = sizeof(outRec);
            std::string perr;
            bool kextOk = false;
            {
                std::lock_guard<std::mutex> runLock(core->runnerMutex);
                if (core->runner && core->runner->is_initialized()) {
                    kextOk = core->runner->call_kext_struct(
                        gm::native::kProtectedIosurfImportSelector,
                        &inRec, sizeof(inRec), &outRec, &outSz, perr);
                }
            }
            bool boHandleDisposed = false;
            bool protOk = false;
            gm::native::NativeBuffer protBo{};
            gm::native::NativeSurfaceLayout impLayout = _iosPlan.surface_layout;
            uint32_t linPitchPx = 0u;
            uint64_t linSliceBytes = 0ull;
            if (kextOk && outSz == sizeof(outRec) &&
                outRec.status == gm::native::kProtectedIosurfStatusOk &&
                outRec.bo_handle != 0u && outRec.bo_size != 0ull &&
                outRec.plane_offset_in_bo < outRec.bo_size &&
                (outRec.plane_offset_in_bo & 255ull) == 0ull &&
                gm::native::validate_ioaccel_vram_layout_bounds(
                    true, _desc.width, _desc.height, _desc.bpe, 0ull,
                    static_cast<uint32_t>(_iosBytesPerRow),
                    outRec.bo_size - outRec.plane_offset_in_bo,
                    &linPitchPx, &linSliceBytes) &&
                impLayout.set_linear_pitch(linPitchPx, linSliceBytes)) {
                impLayout.gfx12_dcc_enabled = false;
                impLayout.dcc_max_compressed_block_size = 0u;
                std::lock_guard<std::mutex> runLock(core->runnerMutex);
                if (core->runner && core->runner->is_initialized()) {
                    protOk = core->runner->import_ioaccel_vram_buffer(
                        outRec.bo_handle, outRec.bo_size, 4096ull,
                        false, protBo, perr, &boHandleDisposed);
                }
            }
            if (!protOk) {
                if (outRec.bo_handle != 0u && !boHandleDisposed) {
                    std::lock_guard<std::mutex> runLock(core->runnerMutex);
                    if (core->runner && core->runner->is_initialized()) {
                        core->runner->free_kext_bo_handle(outRec.bo_handle);
                    }
                }
                if (_iosurface) {
                    CFRelease(_iosurface);
                    _iosurface = nullptr;
                }
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        5, [NSString stringWithFormat:@"protected WindowServer IOSurface import failed (status=%u): %s",
                                                      outRec.status, perr.c_str()]);
                }
                return nil;
            }
            protBo.is_vram = false;
            protBo.is_ioaccel_vram = false;
            protBo.is_host_import = true;
            protBo.is_read_only = true;
            protBo.cpu = nullptr;
            _desc.prefer_linear = true;
            _surfaceLayout = impLayout;
            std::string lerr;
            (void)gm::native::mtl::compute_linear_texture_layout(
                _desc, gm::native::mtl::kGfx12LinearRowAlign, _linearLayout, lerr);
            if (!_linearLayout.mips.empty()) {
                _linearLayout.mips[0].pitch_bytes = static_cast<uint32_t>(_iosBytesPerRow);
                _linearLayout.mips[0].slice_bytes = linSliceBytes;
                _linearLayout.mips[0].total_bytes = linSliceBytes;
                _linearLayout.slice_stride_bytes = linSliceBytes;
                _linearLayout.total_bytes = linSliceBytes;
            }
            _bo = protBo;
            _boOffset = outRec.plane_offset_in_bo;
            _ownsBO = YES;
            _isProtectedIoSurface = YES;
            _protectedNeedsGl2Inv.store(true, std::memory_order_release);
            _core = std::move(core);
            _device = device;
            _framebufferOnly = NO;
            _label = nil;
            return self;
        }

        /* Pure-native ioaccel_vram zero-copy path. */
        if (zeroCopyOn && core->surfaceCtxReady &&
            _iosPlan.path == gm::native::IoSurfaceBackingPath::IoAccelVram &&
            iosDesc.iosurface_id != 0u &&
            gm::native::ioaccel_vram_plane_geometry_exact(
                static_cast<uint32_t>(_desc.width), static_cast<uint32_t>(_desc.height),
                static_cast<uint32_t>(iosW), static_cast<uint32_t>(iosH))) {
            const uint64_t nowNs = ioaccel_monotonic_now_ns();
            const bool wantStorage = (_desc.usage & gm::native::kMtlTexUsageShaderWrite) != 0u;
            const bool wantDcc = _iosPlan.dml.dcc_enabled;
            const uint32_t usageKey =
                gm::native::ioaccel_neg_usage_key(iosDesc.mtl_usage, wantStorage, wantDcc);
            gm::native::NativeIoAccelVramCacheKey cacheKey = {};
            cacheKey.iosurface_id = iosDesc.iosurface_id;
            cacheKey.plane = static_cast<uint32_t>(plane);
            cacheKey.width = iosDesc.width;
            cacheKey.height = iosDesc.height;
            cacheKey.stride_bytes = iosDesc.bytes_per_row;
            cacheKey.alloc_size = iosDesc.alloc_size;
            cacheKey.pixel_format = static_cast<uint32_t>(iosDesc.mtl_format);
            cacheKey.usage = iosDesc.mtl_usage;
            cacheKey.swizzle = gm_pack_swizzle(_swizzle) ^
                               (static_cast<uint32_t>(_iosPlan.dml.swizzle_mode) * 0x9e3779b9u);

            auto adopt_ioaccel_backing = [&](const std::shared_ptr<gm::native::NativeIoAccelVramEntry> &backing) {
                if (!backing || !backing->sync_state || !backing->sync_mutex ||
                    !backing->surface_layout || backing->buffer.gpu_va == 0ull ||
                    backing->surface_layout->total_size == 0ull) {
                    return false;
                }
                _ioAccelBacking = backing;
                _bo = backing->buffer;
                _boOffset = 0ull;
                _ownsBO = NO;
                _surfaceLayout = *backing->surface_layout;
                _desc.prefer_linear = _surfaceLayout.is_linear;
                const uint32_t linAlign = _desc.prefer_linear
                    ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
                std::string lerr;
                if (gm::native::mtl::compute_linear_texture_layout(
                        _desc, linAlign, _linearLayout, lerr) != gm::native::mtl::MtlStatus::Ok) {
                    _ioAccelBacking.reset();
                    return false;
                }
                if (_surfaceLayout.is_linear && !_linearLayout.mips.empty() &&
                    backing->linear_pitch_bytes != 0u && backing->linear_slice_bytes != 0ull) {
                    _linearLayout.mips[0].pitch_bytes = backing->linear_pitch_bytes;
                    _linearLayout.mips[0].slice_bytes = backing->linear_slice_bytes;
                    _linearLayout.mips[0].total_bytes = backing->linear_slice_bytes;
                    _linearLayout.slice_stride_bytes = backing->linear_slice_bytes;
                    _linearLayout.total_bytes = backing->linear_slice_bytes;
                }
                _isIoAccelVram = YES;
                _ioAccelState = backing->sync_state;
                _ioAccelStateMu = backing->sync_mutex;
                _core = core;
                _device = device;
                _framebufferOnly = NO;
                _label = nil;
                return true;
            };
            bool admitted = false;
            const bool cacheEnabled = ioaccel_vram_cache_enabled_for_process();
            std::call_once(core->ioAccelVramCacheInitOnce, [&]() {
                core->ioAccelVramCache.set_enabled(cacheEnabled);
                core->ioAccelVramCache.set_idle_limit(gm::native::surface_cache_idle_limit(isWs));
                core->ioAccelVramCache.set_cap_bytes(
                    gm::native::native_ioaccel_vram_cache_byte_cap_for_vram(
                        core->memoryLimits.dedicated, isWs));
            });
            const bool negHit = core->ioAccelNegCache.contains(
                iosDesc.iosurface_id, iosDesc.width, iosDesc.height, iosDesc.bytes_per_row,
                usageKey, nowNs);
            if (!negHit) {
                if (cacheEnabled) {
                    auto cached = core->ioAccelVramCache.lookup(cacheKey, nowNs);
                    if (adopt_ioaccel_backing(cached)) {
                        /* A cached ioaccel_vram BO may be reused by a new Metal texture
                         * wrapper after WindowServer has performed a partial IOSurface
                         * update.  The kernel seed handshake is authoritative for
                         * page-on, but it does not invalidate the texture cache lines
                         * already held by this GPU context when the seed is unchanged.
                         * Force one start-of-pass GL2 invalidation on each cache hit;
                         * this is a one-shot coherency fence, not a cache disable. */
                        if (cached->sync_state && cached->sync_mutex) {
                            std::lock_guard<std::mutex> stateLock(*cached->sync_mutex);
                            cached->sync_state->mark_cached_reuse_needs_gl2_inv();
                        }
                        return self;
                    }
                    admitted = core->ioAccelVramCache.can_admit(
                        cacheKey, _iosPlan.dml.min_bo_bytes);
                } else {
                    /* Kill-switch means uncached zero-copy: the texture-owned entry still
                     * supplies the same deferred BO/anchor lifetime and shared sync state. */
                    admitted = _iosPlan.dml.min_bo_bytes != 0ull;
                }
            }
            if (admitted) {
                id anchorDev = get_or_create_ioaccel_anchor_device(*core);
                uint32_t resId = 0u;
                id anchorTex = create_ioaccel_anchor_texture(anchorDev, td, surface, plane, resId);
                bool importedOk = false;
                uint32_t importStatusCode = 0u;
                if (anchorTex && resId != 0u) {
                    const uint32_t curSeed = IOSurfaceGetSeed(surface);
                    const bool expectCpu =
                        (curSeed != 0u) || ((_desc.usage & gm::native::kMtlTexUsageRenderTarget) == 0u);
                    IoAccelResImportInWire inRec = {};
                    inRec.iosurface_id = iosDesc.iosurface_id;
                    inRec.ioaccel_resource_id = resId;
                    inRec.cur_seed = curSeed;
                    inRec.flags = _iosPlan.kernel_import_flags |
                                  (expectCpu ? gm::native::kIoAccelImportExpectCpuContents : 0u);
                    inRec.width = iosDesc.width;
                    inRec.height = iosDesc.height;
                    inRec.bpr = iosDesc.bytes_per_row;
                    inRec.reserved = 0u;

                    IoAccelResImportOutWire outRec = {};
                    size_t outSz = sizeof(outRec);
                    std::string ierr;
                    gm::native::NativeBuffer importedBo{};
                    bool kextOk = false;
                    {
                        std::lock_guard<std::mutex> runLock(core->runnerMutex);
                        if (core->runner && core->runner->is_initialized()) {
                            kextOk = core->runner->call_kext_struct(
                                gm::native::kIoAccelResImportSelector,
                                &inRec, sizeof(inRec), &outRec, &outSz, ierr);
                        }
                    }
                    importStatusCode = outRec.status & gm::native::kIoAccelStatusCodeMask;
                    bool boHandleDisposed = false;
                    if (kextOk && outSz == sizeof(outRec) && outRec.bo_handle != 0u) {
                        gm::native::IoAccelVramSurfaceState st{};
                        st.iosurface_id = iosDesc.iosurface_id;
                        st.ioaccel_resource_id = resId;
                        const bool allowTiled =
                            (_iosPlan.kernel_import_flags & gm::native::kIoAccelImportAllowTiled64k2d) != 0u;
                        const bool allowDcc =
                            (_iosPlan.kernel_import_flags & gm::native::kIoAccelImportAllowDcc64k2d) != 0u;
                        if (st.apply_import_result(
                                outRec.status, outRec.synced_seed, allowTiled, allowDcc,
                                iosDesc.width, iosDesc.height, iosDesc.bytes_per_elem,
                                outRec.vram_pitch, outRec.bo_size)) {
                            gm::native::NativeTextureDesc impDesc = make_native_tex_desc(_desc);
                            impDesc.linear = (st.swizzle_mode == gm::native::kAddr3Linear);
                            impDesc.force_sw_64kb_2d = (st.swizzle_mode == gm::native::kAddr3_64KB_2D);
                            impDesc.allow_dcc = st.dcc_enabled;
                            impDesc.scanout = true;
                            gm::native::NativeSurfaceLayout impLayout{};
                            uint32_t linPitchPx = 0u;
                            uint64_t linSliceBytes = 0ull;
                            if (core->surfaceCtx.compute_layout(impDesc, impLayout, ierr) &&
                                gm::native::validate_ioaccel_vram_layout_bounds(
                                    impLayout.is_linear, _desc.width, _desc.height, _desc.bpe,
                                    impLayout.total_size, outRec.vram_pitch, outRec.bo_size,
                                    &linPitchPx, &linSliceBytes) &&
                                (!impLayout.is_linear ||
                                 impLayout.set_linear_pitch(linPitchPx, linSliceBytes))) {
                                impLayout.gfx12_dcc_enabled = st.dcc_enabled;
                                impLayout.dcc_max_compressed_block_size =
                                    st.dcc_enabled ? static_cast<uint32_t>(st.dcc_max_block) : 0u;
                                const uint64_t impAlign = std::max<uint64_t>(
                                    impLayout.alignment,
                                    impLayout.is_linear ? 4096ull : 65536ull);
                                bool boOk = false;
                                {
                                    std::lock_guard<std::mutex> runLock(core->runnerMutex);
                                    if (core->runner && core->runner->is_initialized()) {
                                        boOk = core->runner->import_ioaccel_vram_buffer(
                                            outRec.bo_handle, outRec.bo_size, impAlign,
                                            st.dcc_enabled, importedBo, ierr, &boHandleDisposed);
                                    }
                                }
                                if (boOk) {
                                    auto fresh = std::make_shared<gm::native::NativeIoAccelVramEntry>();
                                    fresh->key = cacheKey;
                                    fresh->buffer = importedBo;
                                    fresh->ioaccel_resource_id = resId;
                                    fresh->surface_layout =
                                        std::make_shared<gm::native::NativeSurfaceLayout>(impLayout);
                                    fresh->sync_state = std::make_shared<gm::native::IoAccelVramSurfaceState>(st);
                                    fresh->sync_mutex = std::make_shared<std::mutex>();
                                    fresh->byte_size = outRec.bo_size;
                                    fresh->linear_pitch_bytes = outRec.vram_pitch;
                                    fresh->linear_slice_bytes = linSliceBytes;
                                    gm::native::mtl::GarnetDeviceCore *rawCore = core.get();
                                    fresh->retire_callback = [rawCore](gm::native::NativeBuffer &bo) {
                                        if (rawCore) {
                                            gm::native::mtl::retire_or_defer_buffer(*rawCore, bo);
                                        } else {
                                            bo = {};
                                        }
                                    };
#if defined(__APPLE__)
                                    fresh->anchor_handle = (__bridge_retained void *)anchorTex;
                                    fresh->anchor_release = [](void *opaque) {
                                        if (opaque) CFRelease((CFTypeRef)opaque);
                                    };
#endif
                                    auto selected = cacheEnabled
                                        ? core->ioAccelVramCache.insert(cacheKey, fresh, nowNs)
                                        : fresh;
                                    if (selected && adopt_ioaccel_backing(selected)) {
                                        importedOk = true;
                                        return self;
                                    }
                                }
                            }
                        }
                        if (!importedOk && !boHandleDisposed) {
                            std::lock_guard<std::mutex> runLock(core->runnerMutex);
                            if (core->runner && core->runner->is_initialized()) {
                                core->runner->free_kext_bo_handle(outRec.bo_handle);
                            }
                        }
                    }
                }
                if (!importedOk) {
                    const uint64_t ttlNs =
                        (importStatusCode == 7u) ? gm::native::kIoAccelNegUnsupportedTtlNs
                                                 : gm::native::kIoAccelNegTransientTtlNs;
                    core->ioAccelNegCache.record(
                        iosDesc.iosurface_id, iosDesc.width, iosDesc.height, iosDesc.bytes_per_row,
                        usageKey, ttlNs, nowNs);
                }
            }
        }

        /* host_import NoCopy fallback for multi-plane or unaligned/rejected-from-ioaccel
         * IOSurfaces when not Rejected (e.g. ProtectedSurface), page-aligned, 256B/bpe aligned,
         * and <= 256 MiB. Uses transient kIOSurfaceLockReadOnly only while pinning pages.
         * The kernel maps read-only pages read-only for the GPU too, and a GPU write to one faults, so
         * gmIsReadOnly reports them. Other mappings stay writable: blits write textures whatever
         * their usage says. */
        if (zeroCopyOn && _hasIoSurface && _iosurface &&
            _iosPlan.path != gm::native::IoSurfaceBackingPath::Rejected &&
            (_iosPlan.path == gm::native::IoSurfaceBackingPath::HostImport ||
             gm::native::iosurface_host_import_allowed(
                 _iosPlan.path, static_cast<uint64_t>(allocSize),
                 static_cast<uint32_t>(bpr), _desc.bpe, 4096u))) {
            if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
                const uint32_t lockedSeed = IOSurfaceGetSeed(_iosurface);
                void *base = IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
                const size_t lockedAlloc = IOSurfaceGetAllocSize(_iosurface);
                const uintptr_t surfBase =
                    reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(_iosurface));
                const uintptr_t planeBase = reinterpret_cast<uintptr_t>(base);
                /* Also taken when the kernel refused the shared VRAM import above: without it the CPU
                 * copies the whole surface after every GPU write. */
                bool useHostImport = _iosPlan.path != gm::native::IoSurfaceBackingPath::CpuMirror;
                if (gm::native::is_planar_ycbcr_fourcc(iosDesc.fourcc)) {
                    const size_t planarCount = IOSurfaceGetPlaneCount(_iosurface);
                    const uintptr_t uvBase = planarCount > 1u
                        ? reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 1u))
                        : 0u;
                    const uint32_t yBpr = planarCount > 0u
                        ? static_cast<uint32_t>(IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0u))
                        : 0u;
                    const uint32_t uvBpr = planarCount > 1u
                        ? static_cast<uint32_t>(IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1u))
                        : 0u;
                    const uint64_t uvOffset = (surfBase != 0u && uvBase >= surfBase)
                        ? static_cast<uint64_t>(uvBase - surfBase) : 0ull;
                    const auto planar = (surfBase != 0u && uvBase != 0u && yBpr != 0u && uvBpr != 0u)
                        ? gm::native::plan_planar_ycbcr_iosurface(
                              core->surfaceCtx,
                              iosDesc.fourcc,
                              static_cast<uint32_t>(IOSurfaceGetWidthOfPlane(_iosurface, 0u)),
                              static_cast<uint32_t>(IOSurfaceGetHeightOfPlane(_iosurface, 0u)),
                              yBpr, uvBpr, uvOffset, static_cast<uint64_t>(lockedAlloc),
                              surfBase, uvBase)
                        : gm::native::PlanarYcbcrDescriptor{};
                    if (planar.valid) {
                        _iosPlan.path = planar.backing_path;
                        _iosPlan.linear_fallback = true;
                        useHostImport = planar.host_import_admitted;
                    } else {
                        /* Never hand an unknown/misaligned planar VA to GFX12. */
                        _iosPlan.path = gm::native::IoSurfaceBackingPath::CpuMirror;
                        _iosPlan.linear_fallback = true;
                        useHostImport = false;
                    }
                }
                const uint64_t rowBytes = static_cast<uint64_t>(_desc.width) * _desc.bpe;
                const uint64_t span =
                    (static_cast<uint64_t>(_desc.height - 1u) * _iosBytesPerRow) + rowBytes;
                size_t planeOff = 0u;
                uint32_t linPitchPx = 0u;
                uint64_t linSliceBytes = 0ull;
                bool hostOk = false;
                uint64_t hostBoOff = 0ull;
                gm::native::NativeBuffer hostBo{};
                gm::native::NativeSurfaceLayout impLayout{};
                void *importPtr = nullptr;
                uint64_t importBytes = 0ull;
                uint64_t planeAvailBytes = 0ull;
                std::shared_ptr<gm::native::NativeHostImportEntry> hostBacking;
                gm::native::NativeHostImportCacheKey hostKey = {};
                bool cacheEnabled = false;
                bool cacheableSurface = true;
                if (useHostImport && base &&
                    gm::native::iosurface_host_import_allowed(
                        _iosPlan.path, static_cast<uint64_t>(lockedAlloc),
                        static_cast<uint32_t>(_iosBytesPerRow), _desc.bpe, planeBase) &&
                    gm::native::iosurface_locked_plane_bounds_ok(
                        surfBase, planeBase, span, lockedAlloc, &planeOff)) {
                    importPtr = base;
                    importBytes =
                        static_cast<uint64_t>(lockedAlloc) - static_cast<uint64_t>(planeOff);
                    planeAvailBytes = importBytes;
                    hostBoOff = 0ull;
                } else if (useHostImport && base &&
                           gm::native::iosurface_planar_host_import_allowed(
                               _iosPlan.path, static_cast<uint64_t>(lockedAlloc),
                               static_cast<uint32_t>(_iosBytesPerRow), _desc.bpe,
                               surfBase, planeBase, span, &planeOff)) {
                    importPtr = reinterpret_cast<void *>(surfBase);
                    importBytes = static_cast<uint64_t>(lockedAlloc);
                    planeAvailBytes =
                        static_cast<uint64_t>(lockedAlloc) - static_cast<uint64_t>(planeOff);
                    hostBoOff = static_cast<uint64_t>(planeOff);
                }
                if (importPtr && importBytes > 0ull && planeAvailBytes >= span) {
                    std::string herr;
                    hostKey.iosurface_id = iosDesc.iosurface_id;
                    hostKey.plane = static_cast<uint32_t>(_iosurfacePlane);
                    hostKey.surf_base = surfBase;
                    hostKey.alloc_size = static_cast<uint64_t>(lockedAlloc);
                    hostKey.bytes_per_row = _iosBytesPerRow;
                    hostKey.plane_offset = static_cast<uint64_t>(planeOff);
                    hostKey.width = static_cast<uint32_t>(_desc.width);
                    hostKey.height = static_cast<uint32_t>(_desc.height);
                    hostKey.pixel_format = static_cast<uint32_t>(_desc.pixel_format);

                    cacheEnabled = gm::native::native_host_import_cache_env_enabled(
                        std::getenv("GARNET_NO_HOST_IMPORT_CACHE"));
                    core->hostImportCache.set_enabled(cacheEnabled);
                    core->hostImportCache.set_idle_limit(gm::native::surface_cache_idle_limit(isWs));
                    core->hostImportCache.set_cap_bytes(
                        gm::native::native_host_import_cache_byte_cap(isWs));
#if defined(__APPLE__)
                    uint32_t oldPurgeableState = 0u;
                    cacheableSurface = IOSurfaceSetPurgeable(
                        _iosurface, kIOSurfacePurgeableKeepCurrent, &oldPurgeableState) ==
                        kIOReturnSuccess && oldPurgeableState == kIOSurfacePurgeableNonVolatile;
#endif
                    if (cacheEnabled && cacheableSurface) {
                        hostBacking = core->hostImportCache.lookup(hostKey, ioaccel_monotonic_now_ns());
                        if (hostBacking && hostBacking->surface_layout &&
                            hostBacking->buffer.gpu_va != 0ull) {
                            hostBo = hostBacking->buffer;
                            hostBoOff = hostBacking->buffer_offset;
                            impLayout = *hostBacking->surface_layout;
                            linPitchPx = hostBacking->linear_pitch_bytes / std::max<uint32_t>(1u, _desc.bpe);
                            linSliceBytes = hostBacking->linear_slice_bytes;
                            hostOk = true;
                        } else {
                            hostBacking.reset();
                        }
                    }
                    bool layoutOk = gm::native::validate_ioaccel_vram_layout_bounds(
                        true, _desc.width, _desc.height, _desc.bpe, 0ull,
                        static_cast<uint32_t>(_iosBytesPerRow), planeAvailBytes,
                        &linPitchPx, &linSliceBytes);
                    if (!hostOk && layoutOk && core->surfaceCtxReady) {
                        gm::native::NativeTextureDesc impDesc = make_native_tex_desc(_desc);
                        impDesc.linear = true;
                        impDesc.force_sw_64kb_2d = false;
                        impDesc.allow_dcc = false;
                        impDesc.scanout = true;
                        layoutOk = core->surfaceCtx.compute_layout(impDesc, impLayout, herr) &&
                                   impLayout.set_linear_pitch(linPitchPx, linSliceBytes);
                        if (layoutOk) {
                            impLayout.gfx12_dcc_enabled = false;
                            impLayout.dcc_max_compressed_block_size = 0u;
                        }
                    }
                    if (!hostOk && layoutOk) {
                        std::lock_guard<std::mutex> runLock(core->runnerMutex);
                        if (core->runner && core->runner->is_initialized()) {
                            gm::native::HostVmRangeProps vmProps{};
                            hostOk = gm::native::mtl::probe_host_range_props(importPtr, importBytes, vmProps, herr) &&
                                     core->runner->import_host_buffer(
                                         importPtr, importBytes, vmProps.any_read_only, hostBo, herr);
                        }
                    }
                }
                /* Always release the transient read-only lock immediately after pinning pages. */
                IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
                if (hostOk) {
                    if (!hostBacking) {
                        auto fresh = std::make_shared<gm::native::NativeHostImportEntry>();
                        fresh->key = hostKey;
                        fresh->buffer = hostBo;
                        fresh->buffer_offset = hostBoOff;
                        fresh->byte_size = hostBo.size ? hostBo.size : importBytes;
                        fresh->locked_seed = lockedSeed;
                        fresh->surface_state =
                            std::make_shared<gm::native::HostImportSurfaceState>();
                        fresh->surface_state_mu = std::make_shared<std::mutex>();
                        fresh->surface_state->init_from_locked_seed(lockedSeed);
                        fresh->surface_layout =
                            std::make_shared<gm::native::NativeSurfaceLayout>(impLayout);
                        fresh->linear_pitch_bytes = static_cast<uint32_t>(
                            static_cast<uint64_t>(linPitchPx) * _desc.bpe);
                        fresh->linear_slice_bytes = linSliceBytes;
                        fresh->cacheable_surface = cacheableSurface;
                        gm::native::mtl::GarnetDeviceCore *rawCore = core.get();
                        fresh->retire_callback = [rawCore](gm::native::NativeBuffer &bo) {
                            if (rawCore) {
                                gm::native::mtl::retire_or_defer_buffer(*rawCore, bo);
                            } else {
                                bo = {};
                            }
                        };
#if defined(__APPLE__)
                        if (cacheEnabled && cacheableSurface) {
                            fresh->surface_ref = (void *)_iosurface;
                            CFRetain(_iosurface);
                            fresh->surface_release = [](void *opaque) {
                                if (opaque) CFRelease((CFTypeRef)opaque);
                            };
                        }
#endif
                        hostBacking = (cacheEnabled && cacheableSurface)
                            ? core->hostImportCache.insert(hostKey, fresh, ioaccel_monotonic_now_ns())
                            : fresh;
                        if (!hostBacking)
                            hostBacking = fresh;
                    }
                    _desc.prefer_linear = true;
                    _surfaceLayout = impLayout;
                    std::string lerr;
                    (void)gm::native::mtl::compute_linear_texture_layout(
                        _desc, gm::native::mtl::kGfx12LinearRowAlign, _linearLayout, lerr);
                    if (!_linearLayout.mips.empty()) {
                        _linearLayout.mips[0].pitch_bytes = static_cast<uint32_t>(_iosBytesPerRow);
                        _linearLayout.mips[0].slice_bytes = linSliceBytes;
                        _linearLayout.mips[0].total_bytes = linSliceBytes;
                        _linearLayout.slice_stride_bytes = linSliceBytes;
                        _linearLayout.total_bytes = linSliceBytes;
                    }
                    _hostImportBacking = hostBacking;
                    _bo = hostBacking->buffer;
                    _boOffset = hostBacking->buffer_offset;
                    _ownsBO = NO;
                    _isIoSurfaceHostImport = YES;
                    _iosHostImportState = hostBacking->surface_state;
                    _iosHostImportMu = hostBacking->surface_state_mu;
                    if (!_iosHostImportState || !_iosHostImportMu) {
                        _iosHostImportState = std::make_shared<gm::native::HostImportSurfaceState>();
                        _iosHostImportMu = std::make_shared<std::mutex>();
                        _iosHostImportState->init_from_locked_seed(lockedSeed);
                    }
                    _core = std::move(core);
                    _device = device;
                    _framebufferOnly = NO;
                    _label = nil;
                    return self;
                }
            }
        }
    }

    /* Compute linear layout matching GFX12 CB/SDMA 256B row alignment. */
    const uint32_t rowAlign = _desc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
    const auto lst = gm::native::mtl::compute_linear_texture_layout(_desc, rowAlign, _linearLayout, err);
    if (lst != gm::native::mtl::MtlStatus::Ok) {
        if (_iosurface) {
            CFRelease(_iosurface);
            _iosurface = nullptr;
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(lst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    /* Compute authoritative GFX12 ac_surface layout via Mesa libaddrlib when available. */
    const gm::native::NativeTextureDesc surfDesc = make_native_tex_desc(_desc);
    if (core->surfaceCtxReady && _desc.texture_type != gm::native::mtl::MtlTextureType::TexBuffer) {
        if (!core->surfaceCtx.compute_layout(surfDesc, _surfaceLayout, err)) {
            if (_iosurface) {
                CFRelease(_iosurface);
                _iosurface = nullptr;
            }
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"ac_compute_surface failed: %s", err.c_str()]);
            }
            return nil;
        }
        /* Keep linear layout pitch synchronized with Mesa surf_pitch (in pixels) when linear. */
        if (_desc.prefer_linear && _surfaceLayout.is_linear && _surfaceLayout.surf_pitch > 0u &&
            _desc.mipmap_levels == 1u && _desc.effective_slices == 1u && _desc.depth == 1u) {
            const uint32_t mesaPitchBytes = _surfaceLayout.surf_pitch * _desc.bpe;
            if (mesaPitchBytes >= _linearLayout.mips[0].pitch_bytes) {
                _linearLayout.mips[0].pitch_bytes = mesaPitchBytes;
                _linearLayout.mips[0].slice_bytes =
                    static_cast<uint64_t>(mesaPitchBytes) * _linearLayout.mips[0].height;
                _linearLayout.mips[0].total_bytes = _linearLayout.mips[0].slice_bytes;
                _linearLayout.slice_stride_bytes = _linearLayout.mips[0].total_bytes;
                _linearLayout.total_bytes = _linearLayout.mips[0].total_bytes;
            }
        }
        gm_sync_hw_linear_layout(_linearLayout, _desc, _surfaceLayout);
    }

    uint64_t allocBytes = _linearLayout.total_bytes;
    if (_surfaceLayout.valid && _surfaceLayout.total_size > allocBytes) {
        allocBytes = _surfaceLayout.total_size;
    }
    allocBytes = std::max<uint64_t>(allocBytes, 4096ull);
    static const bool kIsWs = gm::native::mtl::is_current_process_window_server();
    static const bool kAllowSharedVram = gm::native::mtl::shared_vram_env_enabled(
        std::getenv("GARNET_SHARED_VRAM"), std::getenv("GARNET_MLX_VRAM_RESIDENCY"));
    const bool isFullBar = (core->barInfo.bar_class == gm::native::BarClass::FullBar);
    const bool isPrivate = (_desc.storage_mode == gm::native::mtl::MtlStorageMode::Private ||
                            _desc.storage_mode == gm::native::mtl::MtlStorageMode::Memoryless);
    const bool usePrivateVramAlloc = isPrivate || (!_desc.prefer_linear && !_hasIoSurface);
    const bool isSharedDefault =
        (_desc.storage_mode == gm::native::mtl::MtlStorageMode::Shared &&
         _desc.cpu_cache == gm::native::mtl::MtlCpuCacheMode::DefaultCache);
    /* Non-ioaccel_vram IOSurface linear mirrors stay in GTT; non-WS >= 64 KiB Shared(DefaultCache)
     * textures on Full-BAR prefer CPU-visible VRAM while WS / Small-BAR / < 64 KiB stay in GTT. */
    const bool preferVram =
        !_hasIoSurface &&
        (usePrivateVramAlloc ||
         (isSharedDefault
              ? gm::native::mtl::shared_default_prefers_vram(
                    allocBytes, isFullBar, kIsWs, kAllowSharedVram)
              : isFullBar));

    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (_iosurface) {
                CFRelease(_iosurface);
                _iosurface = nullptr;
            }
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        const uint64_t texAlign =
            _surfaceLayout.valid
                ? std::max<uint64_t>(_surfaceLayout.alignment,
                                     _surfaceLayout.is_linear ? 4096ull : 65536ull)
                : (_desc.prefer_linear ? 4096ull : 65536ull);
        bool ok = false;
        if (usePrivateVramAlloc) {
            const bool devDcc = core->runner->device_has_gfx12_dcc();
            const gm::native::PrivateTextureDccPlan dccPlan = gm::native::plan_private_texture_dcc_alloc(
                true, _desc.prefer_linear,
                _surfaceLayout.valid && _surfaceLayout.gfx12_dcc_enabled,
                devDcc, false, allocBytes, texAlign);
            ok = core->runner->alloc_private_buffer_aligned(
                dccPlan.alloc_size, dccPlan.alignment, _bo, err, dccPlan.allow_dcc);
        } else {
            ok = core->runner->alloc_buffer_aligned(allocBytes, preferVram, texAlign, _bo, err);
        }
        if (ok && (!usePrivateVramAlloc || !_bo.has_gfx12_dcc) && _surfaceLayout.valid) {
            _surfaceLayout.gfx12_dcc_enabled = false;
            _surfaceLayout.dcc_max_compressed_block_size = 0u;
        }
        if (!ok) {
            if (_iosurface) {
                CFRelease(_iosurface);
                _iosurface = nullptr;
            }
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"texture backing alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
        core->runner->count_client_resource(_bo);
        {
            auto &rc = gm::native::mtl::NativeResProfileCounters::instance();
            if (!_bo.is_vram) rc.tex_gtt.fetch_add(1ull, std::memory_order_relaxed);
            else if (_desc.prefer_linear) rc.tex_vram_linear.fetch_add(1ull, std::memory_order_relaxed);
            else rc.tex_vram_tiled.fetch_add(1ull, std::memory_order_relaxed);
            if (_surfaceLayout.valid && _surfaceLayout.gfx12_dcc_enabled)
                rc.tex_dcc.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    _ownsBO = YES;
    _hizNeedsInit = YES;
    if (_surfaceLayout.valid && _surfaceLayout.has_hiz && _surfaceLayout.hiz_size > 0u) {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (core->runner && core->runner->is_initialized()) {
            std::string hizErr;
            if (core->runner->alloc_buffer_aligned(4096ull, false, 4096ull, _hizMetaBO, hizErr) &&
                _hizMetaBO.cpu) {
                *static_cast<uint32_t *>(_hizMetaBO.cpu) = 0u;
                cpu_barrier_release();
                _ownsHiZMetaBO = YES;
            }
        }
        gm_sync_hw_linear_layout(_linearLayout, _desc, _surfaceLayout);
    }
    _core = std::move(core);
    if (!usePrivateVramAlloc && _core) {
        _core->gl2CpuWaitEpoch.fetch_add(1ull, std::memory_order_release);
        _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    }
    _device = device;
    _framebufferOnly = NO;
    _label = nil;

    if (_hasIoSurface && _bo.cpu) {
        /* Initial snapshot from caller-populated IOSurface contents. */
        [self gmSyncFromIoSurfaceWithError:nil];
    }
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initCommonWithCore:std::move(core)
                             device:device
                         descriptor:descriptor
                          iosurface:nullptr
                              plane:0
                              error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                            iosurface:(IOSurfaceRef)surface
                                plane:(NSUInteger)plane
                                error:(NSError * _Nullable * _Nullable)error {
    if (!surface) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"IOSurfaceRef must not be nil");
        }
        return nil;
    }
    return [self initCommonWithCore:std::move(core)
                             device:device
                         descriptor:descriptor
                          iosurface:surface
                              plane:plane
                              error:error];
}

/* Storage is a sparse VA range: nothing is backed until a mapping command names it. */
- (nullable instancetype)initSparseWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                     device:(GarnetDevice *)device
                                 descriptor:(MTLTextureDescriptor *)td
                                       heap:(nullable GarnetNativeHeap *)heap
                                   pageSize:(NSUInteger)pageSize
                                      error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    const auto fail = [&](NSInteger code, const std::string &why) {
        NSLog(@"GarnetNative: sparse texture rejected: %s", why.c_str());
        if (error) *error = gm::native::mtl::make_native_objc_error(code, @(why.c_str()));
        return nil;
    };
    if (!core || td.storageMode != MTLStorageModePrivate) return fail(5, "sparse textures use Private storage");
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    in.width = td.width;
    in.height = td.height;
    in.depth = td.depth;
    in.mipmap_levels = td.mipmapLevelCount;
    in.array_length = td.arrayLength;
    in.sample_count = td.sampleCount;
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);
    std::string err;
    const auto vst = gm::native::mtl::validate_texture_desc(in, UINT64_MAX, _desc, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) return fail(status_code(vst), err);
    _swizzle = gm_identity_swizzle();
    if (@available(macOS 10.15, *)) {
        if (!gm_swizzle_allowed(td.swizzle, in.usage, false, in.texture_type))
            return fail(5, "invalid or incompatible swizzle");
        _swizzle = td.swizzle;
    }
    const uint32_t rowAlign = _desc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
    if (gm::native::mtl::compute_linear_texture_layout(_desc, rowAlign, _linearLayout, err) !=
        gm::native::mtl::MtlStatus::Ok)
        return fail(5, err);
    _sparse = gm::native::mtl::make_sparse_texture(core, make_native_tex_desc(_desc), _desc.effective_slices,
                                                   gm::native::mtl::sparse_page_bytes(pageSize),
                                                   _surfaceLayout, err);
    if (!_sparse) return fail(5, err);
    _core = std::move(core);
    _device = device;
    _parentHeap = heap;
    _bo = {};
    _bo.gpu_va = _sparse->pages.va_base();
    _bo.size = _sparse->pages.geometry().va_bytes;
    _ownsBO = NO;
    return self;
}

- (std::shared_ptr<gm::native::mtl::SparseResource>)gmSparse { return _sparse; }
- (BOOL)isSparse { return _sparse ? YES : NO; }
- (NSUInteger)firstMipmapInTail { return _sparse ? _sparse->first_tail() : 0u; }
- (NSUInteger)tailSizeInBytes { return _sparse ? static_cast<NSUInteger>(_sparse->tail_bytes()) : 0u; }

/* Copies the raw bytes of one mapped tile (the whole mip tail for a tail level). */
- (BOOL)gmTransferPageAtLevel:(NSUInteger)level x:(NSUInteger)x y:(NSUInteger)y
                       buffer:(GarnetNativeBuffer *)buffer upload:(BOOL)upload {
    if (!_sparse || ![buffer isKindOfClass:GarnetNativeBuffer.class] || buffer.device != _device)
        return NO;
    std::lock_guard<std::mutex> lock(_sparse->mutex);
    const auto &g = _sparse->pages.geometry();
    uint32_t tile = 0;
    if (!g.tile(static_cast<uint32_t>(level), 0, static_cast<uint32_t>(x), static_cast<uint32_t>(y), 0, tile) ||
        !_sparse->pages.binding(tile) || buffer.length < uint64_t{g.heap_tiles(tile)} * g.page_bytes)
        return NO;
    std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> copies;
    for (uint32_t i = g.first[tile]; i < g.first[tile + 1]; ++i) {
        const uint64_t va = _bo.gpu_va + uint64_t{g.pages[i]} * 4096u;
        const uint64_t other = [buffer gmBaseGpuVA] + uint64_t{i - g.first[tile]} * 4096u;
        copies.push_back({upload ? other : va, upload ? va : other, 4096u});
    }
    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
    auto result = _core->runner->run_sdma_copies(copies, 10000000000ull);
    if (result.ok && _core) _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    return result.ok ? YES : NO;
}

- (nullable instancetype)initViewFromParent:(GarnetNativeTexture *)parent
                                  viewDesc:(const gm::native::mtl::ValidatedTexDesc &)vdesc
                                levelStart:(NSUInteger)levelStart
                                sliceStart:(NSUInteger)sliceStart
                                   swizzle:(MTLTextureSwizzleChannels)swizzle {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = parent->_core;
    _device = parent.device;
    _parentTexture = parent;
    _rootLevel = levelStart;
    _rootSlice = sliceStart;
    _parentHeap = parent->_parentHeap;
    _heapHandle = parent->_heapHandle;
    _heapOffset = parent->_heapOffset;
    _desc = vdesc;
    _swizzle = swizzle;
    _bo = parent->_bo;
    _boOffset = parent->_boOffset;
    _ownsBO = NO;
    _parentBuffer = parent->_parentBuffer;
    _bufferOffset = parent->_bufferOffset;
    _bufferBytesPerRow = parent->_bufferBytesPerRow;
    _surfaceLayout = parent->_surfaceLayout;
    _sparse = parent->_sparse;
    _iosurface = parent->_iosurface;
    if (_iosurface) {
        CFRetain(_iosurface);
    }
    _iosurfacePlane = parent->_iosurfacePlane;
    _iosBytesPerRow = parent->_iosBytesPerRow;
    _hasIoSurface = parent->_hasIoSurface;
    _isProtectedIoSurface = parent->_isProtectedIoSurface;

    /* A view keeps the parent's level placement; only the first slice moves its base. */
    const auto &pl = parent->_linearLayout;
    const NSUInteger firstMip = levelStart - parent->_rootLevel; /* the parent's list starts at its own level */
    if (firstMip + vdesc.mipmap_levels <= pl.mips.size()) {
        _linearLayout.mips.assign(pl.mips.begin() + firstMip,
                                  pl.mips.begin() + firstMip + vdesc.mipmap_levels);
        _linearLayout.slice_stride_bytes = pl.slice_stride_bytes;
        _linearLayout.effective_slices = vdesc.effective_slices;
        _linearLayout.total_bytes = pl.slice_stride_bytes * std::max(vdesc.effective_slices, vdesc.depth);
        /* Tiled slices are selected by the descriptor, not by moving the base. */
        if (!_surfaceLayout.valid || _surfaceLayout.is_linear)
            _viewOffsetBytes = static_cast<uint64_t>(sliceStart) * pl.slice_stride_bytes;
    }
    return self;
}

- (nullable instancetype)initWithHeap:(GarnetNativeHeap *)heap
                                 core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                   bo:(const gm::native::NativeBuffer &)subBO
                               offset:(NSUInteger)offset
                           heapHandle:(uint64_t)heapHandle
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!heap || !core || !descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]] ||
        subBO.gpu_va == 0ull || heapHandle == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid heap texture init arguments");
        }
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    in.width = static_cast<uint64_t>(td.width);
    in.height = static_cast<uint64_t>(td.height);
    in.depth = static_cast<uint64_t>(td.depth);
    in.mipmap_levels = static_cast<uint64_t>(td.mipmapLevelCount);
    in.array_length = static_cast<uint64_t>(td.arrayLength);
    in.sample_count = static_cast<uint64_t>(td.sampleCount);
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);
    in.iosurface_backed = false;

    std::string err;
    const auto vst = gm::native::mtl::validate_texture_desc(in, core->memoryLimits.dedicated, _desc, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    _swizzle = gm_identity_swizzle();
    if (@available(macOS 10.15, *)) {
        const MTLTextureSwizzleChannels reqSwz = td.swizzle;
        if (!gm_swizzle_allowed(reqSwz, in.usage, gm_writes_swizzled(td), in.texture_type)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"invalid or incompatible MTLTextureDescriptor.swizzle");
            }
            return nil;
        }
        _swizzle = reqSwz;
    }
    const uint32_t rowAlign = _desc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
    if (gm::native::mtl::compute_linear_texture_layout(_desc, rowAlign, _linearLayout, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    if (core->surfaceCtxReady && _desc.texture_type != gm::native::mtl::MtlTextureType::TexBuffer) {
        gm::native::NativeTextureDesc surfDesc = make_native_tex_desc(_desc);
        /* Mixed MTLHeap sub-allocations share one backing BO without per-range PTE.DCC. */
        surfDesc.allow_dcc = false;
        if (!core->surfaceCtx.compute_layout(surfDesc, _surfaceLayout, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"ac_compute_surface failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (_desc.prefer_linear && _surfaceLayout.is_linear && _surfaceLayout.surf_pitch > 0u &&
            _desc.mipmap_levels == 1u && _desc.effective_slices == 1u && _desc.depth == 1u) {
            const uint32_t mesaPitchBytes = _surfaceLayout.surf_pitch * _desc.bpe;
            if (mesaPitchBytes >= _linearLayout.mips[0].pitch_bytes) {
                _linearLayout.mips[0].pitch_bytes = mesaPitchBytes;
                _linearLayout.mips[0].slice_bytes =
                    static_cast<uint64_t>(mesaPitchBytes) * _linearLayout.mips[0].height;
                _linearLayout.mips[0].total_bytes = _linearLayout.mips[0].slice_bytes;
                _linearLayout.slice_stride_bytes = _linearLayout.mips[0].total_bytes;
                _linearLayout.total_bytes = _linearLayout.mips[0].total_bytes;
            }
        }
        gm_sync_hw_linear_layout(_linearLayout, _desc, _surfaceLayout);
        _surfaceLayout.gfx12_dcc_enabled = false;
        _surfaceLayout.dcc_max_compressed_block_size = 0u;
    }

    _core = std::move(core);
    _device = device;
    _parentHeap = heap;
    _heapHandle = heapHandle;
    _heapOffset = offset;
    _aliasable = NO;
    _bo = subBO;
    _ownsBO = NO;
    _framebufferOnly = NO;
    _label = nil;
    _swizzle = gm_identity_swizzle();
    if (@available(macOS 10.15, *)) {
        const MTLTextureSwizzleChannels reqSwz = td.swizzle;
        if (!gm_swizzle_allowed(reqSwz, in.usage, gm_writes_swizzled(td), in.texture_type)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"invalid or incompatible heap MTLTextureDescriptor.swizzle");
            }
            return nil;
        }
        _swizzle = reqSwz;
    }
    return self;
}

- (nullable instancetype)initWithBuffer:(GarnetNativeBuffer *)buffer
                                   core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                 device:(GarnetDevice *)device
                             descriptor:(id)descriptor
                                     bo:(const gm::native::NativeBuffer &)subBO
                                 offset:(NSUInteger)offset
                            bytesPerRow:(NSUInteger)bytesPerRow
                                  error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    /* newTextureWithDescriptor:offset:bytesPerRow: has no error argument; the reason goes to the log. */
    NSError *__autoreleasing unreported = nil;
    if (!error) error = &unreported;
    if (!buffer || !core || !descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]] ||
        subBO.gpu_va == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid buffer texture init arguments");
        }
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    /* The GPU has no XR10 format: such a texture is an RGBA16Float copy, converted row by row by the
     * CPU, so the buffer needs CPU memory. */
    const bool xr10 = gm::native::xr10::is_xr10_mtl_format(in.pixel_format);
    if (xr10 && !subBO.cpu) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"XR10 texture over a buffer without CPU memory");
        }
        return nil;
    }
    in.width = static_cast<uint64_t>(td.width);
    in.height = static_cast<uint64_t>(td.height);
    in.depth = static_cast<uint64_t>(td.depth);
    in.mipmap_levels = static_cast<uint64_t>(td.mipmapLevelCount);
    in.array_length = static_cast<uint64_t>(td.arrayLength);
    in.sample_count = static_cast<uint64_t>(td.sampleCount);
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);
    in.iosurface_backed = false;

    _swizzle = gm_identity_swizzle();
    if (@available(macOS 10.15, *)) {
        const MTLTextureSwizzleChannels reqSwz = td.swizzle;
        if (!gm_swizzle_allowed(reqSwz, in.usage, gm_writes_swizzled(td), in.texture_type)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithFormat:@"incompatible buffer texture swizzle 0x%08x, format %u, usage 0x%llx",
                                                  gm_pack_swizzle(reqSwz), in.pixel_format, in.usage]);
            }
            return nil;
        }
        _swizzle = reqSwz;
    }
    const bool texelBuffer = in.texture_type == static_cast<uint64_t>(MTLTextureTypeTextureBuffer);
    /* Core Animation asks for mip levels here. It must get nil: only then does it make a texture of its
     * own and fill the levels; it would draw an empty layer from a texture whose levels nobody filled. */
    std::string err;
    const auto vst = gm::native::mtl::validate_texture_desc(in, core->memoryLimits.dedicated, _desc, err);
    if (vst != gm::native::mtl::MtlStatus::Ok ||
        (_desc.texture_type != gm::native::mtl::MtlTextureType::Tex2D && !texelBuffer) ||
        _desc.mipmap_levels != 1u || _desc.array_length != 1u || _desc.bpe == 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"buffer texture format %u, type %llu, %llu levels: %s", in.pixel_format,
                                              in.texture_type, in.mipmap_levels,
                                              err.empty() ? "requires a 2D single-mip descriptor" : err.c_str()]);
        }
        return nil;
    }
    const uint32_t bufferBpe = xr10 ? gm::native::xr10::xr10_logical_bpe(in.pixel_format) : _desc.bpe;
    const uint64_t minRow = static_cast<uint64_t>(_desc.width) * bufferBpe;
    if (texelBuffer && !bytesPerRow) bytesPerRow = minRow;
    if (bytesPerRow < minRow || (bytesPerRow % bufferBpe) != 0u || _desc.height == 0u ||
        (xr10 && texelBuffer)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid buffer texture bytesPerRow");
        }
        return nil;
    }
    const bool needsRepitch = xr10 || gm::native::buffer_texture_needs_shadow_repitch(
        texelBuffer, subBO.gpu_va, static_cast<uint64_t>(offset), static_cast<uint64_t>(bytesPerRow));
    const uint64_t shadowRow = xr10 ? static_cast<uint64_t>(_desc.width) * _desc.bpe : bytesPerRow;
    const uint64_t effectiveBpr =
        needsRepitch ? ((shadowRow + 255ull) & ~255ull) : bytesPerRow;
    const uint64_t rowCount = static_cast<uint64_t>(_desc.height);
    if (effectiveBpr > UINT32_MAX || effectiveBpr < shadowRow ||
        rowCount - 1u > (UINT64_MAX - minRow) / bytesPerRow ||
        rowCount > UINT64_MAX / effectiveBpr) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"buffer texture size overflow");
        }
        return nil;
    }
    const uint64_t needed = (rowCount - 1u) * bytesPerRow + minRow;
    if (offset > subBO.size || needed > subBO.size - offset ||
        subBO.gpu_va > UINT64_MAX - offset) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"buffer texture range out of bounds");
        }
        return nil;
    }
    _desc.prefer_linear = true;
    gm::native::mtl::LinearMipLevelLayout mip{};
    mip.width = _desc.width;
    mip.height = _desc.height;
    mip.depth = 1u;
    mip.pitch_bytes = static_cast<uint32_t>(effectiveBpr);
    mip.slice_bytes = effectiveBpr * rowCount;
    mip.total_bytes = mip.slice_bytes;
    mip.byte_offset = 0ull;
    _linearLayout.mips = {mip};
    _linearLayout.slice_stride_bytes = mip.slice_bytes;
    _linearLayout.total_bytes = mip.slice_bytes;

    if (!texelBuffer && core->surfaceCtxReady) {
        gm::native::NativeTextureDesc surface = make_native_tex_desc(_desc);
        surface.linear = true;
        surface.allow_dcc = false;
        if (!core->surfaceCtx.compute_layout(surface, _surfaceLayout, err)) {
            if (error) *error = gm::native::mtl::make_native_objc_error(4, @"buffer texture layout unavailable");
            return nil;
        }
        /* The caller (or 256B shadow repitch), not the surface library, chose the row pitch. */
        if (!_surfaceLayout.set_linear_pitch(static_cast<uint32_t>(effectiveBpr / _desc.bpe),
                                             mip.slice_bytes)) {
            if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid buffer texture linear pitch");
            return nil;
        }
        _surfaceLayout.gfx12_dcc_enabled = false;
        _surfaceLayout.dcc_max_compressed_block_size = 0u;
    }

    if (needsRepitch) {
        gm::native::NativeBuffer shadowBo{};
        const uint64_t shadowBytes = std::max<uint64_t>(mip.slice_bytes, 4096ull);
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (!core->runner || !core->runner->is_initialized()) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
                }
                return nil;
            }
            if (!core->runner->alloc_buffer_aligned(shadowBytes, false, 4096ull, shadowBo, err) ||
                !shadowBo.cpu) {
                if (shadowBo.bo_opaque || shadowBo.kms_handle != 0u) {
                    core->runner->free_buffer(shadowBo);
                }
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        2, err.empty() ? @"buffer texture shadow allocation failed"
                                       : [NSString stringWithUTF8String:err.c_str()]);
                }
                return nil;
            }
        }
        if (subBO.cpu) {
            const uint8_t *srcBase = static_cast<const uint8_t *>(subBO.cpu) + offset;
            uint8_t *dstBase = static_cast<uint8_t *>(shadowBo.cpu);
            gm_copy_buffer_rows_to_shadow(_desc, srcBase, bytesPerRow, dstBase, effectiveBpr);
        } else {
            constexpr uint64_t kMaxBatch = 256ull;
            std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> rowCopies;
            rowCopies.reserve(static_cast<size_t>(std::min<uint64_t>(rowCount, kMaxBatch)));
            bool sdmaOk = true;
            std::string sdmaErr;
            {
                std::lock_guard<std::mutex> runLock(core->runnerMutex);
                if (!core->runner || !core->runner->is_initialized()) {
                    sdmaOk = false;
                    sdmaErr = "compute runner not initialized";
                } else {
                    for (uint64_t y0 = 0; y0 < rowCount && sdmaOk; y0 += kMaxBatch) {
                        rowCopies.clear();
                        const uint64_t y1 = std::min<uint64_t>(rowCount, y0 + kMaxBatch);
                        for (uint64_t y = y0; y < y1; ++y) {
                            gm::native::NativeComputeRunner::NativeSdmaCopySpec cp{};
                            cp.src_va = subBO.gpu_va + offset + y * bytesPerRow;
                            cp.dst_va = shadowBo.gpu_va + y * effectiveBpr;
                            cp.byte_count = minRow;
                            rowCopies.push_back(cp);
                        }
                        const auto sr = core->runner->run_sdma_copies(rowCopies);
                        if (sr.ok) core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
                        if (!sr.ok) {
                            sdmaOk = false;
                            sdmaErr = sr.error;
                        }
                    }
                }
                if (!sdmaOk && core->runner && core->runner->is_initialized()) {
                    core->runner->free_buffer(shadowBo);
                }
            }
            if (!sdmaOk) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        4, sdmaErr.empty() ? @"GPU buffer texture repitch failed"
                                           : [NSString stringWithUTF8String:sdmaErr.c_str()]);
                }
                return nil;
            }
        }
        _core = std::move(core);
        _device = device;
        _parentBuffer = buffer;
        _bufferOffset = offset;
        _bufferBytesPerRow = bytesPerRow;
        _bo = shadowBo;
        _ownsBO = YES;
        _isRepitchedShadow = YES;
        _framebufferOnly = NO;
        _label = nil;
        return self;
    }

    _core = std::move(core);
    _device = device;
    _parentBuffer = buffer;
    _bufferOffset = offset;
    _bufferBytesPerRow = bytesPerRow;
    _bo = subBO;
    _bo.gpu_va += offset;
    if (_bo.cpu) _bo.cpu = static_cast<uint8_t *>(_bo.cpu) + offset;
    _bo.size = needed;
    _ownsBO = NO;
    _framebufferOnly = NO;
    _label = nil;
    return self;
}

- (void)dealloc {
    if (_ownsHiZMetaBO && _core) {
        gm::native::mtl::retire_or_defer_buffer(*_core, _hizMetaBO);
        _ownsHiZMetaBO = NO;
    }
    IOSurfaceRef surf = _iosurface;
    _iosurface = nullptr;
    std::function<void()> onRetire;
    if (surf) {
        onRetire = [surf]() { CFRelease(surf); };
    }
    if (!_parentTexture && _parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmReleaseAllocHandle:_heapHandle];
        _heapHandle = 0ull;
        _parentHeap = nil;
        if (onRetire) onRetire();
    } else if (_ownsBO && _core) {
        gm::native::mtl::retire_or_defer_buffer(*_core, _bo, std::move(onRetire));
    } else if (onRetire) {
        onRetire();
    }
}

- (nullable id)heap { return _parentHeap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (NSUInteger)allocatedSize {
    return static_cast<NSUInteger>(_sparse ? _sparse->mapped_bytes() : _bo.size);
}
- (void)makeAliasable {
    _aliasable = YES;
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmMarkAllocAliasable:_heapHandle];
    }
}
- (BOOL)isAliasable { return _aliasable; }

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    GarnetNativeTexture *root = [self gmRootTexture];
    std::lock_guard<std::mutex> lock(root->_purgeableMu);
    return static_cast<MTLPurgeableState>(
        root->_purgeableState.set_state(static_cast<uint32_t>(state)));
}

- (BOOL)doesAliasResource:(id)resource {
    if (resource == self) return YES;
    if (!resource || !_parentHeap || _heapHandle == 0ull) return NO;
    if (![resource respondsToSelector:@selector(heap)] || [resource heap] != _parentHeap) return NO;
    if (![resource respondsToSelector:@selector(gmBaseGpuVA)] || ![resource respondsToSelector:@selector(allocatedSize)]) return NO;
    const uint64_t a0 = [self gmBaseGpuVA];
    const uint64_t a1 = a0 + static_cast<uint64_t>(self.allocatedSize);
    const uint64_t b0 = [resource gmBaseGpuVA];
    const uint64_t b1 = b0 + static_cast<uint64_t>([resource allocatedSize]);
    return (a0 < b1 && b0 < a1) ? YES : NO;
}

- (BOOL)doesAliasAnyResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (!resources || count == 0) return NO;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([self doesAliasResource:resources[i]]) return YES;
    }
    return NO;
}

- (BOOL)doesAliasAllResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (!resources || count == 0) return NO;
    for (NSUInteger i = 0; i < count; ++i) {
        if (![self doesAliasResource:resources[i]]) return NO;
    }
    return YES;
}

/* ---- MTLTexture properties ---- */
- (MTLTextureType)textureType { return static_cast<MTLTextureType>(_desc.texture_type); }
- (MTLPixelFormat)pixelFormat { return static_cast<MTLPixelFormat>(_desc.pixel_format); }
- (NSUInteger)width { return _desc.width; }
- (NSUInteger)height { return _desc.height; }
- (NSUInteger)depth { return _desc.depth; }
- (NSUInteger)mipmapLevelCount { return _desc.mipmap_levels; }
- (NSUInteger)arrayLength { return _desc.array_length; }
- (NSUInteger)sampleCount { return _desc.sample_count; }
- (MTLTextureUsage)usage {
    if (_desc.usage != MTLTextureUsageUnknown) {
        return static_cast<MTLTextureUsage>(_desc.usage);
    }
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits(_desc.pixel_format);
    return static_cast<MTLTextureUsage>(gm::native::mtl::effective_public_texture_usage(
        _desc, traits, !gm_swizzle_is_identity(_swizzle)));
}
- (MTLStorageMode)storageMode {
    return [self gmRootTexture]->_reportsPrivate ? MTLStorageModePrivate : static_cast<MTLStorageMode>(_desc.storage_mode);
}
- (MTLCPUCacheMode)cpuCacheMode { return static_cast<MTLCPUCacheMode>(_desc.cpu_cache); }
- (MTLResourceOptions)resourceOptions {
    return (static_cast<MTLResourceOptions>(_desc.storage_mode) << 4) |
           static_cast<MTLResourceOptions>(_desc.cpu_cache);
}
- (nullable GarnetNativeTexture *)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return _parentTexture ? _rootLevel - _parentTexture->_rootLevel : 0u; }
- (NSUInteger)parentRelativeSlice { return _parentTexture ? _rootSlice - _parentTexture->_rootSlice : 0u; }
- (void)gmAllowShaderAccess { _desc.usage = MTLTextureUsageUnknown; }
- (NSUInteger)gmRootLevel { return _rootLevel; }
- (NSUInteger)gmRootSlice { return _rootSlice; }
- (nullable IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
- (nullable id)buffer { return _parentBuffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow {
    if (_parentBuffer) return _bufferBytesPerRow;
    return _linearLayout.mips.empty() ? 0 : _linearLayout.mips[0].pitch_bytes;
}
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }

/* ---- Internal accessors ---- */
- (uint64_t)gmBaseGpuVA { return _bo.gpu_va + _boOffset + _viewOffsetBytes; }
- (uint64_t)gmAllocationSize { return _bo.size; }
- (nullable void *)gmCpuPointer {
    if (!_bo.cpu) return nullptr;
    return static_cast<uint8_t *>(_bo.cpu) + _boOffset + _viewOffsetBytes;
}
- (BOOL)gmIsLinear { return _desc.prefer_linear ? YES : NO; }
- (BOOL)gmHasIoSurface { return _hasIoSurface; }
- (nullable id)gmIoAccelAnchor {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isIoAccelVram || !root->_ioAccelBacking || !root->_ioAccelBacking->anchor_handle) {
        return nil;
    }
    return (__bridge id)root->_ioAccelBacking->anchor_handle;
}
- (unsigned int)gmIoAccelResourceID {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isIoAccelVram || !root->_ioAccelBacking) {
        return 0u;
    }
    return root->_ioAccelBacking->ioaccel_resource_id;
}
- (uint64_t)gmIoSurfaceAliasKey {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_hasIoSurface || !root->_iosurface) return 0ull;
    const uint32_t sid = IOSurfaceGetID(root->_iosurface);
    if (sid == 0u) return 0ull;
    return (static_cast<uint64_t>(sid) << 16) | (static_cast<uint64_t>(root->_iosurfacePlane) & 0xFFFFull);
}
- (BOOL)gmIsPlainPrivateColor {
    GarnetNativeTexture *root = [self gmRootTexture];
    const bool depthStencil = root.pixelFormat >= MTLPixelFormatDepth16Unorm && root.pixelFormat <= MTLPixelFormatX24_Stencil8;
    return !root->_hasIoSurface && !root->_parentBuffer && !root->_isRepitchedShadow && !depthStencil &&
           root.storageMode == MTLStorageModePrivate;
}
- (BOOL)gmIsRepitchedShadow {
    GarnetNativeTexture *root = [self gmRootTexture];
    return root->_isRepitchedShadow;
}
/* The creator calls didModifyData after every CPU write to the parent, so the copy made at
 * creation stays valid until then. */
- (void)gmExpectParentChangeNotices { [self gmRootTexture]->_parentChangesAnnounced = YES; }
- (void)gmNoteParentChanged { [self gmRootTexture]->_parentChanged.store(true, std::memory_order_release); }
- (void)gmSyncFromParentBuffer {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isRepitchedShadow || !root->_parentBuffer || !root->_bo.cpu ||
        root->_linearLayout.mips.empty()) {
        return;
    }
    if (root->_parentChangesAnnounced && !root->_parentChanged.load(std::memory_order_acquire)) return;
    /* A Managed parent buffer may have a newer VRAM copy after a GPU write. Pull
     * that copy back before reading its CPU mapping into the repitched texture. */
    if ([root->_parentBuffer gmIsManagedDualCopy]) {
        NSError *readbackError = nil;
        if (![root->_parentBuffer gmSyncManagedReadbackIfNeeded:&readbackError]) return;
    }
    std::unique_lock<std::mutex> lock(root->_repitchMu);
    /* After a GPU write the aligned copy is the newer one until the write retires. A submission must
     * not wait for that: the write can be an earlier pass of the same command buffer. */
    if (tParentCopyRun == 0ull)
        root->_repitchCV.wait_for(lock, std::chrono::milliseconds(200), [&] { return root->_repitchWrites == 0u; });
    if (root->_repitchWrites != 0u) return;
    if (tParentCopyRun != 0ull && root->_parentCopyRun == tParentCopyRun) return;
    root->_parentCopyRun = tParentCopyRun;
    root->_parentChanged.store(false, std::memory_order_release);
    void *parentCpu = [root->_parentBuffer contents];
    const uint64_t effBpr = root->_linearLayout.mips[0].pitch_bytes;
    if (parentCpu) {
        const uint8_t *srcBase = static_cast<const uint8_t *>(parentCpu) + root->_bufferOffset;
        uint8_t *dstBase = static_cast<uint8_t *>(root->_bo.cpu);
        gm_copy_buffer_rows_to_shadow(root->_desc, srcBase, root->_bufferBytesPerRow, dstBase, effBpr);
        cpu_barrier_release();
    }
}
- (void)gmBeginRepitchWrite:(BOOL)overwrite {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isRepitchedShadow) return;
    if (!overwrite) [root gmSyncFromParentBuffer];
    std::lock_guard<std::mutex> lock(root->_repitchMu);
    ++root->_repitchWrites;
    root->_parentCopyRun = 0ull;
}
- (void)gmAbandonRepitchWrite {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isRepitchedShadow) return;
    std::lock_guard<std::mutex> lock(root->_repitchMu);
    if (root->_repitchWrites > 0u && --root->_repitchWrites == 0u) {
        root->_repitchCV.notify_all();
    }
}
- (void)gmFlushRepitchToParentBuffer {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isRepitchedShadow || !root->_parentBuffer || !root->_bo.cpu ||
        root->_linearLayout.mips.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(root->_repitchMu);
    if (![root->_parentBuffer gmIsReadOnly]) {
        void *parentCpu = [root->_parentBuffer contents];
        const uint64_t effBpr = root->_linearLayout.mips[0].pitch_bytes;
        if (parentCpu) {
            cpu_barrier_acquire();
            const uint8_t *srcBase = static_cast<const uint8_t *>(root->_bo.cpu);
            uint8_t *dstBase = static_cast<uint8_t *>(parentCpu) + root->_bufferOffset;
            gm_copy_shadow_rows_to_buffer(root->_desc, srcBase, effBpr, dstBase, root->_bufferBytesPerRow);
        }
    }
}
- (void)gmSyncToParentBuffer {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_isRepitchedShadow || !root->_parentBuffer || !root->_bo.cpu ||
        root->_linearLayout.mips.empty()) {
        return;
    }
    [root gmFlushRepitchToParentBuffer];
    std::lock_guard<std::mutex> lock(root->_repitchMu);
    if (root->_repitchWrites > 0u && --root->_repitchWrites == 0u) {
        root->_repitchCV.notify_all();
    }
}
- (BOOL)gmIsReadOnly {
    if (_parentTexture) return [_parentTexture gmIsReadOnly];
    return _parentBuffer ? [_parentBuffer gmIsReadOnly]
                         : ((_isIoSurfaceHostImport || _isProtectedIoSurface) && _bo.is_read_only);
}

- (void)gmTrackPendingGpuWrite:(gm::native::PendingGpuTicket)ticket {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root != self) {
        [root gmTrackPendingGpuWrite:ticket];
        return;
    }
    if (!gm::native::resource_sync::ticket_has_work(ticket)) return;
    std::lock_guard<std::mutex> lock(_pendingGpuWriteMu);
    gm::native::resource_sync::track_ticket(_pendingGpuWrites, ticket);
}

- (BOOL)gmWaitForPendingGpuWrites:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root != self) return [root gmWaitForPendingGpuWrites:error];

    std::vector<gm::native::PendingGpuTicket> pending;
    {
        std::lock_guard<std::mutex> lock(_pendingGpuWriteMu);
        pending = gm::native::resource_sync::take_tickets(_pendingGpuWrites);
    }
    if (pending.empty()) return YES;
    const auto restore = [&]() {
        std::lock_guard<std::mutex> lock(_pendingGpuWriteMu);
        for (const auto &ticket : pending)
            gm::native::resource_sync::track_ticket(_pendingGpuWrites, ticket);
    };
    if (!_core) {
        restore();
        if (error) *error = gm::native::mtl::make_native_objc_error(
            4, @"texture GPU writer has no device core");
        return NO;
    }

    const gm::native::NativeWaitDeadline deadline(10000000000ull);
    for (const auto &ticket : pending) {
        if (ticket.engine != gm::native::PendingGpuEngine::Gfx) {
            restore();
            if (error) *error = gm::native::mtl::make_native_objc_error(
                4, @"unsupported texture GPU writer engine");
            return NO;
        }
        gm::native::NativeGfxRunner *gfx = nullptr;
        {
            std::lock_guard<std::mutex> lock(_core->gfxMutex);
            gfx = _core->gfxRunner.get();
        }
        if (!gfx) {
            restore();
            if (error) *error = gm::native::mtl::make_native_objc_error(
                4, @"texture GPU writer is unavailable");
            return NO;
        }
        std::string waitError;
        if (ticket.seqno != 0ull &&
            !gfx->wait_seqno(ticket.seqno, deadline.remaining_ns(), waitError)) {
            restore();
            if (error) *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"texture GFX writer wait failed: %s", waitError.c_str()]);
            return NO;
        }
        if (ticket.comp_seqno != 0ull &&
            !gfx->wait_comp_seqno(ticket.comp_seqno, deadline.remaining_ns(), waitError)) {
            restore();
            if (error) *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"texture GFX gang writer wait failed: %s", waitError.c_str()]);
            return NO;
        }
    }
    return YES;
}
- (BOOL)gmHasHiZ {
    if (_parentTexture) return [_parentTexture gmHasHiZ];
    return (_surfaceLayout.valid && _surfaceLayout.has_hiz && _surfaceLayout.hiz_size > 0u &&
            _hizMetaBO.gpu_va != 0ull) ? YES : NO;
}
- (uint64_t)gmHiZGpuVA {
    if (_parentTexture) return [_parentTexture gmHiZGpuVA];
    if (!_surfaceLayout.valid || !_surfaceLayout.has_hiz) return 0ull;
    return _bo.gpu_va + _boOffset + _surfaceLayout.hiz_offset;
}
- (uint64_t)gmHiZMetadataVA {
    if (_parentTexture) return [_parentTexture gmHiZMetadataVA];
    return _hizMetaBO.gpu_va;
}
- (BOOL)gmHiZNeedsInit {
    if (_parentTexture) return [_parentTexture gmHiZNeedsInit];
    if (![self gmHasHiZ]) return NO;
    if (_hizNeedsInit) return YES;
    cpu_barrier_acquire();
    return (_hizMetaBO.cpu && *static_cast<const uint32_t *>(_hizMetaBO.cpu) == 0u) ? YES : NO;
}
- (void)gmSetHiZValid:(BOOL)valid {
    if (_parentTexture) {
        [_parentTexture gmSetHiZValid:valid];
        return;
    }
    if (_hizMetaBO.cpu) {
        *static_cast<uint32_t *>(_hizMetaBO.cpu) = valid ? 1u : 0u;
        cpu_barrier_release();
    }
    _hizNeedsInit = valid ? NO : YES;
}
- (void)gmInvalidateHiZ {
    [self gmSetHiZValid:NO];
}
- (const gm::native::mtl::ValidatedTexDesc &)gmValidatedDesc { return _desc; }
- (const gm::native::mtl::LinearTexLayout &)gmLinearLayout { return _linearLayout; }
- (const gm::native::NativeSurfaceLayout &)gmSurfaceLayout { return _surfaceLayout; }
- (const gm::native::IoSurfaceImportPlan &)gmIoSurfacePlan { return _iosPlan; }

- (void)gmInvalidateSqImgRsrcCache {
    _hasCachedSqImgRsrc = NO;
}

/* One level and slice, as a color target that the fragment stage reads back. */
- (BOOL)gmBuildAttachmentRsrc:(uint32_t *)outDesc8 level:(uint32_t)level slice:(uint32_t)slice layers:(uint32_t)layers {
    if (!_core || !_core->surfaceCtxReady || !_surfaceLayout.valid || level >= _desc.mipmap_levels) return NO;
    gm::native::NativeTextureViewDesc vd;
    /* A non-array type keeps the pitch of a linear texture with one layer. */
    const uint32_t first = static_cast<uint32_t>(_rootSlice) + slice;
    const bool array = first != 0u || layers > 1u;
    if (_desc.sample_count > 1u) {
        vd.view_type = array ? gm::native::TextureType::Tex2DMultisampleArray
                             : gm::native::TextureType::Tex2DMultisample;
    } else {
        vd.view_type = array ? gm::native::TextureType::Tex2DArray : gm::native::TextureType::Tex2D;
    }
    vd.view_format = to_surface_pixel_format(_desc.pixel_format);
    vd.first_level = static_cast<uint32_t>(_rootLevel) + level;
    vd.level_count = 1u;
    vd.first_layer = first;
    vd.layer_count = layers;
    GarnetNativeTexture *rootTex = [self gmRootTexture];
    vd.allow_dcc = _surfaceLayout.gfx12_dcc_enabled &&
                   gm::native::dcc_view_format_compatible(
                       to_surface_pixel_format(rootTex->_desc.pixel_format), vd.view_format);
    vd.swizzle.r = static_cast<gm::native::SwizzleChannel>(_swizzle.red);
    vd.swizzle.g = static_cast<gm::native::SwizzleChannel>(_swizzle.green);
    vd.swizzle.b = static_cast<gm::native::SwizzleChannel>(_swizzle.blue);
    vd.swizzle.a = static_cast<gm::native::SwizzleChannel>(_swizzle.alpha);
    std::string err;
    return _core->surfaceCtx.build_image_descriptor(_surfaceLayout, _bo.gpu_va + _boOffset, vd, outDesc8, err) ? YES : NO;
}

- (BOOL)gmBuildSqImgRsrc:(uint32_t *)outDesc8
                   error:(NSError * _Nullable * _Nullable)error {
    if (!outDesc8) {
        return NO;
    }
    if (_hasCachedSqImgRsrc) {
        std::memcpy(outDesc8, _cachedSqImgRsrc, sizeof(_cachedSqImgRsrc));
        return YES;
    }
    if (_core && _desc.texture_type == gm::native::mtl::MtlTextureType::TexBuffer) {
        std::string detail;
        if (!_core->surfaceCtx.build_buffer_texture_descriptor(to_surface_pixel_format(_desc.pixel_format),
                                                               [self gmBaseGpuVA], _desc.width, _cachedSqImgRsrc,
                                                               detail)) {
            if (error) *error = gm::native::mtl::make_native_objc_error(4, @(detail.c_str()));
            return NO;
        }
        _hasCachedSqImgRsrc = YES;
        std::memcpy(outDesc8, _cachedSqImgRsrc, sizeof(_cachedSqImgRsrc));
        return YES;
    }
    if (!_core || !_core->surfaceCtxReady || !_surfaceLayout.valid) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, @"surface context or ac_surface layout unavailable for SQ_IMG_RSRC");
        }
        return NO;
    }
    gm::native::NativeTextureViewDesc vd;
    vd.view_type = to_surface_tex_type(_desc.texture_type);
    vd.view_format = to_surface_pixel_format(_desc.pixel_format);
    vd.first_level = static_cast<uint32_t>(_rootLevel);
    vd.level_count = _desc.mipmap_levels;
    vd.first_layer = static_cast<uint32_t>(_rootSlice);
    vd.layer_count = _desc.effective_slices;
    GarnetNativeTexture *rootTex = [self gmRootTexture];
    vd.allow_dcc = _surfaceLayout.gfx12_dcc_enabled &&
                   gm::native::dcc_view_format_compatible(
                       to_surface_pixel_format(rootTex->_desc.pixel_format), vd.view_format);
    vd.swizzle.r = static_cast<gm::native::SwizzleChannel>(_swizzle.red);
    vd.swizzle.g = static_cast<gm::native::SwizzleChannel>(_swizzle.green);
    vd.swizzle.b = static_cast<gm::native::SwizzleChannel>(_swizzle.blue);
    vd.swizzle.a = static_cast<gm::native::SwizzleChannel>(_swizzle.alpha);
    std::string err;
    uint32_t built[8] = {};
    if (!_core->surfaceCtx.build_image_descriptor(_surfaceLayout, _bo.gpu_va + _boOffset, vd, built, err)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"build_image_descriptor failed: %s", err.c_str()]);
        }
        return NO;
    }
    std::memcpy(_cachedSqImgRsrc, built, sizeof(built));
    _hasCachedSqImgRsrc = YES;
    std::memcpy(outDesc8, built, sizeof(built));
    return YES;
}

/* ---- IOSurface host<->GPU staging sync & ioaccel_vram selector 60 ---- */
- (GarnetNativeTexture *)gmRootTexture {
    GarnetNativeTexture *cur = self;
    while (cur->_parentTexture != nil) {
        cur = cur->_parentTexture;
    }
    return cur;
}

- (BOOL)gmIsIoAccelVram {
    return [self gmRootTexture]->_isIoAccelVram;
}

- (BOOL)gmIsIoSurfaceHostImport {
    return [self gmRootTexture]->_isIoSurfaceHostImport;
}

- (BOOL)gmConsumeIoAccelNeedsGl2Inv {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root->_isIoAccelVram) {
        if (!root->_ioAccelState || !root->_ioAccelStateMu) return NO;
        std::lock_guard<std::mutex> lock(*root->_ioAccelStateMu);
        return root->_ioAccelState->consume_gl2_inv() ? YES : NO;
    }
    if (root->_isIoSurfaceHostImport) {
        if (!root->_iosHostImportState || !root->_iosHostImportMu) return NO;
        std::lock_guard<std::mutex> lock(*root->_iosHostImportMu);
        return root->_iosHostImportState->consume_gl2_inv() ? YES : NO;
    }
    if (root->_isProtectedIoSurface) {
        return root->_protectedNeedsGl2Inv.exchange(false, std::memory_order_acq_rel) ? YES : NO;
    }
    return NO;
}

- (BOOL)gmSyncHostImportFromIoSurfaceOverwrite:(BOOL)overwrite
                                         error:(NSError * _Nullable * _Nullable)error {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (error) *error = nil;
    if (!root->_isIoSurfaceHostImport || !root->_iosurface) {
        return NO;
    }
    const uint32_t curSeed = IOSurfaceGetSeed(root->_iosurface);
    {
        if (!root->_iosHostImportState || !root->_iosHostImportMu) return NO;
        std::lock_guard<std::mutex> lock(*root->_iosHostImportMu);
        if (!root->_iosHostImportState->needs_pageoff_for_read(overwrite != NO, curSeed)) {
            return YES;
        }
    }
    /* Transient read-only lock forces kext pageoff from any ioaccel_vram producer
     * into the pinned host pages before GPU sampling, followed by pre-pass GL2_INV. */
    if (IOSurfaceLock(root->_iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        std::lock_guard<std::mutex> lock(*root->_iosHostImportMu);
        root->_iosHostImportState->apply_pageoff_failed(curSeed);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"IOSurfaceLock(host_import pageoff) failed");
        }
        return NO;
    }
    const uint32_t lockedSeed = IOSurfaceGetSeed(root->_iosurface);
    IOSurfaceUnlock(root->_iosurface, kIOSurfaceLockReadOnly, nullptr);
    cpu_barrier_release();
    if (!root->_iosHostImportState || !root->_iosHostImportMu) return NO;
    std::lock_guard<std::mutex> lock(*root->_iosHostImportMu);
    root->_iosHostImportState->apply_pageoff_seed(lockedSeed);
    return YES;
}

- (BOOL)gmSyncIoAccelSeedWithSkipPageon:(BOOL)skipPageon
                               forWrite:(BOOL)forWrite
                                  error:(NSError * _Nullable * _Nullable)error {
    return [self gmSyncIoAccelSeedWithSkipPageon:skipPageon
                                        forWrite:forWrite
                                   outFenceToken:nullptr
                                   outFenceValue:nullptr
                                           error:error];
}

- (BOOL)gmSyncIoAccelSeedWithSkipPageon:(BOOL)skipPageon
                               forWrite:(BOOL)forWrite
                          outFenceToken:(uint64_t * _Nullable)outFenceToken
                          outFenceValue:(uint64_t * _Nullable)outFenceValue
                                  error:(NSError * _Nullable * _Nullable)error {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root != self) {
        return [root gmSyncIoAccelSeedWithSkipPageon:skipPageon
                                            forWrite:forWrite
                                       outFenceToken:outFenceToken
                                       outFenceValue:outFenceValue
                                               error:error];
    }
    if (outFenceToken) *outFenceToken = 0ull;
    if (outFenceValue) *outFenceValue = 0ull;
    if (error) *error = nil;
    if (!_isIoAccelVram || !_iosurface || !_core) {
        return NO;
    }
    IoAccelResSyncInWire inRec = {};
    inRec.op = gm::native::kIoAccelSyncOpSyncSeed;
    inRec.flags = gm::native::IoAccelVramSurfaceState::build_sync_seed_flags(
        skipPageon != NO, forWrite != NO);
    {
        if (!_ioAccelState || !_ioAccelStateMu) return NO;
        std::lock_guard<std::mutex> lock(*_ioAccelStateMu);
        inRec.iosurface_id = _ioAccelState->iosurface_id;
        inRec.ioaccel_resource_id = _ioAccelState->ioaccel_resource_id;
    }
    inRec.cur_seed = IOSurfaceGetSeed(_iosurface);

    IoAccelResSyncOutWire outRec = {};
    size_t outSz = sizeof(outRec);
    std::string serr;
    bool ok = false;
    std::shared_ptr<void> kextSession;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            kextSession = _core->runner->retain_kext_session();
        }
    }
    uint32_t retryFlags[3] = {};
    const size_t retryCount = gm::native::ioaccel_sync_retry_flag_sequence(inRec.flags, retryFlags);
    for (size_t attempt = 0u; attempt < retryCount; ++attempt) {
        inRec.flags = retryFlags[attempt];
        outRec = {};
        outSz = sizeof(outRec);
        serr.clear();
        if (kextSession) {
            ok = gm::native::NativeComputeRunner::call_kext_struct_detached(
                kextSession, gm::native::kIoAccelResSyncStateSelector,
                &inRec, sizeof(inRec), &outRec, &outSz, serr);
        } else {
            ok = false;
        }
        if (ok && outSz == sizeof(outRec) && outRec.status == 0u) break;
        if (!selector60_bad_argument(ok, outRec.status, serr)) break;
    }
    if (!ok || outSz != sizeof(outRec) || outRec.status != 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ioaccel_vram SYNC_SEED failed (status=%u): %s",
                                              outRec.status, serr.c_str()]);
        }
        return NO;
    }
    {
        std::lock_guard<std::mutex> lock(*_ioAccelStateMu);
        (void)_ioAccelState->apply_sync_seed_result(
            outRec.flags, outRec.synced_seed, outRec.fence_export_token, outRec.fence_value);
        if (forWrite) {
            _ioAccelState->note_gpu_write_submitted();
        }
    }
    if (outRec.fence_export_token != 0ull && outRec.fence_value != 0ull) {
        if (outFenceToken) *outFenceToken = outRec.fence_export_token;
        if (outFenceValue) *outFenceValue = outRec.fence_value;
    }
    return YES;
}

- (BOOL)gmPublishIoAccelWriteWithError:(NSError * _Nullable * _Nullable)error {
    return [self gmPublishIoAccelWriteWithSyncobj:0u fenceValue:0ull error:error];
}

- (BOOL)gmPublishIoAccelWriteWithSyncobj:(uint32_t)syncobjHandle
                              fenceValue:(uint64_t)fenceValue
                                   error:(NSError * _Nullable * _Nullable)error {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root != self) {
        return [root gmPublishIoAccelWriteWithSyncobj:syncobjHandle
                                           fenceValue:fenceValue
                                                error:error];
    }
    if (error) *error = nil;
    if (!_isIoAccelVram || !_iosurface || !_core) {
        return NO;
    }
    IoAccelResSyncInWire inRec = {};
    inRec.op = gm::native::kIoAccelSyncOpPublishWrite;
    if (syncobjHandle != 0u && fenceValue != 0ull) {
        inRec.flags = gm::native::kIoAccelSyncFlagHasSyncobj;
        inRec.syncobj_handle = syncobjHandle;
        inRec.fence_value = fenceValue;
    } else {
        inRec.flags = 0u;
    }
    {
        if (!_ioAccelState || !_ioAccelStateMu) return NO;
        std::lock_guard<std::mutex> lock(*_ioAccelStateMu);
        inRec.iosurface_id = _ioAccelState->iosurface_id;
        inRec.ioaccel_resource_id = _ioAccelState->ioaccel_resource_id;
    }
    inRec.cur_seed = IOSurfaceGetSeed(_iosurface);

    IoAccelResSyncOutWire outRec = {};
    size_t outSz = sizeof(outRec);
    std::string serr;
    bool ok = false;
    std::shared_ptr<void> kextSession;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            kextSession = _core->runner->retain_kext_session();
        }
    }
    if (kextSession) {
        ok = gm::native::NativeComputeRunner::call_kext_struct_detached(
            kextSession, gm::native::kIoAccelResSyncStateSelector,
            &inRec, sizeof(inRec), &outRec, &outSz, serr);
    }
    if (!ok || outSz != sizeof(outRec) || outRec.status != 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ioaccel_vram PUBLISH_WRITE failed (status=%u): %s",
                                              outRec.status, serr.c_str()]);
        }
        return NO;
    }
    if (!_ioAccelState || !_ioAccelStateMu) return NO;
    std::lock_guard<std::mutex> lock(*_ioAccelStateMu);
    _ioAccelState->apply_publish_write_ok(
        outRec.synced_seed, outRec.fence_export_token, outRec.fence_value);
    return YES;
}

- (void)gmBeginIoSurfaceUse:(BOOL)write overwrite:(BOOL)overwrite {
    [self gmBeginIoSurfaceUse:write overwrite:overwrite outFenceToken:nullptr outFenceValue:nullptr];
}

- (void)gmBeginIoSurfaceUse:(BOOL)write
                  overwrite:(BOOL)overwrite
              outFenceToken:(uint64_t * _Nullable)outFenceToken
              outFenceValue:(uint64_t * _Nullable)outFenceValue {
    if (outFenceToken) *outFenceToken = 0ull;
    if (outFenceValue) *outFenceValue = 0ull;
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_hasIoSurface) return;
    if (root->_isProtectedIoSurface) {
        root->_protectedNeedsGl2Inv.store(true, std::memory_order_release);
        return;
    }
    if (root->_isIoAccelVram) {
        if (![root gmSyncIoAccelSeedWithSkipPageon:overwrite
                                          forWrite:write
                                     outFenceToken:outFenceToken
                                     outFenceValue:outFenceValue
                                             error:nil]) {
            if (!root->_ioAccelState || !root->_ioAccelStateMu) return;
            std::lock_guard<std::mutex> lock(*root->_ioAccelStateMu);
            root->_ioAccelState->needs_gl2_inv = true;
        }
        return;
    }
    if (root->_isIoSurfaceHostImport) {
        (void)[root gmSyncHostImportFromIoSurfaceOverwrite:overwrite error:nil];
        return;
    }
    std::unique_lock<std::mutex> lock(root->_iosMirrorMu);
    /* Another command buffer's frame has to leave the mirror before this one is drawn into it. The limit
     * only matters when that frame waits for something this thread signals later. */
    if (write && root->_iosMirrorOwner != tSurfaceOwner)
        root->_iosMirrorCV.wait_for(lock, std::chrono::milliseconds(200), [&] { return !root->_iosMirrorWrites; });
    /* A pending GPU write makes the mirror newer than the surface. The seed only
     * reports locked writes, so a never-locked surface (seed == 0) that the GPU
     * has not written is re-read on every use; locked surfaces track seed changes. */
    const uint32_t seed = IOSurfaceGetSeed(root->_iosurface);
    const bool seedChanged = (!root->_iosMirrorSynced || root->_iosMirrorSeed != seed ||
                              (seed == 0u && !root->_iosGpuWritten));
    if (!overwrite && seedChanged && (!root->_iosMirrorWrites || (!write && root->_iosMirrorSeed != seed)))
        (void)[root gmSyncFromIoSurfaceWithError:nil];
    if (write) {
        root->_iosMirrorOwner = tSurfaceOwner;
        ++root->_iosMirrorWrites;
        root->_iosGpuWritten = YES;
    }
}

- (void)gmAbandonIoSurfaceWrite {
    GarnetNativeTexture *root = [self gmRootTexture];
    std::lock_guard<std::mutex> lock(root->_iosMirrorMu);
    if (root->_iosMirrorWrites && !--root->_iosMirrorWrites) root->_iosMirrorCV.notify_all();
    root->_iosMirrorSynced = NO;
}

- (BOOL)gmSyncFromIoSurfaceWithError:(NSError * _Nullable * _Nullable)error {
    if ([self gmRootTexture]->_isProtectedIoSurface) {
        [self gmRootTexture]->_protectedNeedsGl2Inv.store(true, std::memory_order_release);
        return YES;
    }
    if ([self gmIsIoAccelVram]) {
        return [self gmSyncIoAccelSeedWithSkipPageon:NO forWrite:NO error:error];
    }
    if ([self gmIsIoSurfaceHostImport]) {
        return [[self gmRootTexture] gmSyncHostImportFromIoSurfaceOverwrite:NO error:error];
    }
    if (!_hasIoSurface || !_iosurface || !_bo.cpu || _linearLayout.mips.empty()) {
        return NO;
    }
    if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"IOSurfaceLock(read) failed");
        }
        return NO;
    }
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    void *base = IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uintptr_t surfBase = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(_iosurface));
    const uintptr_t planeBase = reinterpret_cast<uintptr_t>(base);
    size_t planeOff = 0u;
    const uint32_t surfFourcc = IOSurfaceGetPixelFormat(_iosurface);
    const uint32_t surfBpe = static_cast<uint32_t>(IOSurfaceGetBytesPerElementOfPlane(_iosurface, _iosurfacePlane));
    const uint32_t iosBpe = gm::native::xr10::is_xr10_mtl_format(_desc.pixel_format)
                                ? (surfBpe ? surfBpe : gm::native::xr10::xr10_logical_bpe(_desc.pixel_format))
                                : _desc.bpe;
    const bool xr10Transcode =
        gm::native::xr10::xr10_iosurface_requires_transcode(_desc.pixel_format, surfFourcc, iosBpe);
    const uint64_t rowBytes = static_cast<uint64_t>(_desc.width) * iosBpe;
    const uint64_t span = (static_cast<uint64_t>(_desc.height - 1u) * _iosBytesPerRow) + rowBytes;
    const bool boundsOk = base && gm::native::iosurface_locked_plane_bounds_ok(
                                      surfBase, planeBase, span, allocSize, &planeOff);
    if (boundsOk) {
        const auto &mip0 = _linearLayout.mips[0];
        auto *dst = static_cast<uint8_t *>(_bo.cpu);
        const auto *src = static_cast<const uint8_t *>(base);
        if (xr10Transcode) {
            for (uint32_t y = 0u; y < _desc.height; ++y) {
                gm::native::xr10::transcode_xr10_row_to_rgba16f(
                    _desc.pixel_format,
                    src + static_cast<uint64_t>(y) * _iosBytesPerRow,
                    dst + static_cast<uint64_t>(y) * mip0.pitch_bytes,
                    _desc.width);
            }
        } else if (mip0.pitch_bytes == _iosBytesPerRow && rowBytes == _iosBytesPerRow) {
            std::memcpy(dst, src, static_cast<size_t>(static_cast<uint64_t>(_desc.height) * rowBytes));
        } else {
            for (uint32_t y = 0u; y < _desc.height; ++y) {
                std::memcpy(dst + static_cast<uint64_t>(y) * mip0.pitch_bytes,
                            src + static_cast<uint64_t>(y) * _iosBytesPerRow,
                            static_cast<size_t>(rowBytes));
            }
        }
        cpu_barrier_release();
        GarnetNativeTexture *root = [self gmRootTexture];
        root->_iosMirrorSeed = seed;
        root->_iosMirrorSynced = YES;
    }
    IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
    if (!boundsOk && error) {
        *error = gm::native::mtl::make_native_objc_error(5, @"IOSurface locked plane bounds invalid");
    }
    return boundsOk ? YES : NO;
}

- (BOOL)gmSyncToIoSurfaceWithError:(NSError * _Nullable * _Nullable)error {
    if ([self gmRootTexture]->_isProtectedIoSurface) {
        return NO;
    }
    if ([self gmIsIoAccelVram]) {
        return [self gmPublishIoAccelWriteWithError:error];
    }
    if ([self gmIsIoSurfaceHostImport]) {
        GarnetNativeTexture *root = [self gmRootTexture];
        if (!root->_iosurface) return NO;
        /* Transient write lock/unlock bumps IOSurfaceGetSeed with zero CPU memcpy. */
        if (IOSurfaceLock(root->_iosurface, 0, nullptr) != kIOReturnSuccess) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(4, @"IOSurfaceLock(seed bump) failed");
            }
            return NO;
        }
        IOSurfaceUnlock(root->_iosurface, 0, nullptr);
        const uint32_t newSeed = IOSurfaceGetSeed(root->_iosurface);
        if (!root->_iosHostImportState || !root->_iosHostImportMu) return NO;
        std::lock_guard<std::mutex> lock(*root->_iosHostImportMu);
        root->_iosHostImportState->apply_write_seed(newSeed);
        return YES;
    }
    if (!_hasIoSurface || !_iosurface || !_bo.cpu || _linearLayout.mips.empty()) {
        return NO;
    }
    if (IOSurfaceLock(_iosurface, 0, nullptr) != kIOReturnSuccess) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"IOSurfaceLock(write) failed");
        }
        return NO;
    }
    void *base = IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uintptr_t surfBase = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(_iosurface));
    const uintptr_t planeBase = reinterpret_cast<uintptr_t>(base);
    size_t planeOff = 0u;
    const uint32_t surfFourcc = IOSurfaceGetPixelFormat(_iosurface);
    const uint32_t surfBpe = static_cast<uint32_t>(IOSurfaceGetBytesPerElementOfPlane(_iosurface, _iosurfacePlane));
    const uint32_t iosBpe = gm::native::xr10::is_xr10_mtl_format(_desc.pixel_format)
                                ? (surfBpe ? surfBpe : gm::native::xr10::xr10_logical_bpe(_desc.pixel_format))
                                : _desc.bpe;
    const bool xr10Transcode =
        gm::native::xr10::xr10_iosurface_requires_transcode(_desc.pixel_format, surfFourcc, iosBpe);
    const uint64_t rowBytes = static_cast<uint64_t>(_desc.width) * iosBpe;
    const uint64_t span = (static_cast<uint64_t>(_desc.height - 1u) * _iosBytesPerRow) + rowBytes;
    const bool boundsOk = base && gm::native::iosurface_locked_plane_bounds_ok(
                                      surfBase, planeBase, span, allocSize, &planeOff);
    if (boundsOk) {
        cpu_barrier_acquire();
        const auto &mip0 = _linearLayout.mips[0];
        const auto *src = static_cast<const uint8_t *>(_bo.cpu);
        auto *dst = static_cast<uint8_t *>(base);
        if (xr10Transcode) {
            for (uint32_t y = 0u; y < _desc.height; ++y) {
                gm::native::xr10::transcode_rgba16f_row_to_xr10(
                    _desc.pixel_format,
                    src + static_cast<uint64_t>(y) * mip0.pitch_bytes,
                    dst + static_cast<uint64_t>(y) * _iosBytesPerRow,
                    _desc.width);
            }
        } else if (mip0.pitch_bytes == _iosBytesPerRow) {
            gm::native::copy_rows_wc_streaming(
                dst, src, static_cast<size_t>(rowBytes),
                static_cast<size_t>(_iosBytesPerRow), static_cast<size_t>(_desc.height));
        } else {
            for (uint32_t y = 0u; y < _desc.height; ++y) {
                gm::native::copy_rows_wc_streaming(
                    dst + static_cast<uint64_t>(y) * _iosBytesPerRow,
                    src + static_cast<uint64_t>(y) * mip0.pitch_bytes,
                    static_cast<size_t>(rowBytes), static_cast<size_t>(rowBytes), 1u);
            }
        }
    }
    IOSurfaceUnlock(_iosurface, 0, nullptr);
    {
        GarnetNativeTexture *root = [self gmRootTexture];
        std::lock_guard<std::mutex> lock(root->_iosMirrorMu);
        if (root->_iosMirrorWrites && !--root->_iosMirrorWrites) root->_iosMirrorCV.notify_all();
        root->_iosMirrorSeed = IOSurfaceGetSeed(_iosurface);
        root->_iosMirrorSynced = boundsOk ? YES : NO;
    }
    if (!boundsOk && error) {
        *error = gm::native::mtl::make_native_objc_error(5, @"IOSurface locked plane bounds invalid");
    }
    return boundsOk ? YES : NO;
}

/* ---- CPU replaceRegion / getBytes ---- */
/* The CPU reaches a zero-copy surface by locking it: the kernel converts between the GPU layout and
 * the linear one, whatever the tiling and compression are. */
- (void)gmCopyRegion:(MTLRegion)region bytes:(uint8_t *)bytes bytesPerRow:(NSUInteger)bytesPerRow
           toSurface:(BOOL)write {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root->_isProtectedIoSurface) return;
    const size_t row = region.size.width * _desc.bpe;
    if (!root->_iosurface || region.origin.x + region.size.width > _desc.width ||
        region.origin.y + region.size.height > _desc.height || (bytesPerRow && bytesPerRow < row))
        return;
    bool pending;
    {
        if (!root->_ioAccelState || !root->_ioAccelStateMu) return;
        std::lock_guard<std::mutex> lock(*root->_ioAccelStateMu);
        pending = root->_ioAccelState->requires_cpu_read_sync();
    }
    if (pending && ![root gmPublishIoAccelWriteWithError:nil]) return;
    const IOSurfaceLockOptions options = write ? 0 : kIOSurfaceLockReadOnly;
    if (IOSurfaceLock(root->_iosurface, options, nullptr) != kIOReturnSuccess) return;
    auto *base = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(root->_iosurface, root->_iosurfacePlane));
    const uint64_t span = (static_cast<uint64_t>(root->_desc.height) - 1u) * root->_iosBytesPerRow +
                          static_cast<uint64_t>(root->_desc.width) * root->_desc.bpe;
    size_t planeOffset = 0u;
    if (base && gm::native::iosurface_locked_plane_bounds_ok(
                    reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(root->_iosurface)),
                    reinterpret_cast<uintptr_t>(base), span, IOSurfaceGetAllocSize(root->_iosurface),
                    &planeOffset)) {
        uint8_t *texels = base + region.origin.y * root->_iosBytesPerRow + region.origin.x * _desc.bpe;
        for (NSUInteger y = 0; y < region.size.height; ++y) {
            uint8_t *mine = bytes + y * (bytesPerRow ? bytesPerRow : row);
            uint8_t *theirs = texels + y * root->_iosBytesPerRow;
            std::memcpy(write ? theirs : mine, write ? mine : theirs, row);
        }
    }
    IOSurfaceUnlock(root->_iosurface, options, nullptr);
    if (write) return;
    if (!root->_ioAccelState || !root->_ioAccelStateMu) return;
    std::lock_guard<std::mutex> lock(*root->_ioAccelStateMu);
    root->_ioAccelState->note_cpu_sync_completed();
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    /* Read-only host imports and Memoryless textures are not CPU-writable through the texture. */
    if (!pixelBytes || [self gmIsReadOnly] ||
        _desc.storage_mode == gm::native::mtl::MtlStorageMode::Memoryless) {
        return;
    }
    if (![self gmWaitForPendingGpuWrites:nil]) return;
    if ([self gmIsIoAccelVram] && level == 0 && slice == 0 && region.size.depth == 1) {
        [self gmCopyRegion:region bytes:static_cast<uint8_t *>(const_cast<void *>(pixelBytes))
               bytesPerRow:bytesPerRow toSurface:YES];
        return;
    }
    NSUInteger normalizedBpr = bytesPerRow, normalizedBpi = bytesPerImage;
    if (!normalize_cpu_texture_strides(_desc, region, normalizedBpr, normalizedBpi)) return;
    gm::native::mtl::TexRegionInput ri;
    ri.origin_x = region.origin.x;
    ri.origin_y = region.origin.y;
    ri.origin_z = region.origin.z;
    ri.width = region.size.width;
    ri.height = region.size.height;
    ri.depth = region.size.depth;
    ri.mip_level = level;
    ri.slice = slice;
    ri.bytes_per_row = normalizedBpr;
    ri.bytes_per_image = normalizedBpi;
    if (!_desc.prefer_linear && _surfaceLayout.valid && !_surfaceLayout.is_linear) {
        gm::native::mtl::TiledCpuTransferPlan tplan{};
        std::string terr;
        if (gm::native::mtl::plan_tiled_texture_cpu_transfer(
                _desc, ri, true, _surfaceLayout.gfx12_dcc_enabled, false, tplan, terr) !=
                gm::native::mtl::MtlStatus::Ok ||
            !_core) {
            return;
        }
        gm::native::NativeBuffer bounceBo{};
        {
            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
            if (!_core->runner || !_core->runner->is_initialized() ||
                !_core->runner->alloc_buffer(tplan.bounce_bytes, false, bounceBo, terr)) {
                return;
            }
        }
        if (bounceBo.cpu) {
            const auto *src = static_cast<const uint8_t *>(pixelBytes);
            auto *dst = static_cast<uint8_t *>(bounceBo.cpu);
            const uint64_t bounceSlice = static_cast<uint64_t>(tplan.bounce_row_pitch) *
                                         tplan.region.row_count;
            const bool xr10Upload = gm::native::xr10::is_xr10_mtl_format(_desc.pixel_format);
            for (uint32_t z = 0u; z < tplan.region.depth; ++z) {
                for (uint64_t r = 0ull; r < tplan.region.row_count; ++r) {
                    const uint8_t *srow = src + static_cast<uint64_t>(z) * tplan.region.src_image_stride +
                                          r * tplan.region.src_row_stride;
                    uint8_t *drow = dst + z * bounceSlice + r * tplan.bounce_row_pitch;
                    if (xr10Upload) {
                        gm::native::xr10::transcode_xr10_row_to_rgba16f(
                            _desc.pixel_format, srow, drow, tplan.region.width);
                    } else {
                        std::memcpy(drow, srow, static_cast<size_t>(tplan.region.row_copy_bytes));
                    }
                }
            }
            cpu_barrier_release();
            gm_native_blit_buf_tex_req_t rq{};
            rq.dir = GM_NATIVE_BLIT_BUF_TO_TEX;
            rq.buf_bo_id = bounceBo.gpu_va;
            rq.buf_gpu_va = bounceBo.gpu_va;
            rq.buf_offset = 0ull;
            rq.buf_len = bounceBo.size;
            rq.bytes_per_row = tplan.bounce_row_pitch;
            rq.bytes_per_image = bounceSlice;
            rq.tex_bo_id = _bo.gpu_va;
            rq.tex_gpu_va = _bo.gpu_va + _boOffset;
            rq.tex_width = _desc.width;
            rq.tex_height = _desc.height;
            rq.tex_depth = _desc.depth;
            rq.tex_array_layers = _desc.effective_slices;
            rq.mip_level = static_cast<uint32_t>(level);
            rq.array_slice = static_cast<uint32_t>(slice);
            rq.origin_x = static_cast<uint32_t>(region.origin.x);
            rq.origin_y = static_cast<uint32_t>(region.origin.y);
            rq.origin_z = static_cast<uint32_t>(region.origin.z);
            rq.width = static_cast<uint32_t>(region.size.width);
            rq.height = static_cast<uint32_t>(region.size.height);
            rq.depth = tplan.region.depth;
            rq.bpp = _desc.bpe;
            rq.block_dim = _desc.blk_w ? _desc.blk_w : 1u;
            rq.tex_swizzle_mode = _surfaceLayout.swizzle_mode;
            rq.tile_swizzle = _surfaceLayout.tile_swizzle;
            rq.tex_is_linear = false;
            rq.tex_has_dcc = _surfaceLayout.gfx12_dcc_enabled;
            const auto routePlan = gm::native::hybrid::plan_buf_tex_blit_route(
                rq, _desc.is_depth, _desc.is_stencil, 1u);
            bool syncOk = true;
            if ([self gmIsIoAccelVram]) {
                syncOk = [self gmSyncIoAccelSeedWithSkipPageon:NO forWrite:YES error:nil] != NO;
            }
            bool copied = false;
            if (!syncOk) {
                copied = false;
            } else if (_rootLevel == 0u && _rootSlice == 0u &&
                routePlan.route == gm::native::hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow &&
                routePlan.tiled.valid()) {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                if (_core->runner) {
                    copied = _core->runner->run_sdma_tiled_sub_window(routePlan.tiled).ok;
                    if (copied) _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
                }
            }
            if (syncOk && !copied) {
                gm::native::mtl::CopyEnd image, bounce;
                image.texture = self;
                image.level = level;
                image.slice = slice;
                image.x = static_cast<uint32_t>(region.origin.x) / _desc.blk_w;
                image.y = static_cast<uint32_t>(region.origin.y) / _desc.blk_h;
                image.z = static_cast<uint32_t>(region.origin.z);
                bounce.mem = {bounceBo.gpu_va, tplan.bounce_row_pitch, bounceSlice};
                copied = (gm::native::mtl::submit_image_copy(
                              *_core, bounce, image,
                              {gm::native::copy::blocks(rq.width, _desc.blk_w),
                               gm::native::copy::blocks(rq.height, _desc.blk_h), rq.depth},
                              _desc.bpe) == nil);
                if (copied)
                    gm::native::mtl::NativeResProfileCounters::instance().tex_replace_sync_compute.fetch_add(
                        1ull, std::memory_order_relaxed);
            }
            if (copied && _core) {
                _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
            }
            if (copied && tplan.invalidates_hiz) {
                [self gmInvalidateHiZ];
            }
            if (copied && _hasIoSurface) {
                [self gmSyncToIoSurfaceWithError:nil];
            }
        }
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(bounceBo);
        }
        return;
    }
    if (!_bo.cpu || !_desc.prefer_linear) {
        return;
    }
    gm::native::mtl::ValidatedTexRegion vr;
    std::string err;
    if (gm::native::mtl::validate_texture_region(_desc, ri, true, vr, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return;
    }
    if ([self gmIsRepitchedShadow] &&
        (region.origin.x != 0 || region.origin.y != 0 ||
         region.size.width != _desc.width || region.size.height != _desc.height)) {
        [self gmSyncFromParentBuffer];
    }
    gm::native::mtl::copy_texture_region_cpu(
        [self gmCpuPointer], _linearLayout, _desc, vr, const_cast<void *>(pixelBytes), true, err);
    [self gmInvalidateHiZ];
    cpu_barrier_release();
    if (_core) {
        _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    }
    if (_hasIoSurface) {
        [self gmSyncToIoSurfaceWithError:nil];
    }
    if ([self gmIsRepitchedShadow]) {
        [self gmFlushRepitchToParentBuffer];
    }
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region
            mipmapLevel:level
                  slice:0
              withBytes:pixelBytes
            bytesPerRow:bytesPerRow
          bytesPerImage:0];
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice {
    if (!pixelBytes || _desc.storage_mode == gm::native::mtl::MtlStorageMode::Memoryless ||
        [self gmRootTexture]->_isProtectedIoSurface) {
        return;
    }
    if (![self gmWaitForPendingGpuWrites:nil]) return;
    if ([self gmIsIoAccelVram] && level == 0 && slice == 0 && region.size.depth == 1) {
        [self gmCopyRegion:region bytes:static_cast<uint8_t *>(pixelBytes) bytesPerRow:bytesPerRow toSurface:NO];
        return;
    }
    NSUInteger normalizedBpr = bytesPerRow, normalizedBpi = bytesPerImage;
    if (!normalize_cpu_texture_strides(_desc, region, normalizedBpr, normalizedBpi)) return;
    GarnetNativeTexture *rootForRead = [self gmRootTexture];
    if (rootForRead && [rootForRead gmHasIoSurface]) {
        if ([rootForRead gmIsIoAccelVram]) {
            uint64_t ftok = 0ull, fval = 0ull;
            (void)[rootForRead gmSyncIoAccelSeedWithSkipPageon:NO
                                                      forWrite:NO
                                                 outFenceToken:&ftok
                                                 outFenceValue:&fval
                                                         error:nil];
            if (ftok != 0ull && fval != 0ull && _core) {
                gm::native::NativeTimelineBackendOps tlOps{};
                const gm::native::NativeTimelineRoPage *tlRoPage = nullptr;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    if (_core->runner && _core->runner->is_initialized()) {
                        tlOps = _core->runner->timeline_backend();
                        tlRoPage = _core->runner->timeline_ro_page();
                    }
                }
                if (tlOps.import_token) {
                    gm::native::NativeTimelineEvent extEv;
                    std::string ierr;
                    if (extEv.import_shared(tlOps, ftok, ierr)) {
                        extEv.set_ro_page(tlRoPage);
                        (void)extEv.wait(fval, 5000000000ull, nullptr);
                    }
                }
            }
        } else if ([rootForRead gmIsIoSurfaceHostImport]) {
            (void)[rootForRead gmSyncHostImportFromIoSurfaceOverwrite:NO error:nil];
        } else {
            (void)[rootForRead gmSyncFromIoSurfaceWithError:nil];
        }
    }
    if (!_desc.prefer_linear && _surfaceLayout.valid && !_surfaceLayout.is_linear) {
        gm::native::mtl::TexRegionInput ri;
        ri.origin_x = region.origin.x;
        ri.origin_y = region.origin.y;
        ri.origin_z = region.origin.z;
        ri.width = region.size.width;
        ri.height = region.size.height;
        ri.depth = region.size.depth;
        ri.mip_level = level;
        ri.slice = slice;
        ri.bytes_per_row = normalizedBpr;
        ri.bytes_per_image = normalizedBpi;
        gm::native::mtl::TiledCpuTransferPlan tplan{};
        std::string terr;
        if (gm::native::mtl::plan_tiled_texture_cpu_transfer(
                _desc, ri, false, _surfaceLayout.gfx12_dcc_enabled, false, tplan, terr) !=
                gm::native::mtl::MtlStatus::Ok ||
            !_core) {
            return;
        }
        gm::native::NativeBuffer bounceBo{};
        {
            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
            if (!_core->runner || !_core->runner->is_initialized() ||
                !_core->runner->alloc_buffer(tplan.bounce_bytes, false, bounceBo, terr)) {
                return;
            }
        }
        if (bounceBo.cpu) {
            gm_native_blit_buf_tex_req_t rq{};
            rq.dir = GM_NATIVE_BLIT_TEX_TO_BUF;
            rq.buf_bo_id = bounceBo.gpu_va;
            rq.buf_gpu_va = bounceBo.gpu_va;
            rq.buf_offset = 0ull;
            rq.buf_len = bounceBo.size;
            rq.bytes_per_row = tplan.bounce_row_pitch;
            const uint64_t bounceSlice = static_cast<uint64_t>(tplan.bounce_row_pitch) *
                                         tplan.region.row_count;
            rq.bytes_per_image = bounceSlice;
            rq.tex_bo_id = _bo.gpu_va;
            rq.tex_gpu_va = _bo.gpu_va + _boOffset;
            rq.tex_width = _desc.width;
            rq.tex_height = _desc.height;
            rq.tex_depth = _desc.depth;
            rq.tex_array_layers = _desc.effective_slices;
            rq.mip_level = static_cast<uint32_t>(level);
            rq.array_slice = static_cast<uint32_t>(slice);
            rq.origin_x = static_cast<uint32_t>(region.origin.x);
            rq.origin_y = static_cast<uint32_t>(region.origin.y);
            rq.origin_z = static_cast<uint32_t>(region.origin.z);
            rq.width = static_cast<uint32_t>(region.size.width);
            rq.height = static_cast<uint32_t>(region.size.height);
            rq.depth = tplan.region.depth;
            rq.bpp = _desc.bpe;
            rq.block_dim = _desc.blk_w ? _desc.blk_w : 1u;
            rq.tex_swizzle_mode = _surfaceLayout.swizzle_mode;
            rq.tile_swizzle = _surfaceLayout.tile_swizzle;
            rq.tex_is_linear = false;
            rq.tex_has_dcc = _surfaceLayout.gfx12_dcc_enabled;
            const auto routePlan = gm::native::hybrid::plan_buf_tex_blit_route(
                rq, _desc.is_depth, _desc.is_stencil, 1u);
            bool copied = false;
            if (_rootLevel == 0u && _rootSlice == 0u &&
                routePlan.route == gm::native::hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow &&
                routePlan.tiled.valid()) {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                if (_core->runner) {
                    copied = _core->runner->run_sdma_tiled_sub_window(routePlan.tiled).ok;
                    if (copied) _core->gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
                }
            }
            if (!copied) {
                gm::native::mtl::CopyEnd image, bounce;
                image.texture = self;
                image.level = level;
                image.slice = slice;
                image.x = static_cast<uint32_t>(region.origin.x) / _desc.blk_w;
                image.y = static_cast<uint32_t>(region.origin.y) / _desc.blk_h;
                image.z = static_cast<uint32_t>(region.origin.z);
                bounce.mem = {bounceBo.gpu_va, tplan.bounce_row_pitch, bounceSlice};
                copied = (gm::native::mtl::submit_image_copy(
                              *_core, image, bounce,
                              {gm::native::copy::blocks(rq.width, _desc.blk_w),
                               gm::native::copy::blocks(rq.height, _desc.blk_h), rq.depth},
                              _desc.bpe) == nil);
            }
            if (copied) {
                cpu_barrier_acquire();
                const auto *src = static_cast<const uint8_t *>(bounceBo.cpu);
                auto *dst = static_cast<uint8_t *>(pixelBytes);
                const bool xr10Read = gm::native::xr10::is_xr10_mtl_format(_desc.pixel_format);
                for (uint32_t z = 0u; z < tplan.region.depth; ++z) {
                    for (uint64_t r = 0ull; r < tplan.region.row_count; ++r) {
                        const uint8_t *srow = src + static_cast<uint64_t>(z) * bounceSlice +
                                              r * tplan.bounce_row_pitch;
                        uint8_t *drow = dst + static_cast<uint64_t>(z) * tplan.region.src_image_stride +
                                        r * tplan.region.src_row_stride;
                        if (xr10Read) {
                            gm::native::xr10::transcode_rgba16f_row_to_xr10(
                                _desc.pixel_format, srow, drow, tplan.region.width);
                        } else {
                            std::memcpy(drow, srow, static_cast<size_t>(tplan.region.row_copy_bytes));
                        }
                    }
                }
            }
        }
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(bounceBo);
        }
        return;
    }
    if (!_bo.cpu || !_desc.prefer_linear) {
        return;
    }
    cpu_barrier_acquire();
    gm::native::mtl::TexRegionInput ri;
    ri.origin_x = region.origin.x;
    ri.origin_y = region.origin.y;
    ri.origin_z = region.origin.z;
    ri.width = region.size.width;
    ri.height = region.size.height;
    ri.depth = region.size.depth;
    ri.mip_level = level;
    ri.slice = slice;
    ri.bytes_per_row = normalizedBpr;
    ri.bytes_per_image = normalizedBpi;
    gm::native::mtl::ValidatedTexRegion vr;
    std::string err;
    if (gm::native::mtl::validate_texture_region(_desc, ri, true, vr, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return;
    }
    if ([self gmIsRepitchedShadow]) {
        [self gmSyncFromParentBuffer];
    }
    gm::native::mtl::copy_texture_region_cpu(
        [self gmCpuPointer], _linearLayout, _desc, vr, pixelBytes, false, err);
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes
       bytesPerRow:bytesPerRow
     bytesPerImage:0
        fromRegion:region
       mipmapLevel:level
             slice:0];
}

/* ---- Texture views ---- */
- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:self.textureType
                                        levels:NSMakeRange(0, self.mipmapLevelCount)
                                        slices:NSMakeRange(0, _desc.effective_slices)];
}

- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                 textureType:(MTLTextureType)textureType
                                      levels:(NSRange)levelRange
                                      slices:(NSRange)sliceRange {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:textureType
                                        levels:levelRange
                                        slices:sliceRange
                                       swizzle:gm_identity_swizzle()];
}

- (nullable id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                 textureType:(MTLTextureType)textureType
                                      levels:(NSRange)levelRange
                                      slices:(NSRange)sliceRange
                                     swizzle:(MTLTextureSwizzleChannels)swizzle {
    if (!gm_swizzle_valid(swizzle)) {
        return nil;
    }
    MTLTextureSwizzleChannels composed = gm_compose_swizzle(_swizzle, swizzle);
    gm::native::mtl::TexViewInput vi;
    vi.view_format = static_cast<uint32_t>(pixelFormat);
    vi.view_type = static_cast<uint64_t>(textureType);
    vi.level_start = levelRange.location;
    vi.level_count = levelRange.length;
    vi.slice_start = sliceRange.location;
    vi.slice_count = sliceRange.length;
    gm::native::mtl::ValidatedTexDesc vdesc;
    std::string err;
    if (gm::native::mtl::validate_texture_view(_desc, vi, vdesc, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }
    /* Match Metal / garnet_swizzle.h: a swizzled view of an RT|Read or RW parent is valid
     * for sampling; refuse parents without ShaderRead and strip write/RT on the view. */
    if (!gm_swizzle_is_identity(composed)) {
        if (_desc.usage != MTLTextureUsageUnknown && !(_desc.usage & MTLTextureUsageShaderRead)) {
            return nil;
        }
        if (vdesc.texture_type == gm::native::mtl::MtlTextureType::TexBuffer) {
            return nil;
        }
        vdesc.usage &= ~(static_cast<uint64_t>(MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget));
    }
    return [[GarnetNativeTexture alloc] initViewFromParent:self
                                                  viewDesc:vdesc
                                                levelStart:_rootLevel + levelRange.location
                                                sliceStart:_rootSlice + sliceRange.location
                                                   swizzle:composed];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeSamplerState
 * ------------------------------------------------------------------------- */

uint32_t gm_iosurface_fourcc_for_format(uint32_t mtl_fmt) { return iosurface_fourcc_from_mtl_fmt(mtl_fmt); }

id _Nullable gm_sampler_with_lod(id _Nullable sampler, float lodMin, float lodMax,
                                 const float * _Nullable bias) {
    if (![sampler isKindOfClass:GarnetNativeSamplerState.class]) return sampler;
    return [(GarnetNativeSamplerState *)sampler gmVariantWithLodMin:lodMin max:lodMax bias:bias] ?: sampler;
}

/* Sampler descriptor settings without a public declaration. */
@protocol GarnetNativeSamplerSettings
- (NSUInteger)borderColorSPI;
- (uint32_t)customBorderColorValue_0;
- (uint32_t)customBorderColorValue_1;
- (uint32_t)customBorderColorValue_2;
- (uint32_t)customBorderColorValue_3;
- (BOOL)forceSeamsOnCubemapFiltering;
@end

/* Reads one of them, 0 when the system does not have it. */
static uint64_t sampler_setting(MTLSamplerDescriptor *d, SEL sel) {
    NSMethodSignature *sig = [d respondsToSelector:sel] ? [d methodSignatureForSelector:sel] : nil;
    if (!sig || sig.numberOfArguments != 2u) return 0u;
    if (sig.methodReturnLength == 8u) return ((uint64_t (*)(id, SEL))objc_msgSend)(d, sel);
    if (sig.methodReturnLength == 4u) return ((uint32_t (*)(id, SEL))objc_msgSend)(d, sel);
    return ((uint8_t (*)(id, SEL))objc_msgSend)(d, sel);
}

@implementation GarnetNativeSamplerState {
    uint32_t _sqSamp[4];
    gm::native::NativeSamplerDesc _desc;
    std::shared_ptr<gm::native::BorderColorTable::Ref> _borderColor;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLSamplerDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newSamplerStateWithDescriptor requires MTLSamplerDescriptor");
        }
        return nil;
    }
    MTLSamplerDescriptor *sd = static_cast<MTLSamplerDescriptor *>(descriptor);
    gm::native::mtl::SamplerDescInput in;
    in.s_address_mode = static_cast<uint32_t>(sd.sAddressMode);
    in.t_address_mode = static_cast<uint32_t>(sd.tAddressMode);
    in.r_address_mode = static_cast<uint32_t>(sd.rAddressMode);
    in.min_filter = static_cast<uint32_t>(sd.minFilter);
    in.mag_filter = static_cast<uint32_t>(sd.magFilter);
    in.mip_filter = static_cast<uint32_t>(sd.mipFilter);
    in.max_anisotropy = static_cast<uint64_t>(sd.maxAnisotropy);
    in.lod_min_clamp = sd.lodMinClamp;
    in.lod_max_clamp = sd.lodMaxClamp;
    in.compare_function = static_cast<uint32_t>(sd.compareFunction);
    in.border_color = static_cast<uint32_t>(sd.borderColor);
    /* The wider setting knows a fourth kind, a color of the caller's choice. */
    const uint64_t borderKind = sampler_setting(sd, @selector(borderColorSPI));
    const uint64_t kCustomBorder = static_cast<uint64_t>(gm::native::SamplerBorderColor::Custom);
    const bool customBorder = borderKind == kCustomBorder || in.border_color == kCustomBorder;
    if (customBorder) in.border_color = 0u;
    in.normalized_coords = sd.normalizedCoordinates ? true : false;
    if (@available(macOS 26.0, *)) {
        in.lod_bias = sd.lodBias;
        in.reduction_mode = static_cast<uint32_t>(sd.reductionMode);
    }

    std::string err;
    const auto vst = gm::native::mtl::validate_sampler_desc(in, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    gm::native::NativeSamplerDesc ns;
    ns.s_address_mode = static_cast<gm::native::SamplerAddressMode>(in.s_address_mode);
    ns.t_address_mode = static_cast<gm::native::SamplerAddressMode>(in.t_address_mode);
    ns.r_address_mode = static_cast<gm::native::SamplerAddressMode>(in.r_address_mode);
    ns.min_filter = static_cast<gm::native::SamplerMinMagFilter>(in.min_filter);
    ns.mag_filter = static_cast<gm::native::SamplerMinMagFilter>(in.mag_filter);
    ns.mip_filter = static_cast<gm::native::SamplerMipFilter>(in.mip_filter);
    ns.max_anisotropy = static_cast<uint32_t>(in.max_anisotropy);
    ns.lod_min_clamp = in.lod_min_clamp;
    ns.lod_max_clamp = in.lod_max_clamp;
    ns.compare_enable = (in.compare_function != 0u);
    ns.compare_function = static_cast<gm::native::CompareFunction>(in.compare_function);
    ns.border_color = static_cast<gm::native::SamplerBorderColor>(in.border_color);
    ns.normalized_coords = in.normalized_coords;
    ns.lod_bias = in.lod_bias;
    ns.reduction_mode = static_cast<gm::native::SamplerReductionMode>(in.reduction_mode);
    ns.cube_seams = sampler_setting(sd, @selector(forceSeamsOnCubemapFiltering)) != 0u;
    if (customBorder && core->runner && core->runner->border_colors()) {
        const gm::native::BorderColorTable::Color color = {
            static_cast<uint32_t>(sampler_setting(sd, @selector(customBorderColorValue_0))),
            static_cast<uint32_t>(sampler_setting(sd, @selector(customBorderColorValue_1))),
            static_cast<uint32_t>(sampler_setting(sd, @selector(customBorderColorValue_2))),
            static_cast<uint32_t>(sampler_setting(sd, @selector(customBorderColorValue_3)))};
        _borderColor = core->runner->border_colors()->acquire(color);
        if (!_borderColor) {
            if (error) *error = gm::native::mtl::make_native_objc_error(4, @"too many different sampler border colors");
            return nil;
        }
        ns.border_color = gm::native::SamplerBorderColor::Custom;
        ns.border_color_index = _borderColor->index();
    }

    std::memset(_sqSamp, 0, sizeof(_sqSamp));
    if (core->surfaceCtxReady) {
        if (!core->surfaceCtx.build_sampler_descriptor(ns, _sqSamp, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"build_sampler_descriptor failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    _desc = ns;
    _core = core;
    _device = device;
    _label = [sd.label copy];
    _supportArgumentBuffers = sd.supportArgumentBuffers;
    return self;
}

- (nullable GarnetNativeSamplerState *)gmVariantWithLodMin:(float)lodMin max:(float)lodMax
                                                      bias:(const float * _Nullable)bias {
    gm::native::NativeSamplerDesc desc = _desc;
    desc.lod_min_clamp = lodMin;
    desc.lod_max_clamp = lodMax;
    if (bias) desc.lod_bias = *bias;
    if (desc.lod_min_clamp == _desc.lod_min_clamp && desc.lod_max_clamp == _desc.lod_max_clamp &&
        desc.lod_bias == _desc.lod_bias)
        return self;
    GarnetNativeSamplerState *out = [[GarnetNativeSamplerState alloc] init];
    std::string err;
    if (!_core || !_core->surfaceCtxReady ||
        !_core->surfaceCtx.build_sampler_descriptor(desc, out->_sqSamp, err))
        return nil;
    out->_desc = desc;
    out->_borderColor = _borderColor;
    out->_core = _core;
    out->_device = _device;
    out->_label = _label;
    out->_supportArgumentBuffers = _supportArgumentBuffers;
    return out;
}

- (GarnetNativeSamplerState *)gmStandIn {
    GarnetNativeSamplerState *out = [[GarnetNativeSamplerState alloc] init];
    std::memcpy(out->_sqSamp, _sqSamp, sizeof(_sqSamp));
    out->_desc = _desc;
    out->_borderColor = _borderColor;
    out->_supportArgumentBuffers = _supportArgumentBuffers;
    out->_device = _device; /* weak; Metal 4 tables bind this object, so encoders must accept it */
    return out;             /* No core: the core keeps this object. */
}

- (void)gmCopySqImgSamp:(uint32_t *)outDesc4 {
    if (outDesc4) {
        std::memcpy(outDesc4, _sqSamp, sizeof(_sqSamp));
    }
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeDepthStencilState
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeDepthStencilState {
    gm_native_gfx_depth_stencil_state_t _state;
}

- (MTLResourceID)gpuResourceID {
    MTLResourceID rid;
    rid._impl = reinterpret_cast<uint64_t>((__bridge void *)self);
    return rid;
}

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                             descriptor:(id)descriptor
                                  error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!descriptor || ![descriptor isKindOfClass:[MTLDepthStencilDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newDepthStencilStateWithDescriptor requires MTLDepthStencilDescriptor");
        }
        return nil;
    }
    MTLDepthStencilDescriptor *dsd = static_cast<MTLDepthStencilDescriptor *>(descriptor);
    gm::native::mtl::DepthStencilDescInput in;
    in.depth_compare_func = static_cast<uint64_t>(dsd.depthCompareFunction);
    in.depth_write_enable = dsd.depthWriteEnabled ? true : false;
    if (dsd.frontFaceStencil) {
        in.has_front_stencil = true;
        in.front_stencil.compare_func = static_cast<uint64_t>(dsd.frontFaceStencil.stencilCompareFunction);
        in.front_stencil.fail_op = static_cast<uint64_t>(dsd.frontFaceStencil.stencilFailureOperation);
        in.front_stencil.depth_fail_op = static_cast<uint64_t>(dsd.frontFaceStencil.depthFailureOperation);
        in.front_stencil.pass_op = static_cast<uint64_t>(dsd.frontFaceStencil.depthStencilPassOperation);
        in.front_stencil.read_mask = dsd.frontFaceStencil.readMask;
        in.front_stencil.write_mask = dsd.frontFaceStencil.writeMask;
    }
    if (dsd.backFaceStencil) {
        in.has_back_stencil = true;
        in.back_stencil.compare_func = static_cast<uint64_t>(dsd.backFaceStencil.stencilCompareFunction);
        in.back_stencil.fail_op = static_cast<uint64_t>(dsd.backFaceStencil.stencilFailureOperation);
        in.back_stencil.depth_fail_op = static_cast<uint64_t>(dsd.backFaceStencil.depthFailureOperation);
        in.back_stencil.pass_op = static_cast<uint64_t>(dsd.backFaceStencil.depthStencilPassOperation);
        in.back_stencil.read_mask = dsd.backFaceStencil.readMask;
        in.back_stencil.write_mask = dsd.backFaceStencil.writeMask;
    }

    std::string err;
    const auto st = gm::native::mtl::encode_depth_stencil_state(in, _state, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(st), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    _device = device;
    _label = [dsd.label copy];
    return self;
}

- (const gm_native_gfx_depth_stencil_state_t &)gmState {
    return _state;
}

@end

