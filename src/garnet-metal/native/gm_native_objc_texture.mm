/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_texture.mm - Pure-native Objective-C++ MTLTexture,
 * MTLSamplerState, MTLDepthStencilState, IOSurface-backed texture sync, and
 * texture<->buffer / texture<->texture blit implementations.
 */
#import "gm_native_objc_texture.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_shell.h"
#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "gm_native_hybrid_blit.h"

#include <algorithm>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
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
    d.allow_dcc = (v.storage_mode == gm::native::mtl::MtlStorageMode::Private) && !v.prefer_linear;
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
    default:   return 0u;
    }
}

static void cpu_barrier_release() {
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void cpu_barrier_acquire() {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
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

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeTexture
 * ------------------------------------------------------------------------- */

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
    BOOL _ownsBO;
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
    id _ioAccelAnchorTexture;
    gm::native::IoAccelVramSurfaceState _ioAccelState;
    std::mutex _ioAccelStateMu;
    BOOL _isIoSurfaceHostImport;
    /* CPU mirror of an IOSurface (root texture only). */
    std::mutex _iosMirrorMu;
    uint32_t _iosMirrorWrites; /* GPU writes not copied to the surface yet */
    uint32_t _iosMirrorSeed;   /* surface seed the mirror matches */
    BOOL _iosMirrorSynced;
    gm::native::NativePurgeableTracker _purgeableState;
    std::mutex _purgeableMu;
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

static inline bool gm_swizzle_allowed(MTLTextureSwizzleChannels s, uint64_t usage, bool is_view,
                                      uint64_t texture_type) {
    if (!gm_swizzle_valid(s)) return false;
    if (gm_swizzle_is_identity(s)) return true;
    if (texture_type == MTLTextureTypeTextureBuffer) return false;
    if (!is_view && usage == MTLTextureUsageUnknown) return false;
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
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);
    in.iosurface_backed = (surface != nullptr);

    std::string err;
    const auto vst = gm::native::mtl::validate_texture_desc(in, core->maxWorkingSetBytes, _desc, err);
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
        if (!gm_swizzle_allowed(reqSwz, in.usage, false, in.texture_type)) {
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
        if (iosW < _desc.width || iosH < _desc.height ||
            bpr < static_cast<uint64_t>(_desc.width) * _desc.bpe) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"IOSurface dimensions or bytesPerRow smaller than MTLTextureDescriptor");
            }
            return nil;
        }

        const bool isWs = gm::native::mtl::is_current_process_window_server();
        const bool zeroCopyOn = gm::native::native_iosurface_zerocopy_ready(
            isWs, std::getenv(gm::native::kIosurfaceZeroCopyEnvVar));
        gm::native::IoSurfaceDesc iosDesc;
        iosDesc.iosurface_id = IOSurfaceGetID(surface);
        const uint32_t fourcc = IOSurfaceGetPixelFormat(surface);
        iosDesc.fourcc = fourcc ? fourcc : iosurface_fourcc_from_mtl_fmt(_desc.pixel_format);
        iosDesc.mtl_format = to_surface_pixel_format(_desc.pixel_format);
        iosDesc.width = _desc.width;
        iosDesc.height = _desc.height;
        iosDesc.bytes_per_row = bpr;
        iosDesc.bytes_per_elem = _desc.bpe;
        iosDesc.plane_count = static_cast<uint32_t>(planeCount);
        iosDesc.plane_index = static_cast<uint32_t>(plane);
        iosDesc.mtl_usage = static_cast<uint32_t>(_desc.usage);
        iosDesc.alloc_size = static_cast<uint64_t>(allocSize);
        iosDesc.is_scanout = true;
        iosDesc.allow_tiled = zeroCopyOn;
        iosDesc.allow_dcc = zeroCopyOn;
        iosDesc.prefer_dcc_128b = zeroCopyOn;
        iosDesc.enforce_displayable_fourcc = zeroCopyOn;
        iosDesc.protection_options = query_iosurface_protection_options(surface);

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

        /* Opt-in pure-native ioaccel_vram zero-copy path (default OFF; WS always OFF). */
        if (zeroCopyOn && core->surfaceCtxReady &&
            _iosPlan.path == gm::native::IoSurfaceBackingPath::IoAccelVram &&
            iosDesc.iosurface_id != 0u) {
            const uint64_t nowNs = ioaccel_monotonic_now_ns();
            const bool wantStorage = (_desc.usage & gm::native::kMtlTexUsageShaderWrite) != 0u;
            const bool wantDcc = _iosPlan.dml.dcc_enabled;
            const uint32_t usageKey =
                gm::native::ioaccel_neg_usage_key(iosDesc.mtl_usage, wantStorage, wantDcc);
            core->ioAccelVramCache.set_cap_bytes(
                isWs ? gm::native::kIoAccelVramCacheCapWsBytes
                     : gm::native::kIoAccelVramCacheCapAppBytes);
            const bool negHit = core->ioAccelNegCache.contains(
                iosDesc.iosurface_id, iosDesc.width, iosDesc.height, iosDesc.bytes_per_row,
                usageKey, nowNs);
            const bool admitted = !negHit &&
                core->ioAccelVramCache.record_sighting_and_should_admit(
                    iosDesc.iosurface_id, iosDesc.width, iosDesc.height, iosDesc.bytes_per_row,
                    _iosPlan.dml.min_bo_bytes, nowNs);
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
                                    &linPitchPx, &linSliceBytes)) {
                                if (impLayout.is_linear) {
                                    impLayout.surf_pitch = linPitchPx;
                                    impLayout.surf_size = linSliceBytes;
                                    impLayout.surf_slice_size = linSliceBytes;
                                    impLayout.total_size = linSliceBytes;
                                }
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
                                    _bo = importedBo;
                                    _ownsBO = YES;
                                    _surfaceLayout = impLayout;
                                    _desc.prefer_linear = impLayout.is_linear;
                                    const uint32_t linAlign =
                                        _desc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
                                    std::string lerr;
                                    (void)gm::native::mtl::compute_linear_texture_layout(
                                        _desc, linAlign, _linearLayout, lerr);
                                    if (impLayout.is_linear && !_linearLayout.mips.empty()) {
                                        _linearLayout.mips[0].pitch_bytes = outRec.vram_pitch;
                                        _linearLayout.mips[0].slice_bytes = linSliceBytes;
                                        _linearLayout.mips[0].total_bytes = linSliceBytes;
                                        _linearLayout.slice_stride_bytes = linSliceBytes;
                                        _linearLayout.total_bytes = linSliceBytes;
                                    }
                                    _isIoAccelVram = YES;
                                    _ioAccelAnchorTexture = anchorTex;
                                    _ioAccelState = st;
                                    _core = std::move(core);
                                    _device = device;
                                    _framebufferOnly = NO;
                                    _label = nil;
                                    importedOk = true;
                                    return self;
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
                    core->ioAccelVramCache.invalidate(iosDesc.iosurface_id);
                    const uint64_t ttlNs =
                        (importStatusCode == 7u) ? gm::native::kIoAccelNegUnsupportedTtlNs
                                                 : gm::native::kIoAccelNegTransientTtlNs;
                    core->ioAccelNegCache.record(
                        iosDesc.iosurface_id, iosDesc.width, iosDesc.height, iosDesc.bytes_per_row,
                        usageKey, ttlNs, nowNs);
                }
            }
        }

        /* Opt-in host_import NoCopy fallback for multi-plane or unaligned/rejected-from-ioaccel
         * IOSurfaces when not Rejected (e.g. ProtectedSurface), page-aligned, 256B/bpe aligned,
         * and <= 256 MiB. Uses transient kIOSurfaceLockReadOnly only while pinning pages. */
        if (zeroCopyOn && _hasIoSurface && _iosurface &&
            _iosPlan.path != gm::native::IoSurfaceBackingPath::Rejected &&
            (_iosPlan.path == gm::native::IoSurfaceBackingPath::HostImport ||
             gm::native::iosurface_host_import_allowed(
                 _iosPlan.path, static_cast<uint64_t>(allocSize),
                 static_cast<uint32_t>(bpr), _desc.bpe, 4096u))) {
            const bool readOnly =
                ((_desc.usage & (gm::native::kMtlTexUsageShaderWrite |
                                 gm::native::kMtlTexUsageRenderTarget)) == 0u);
            if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
                void *base = IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
                const size_t lockedAlloc = IOSurfaceGetAllocSize(_iosurface);
                const uintptr_t surfBase =
                    reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(_iosurface));
                const uintptr_t planeBase = reinterpret_cast<uintptr_t>(base);
                const uint64_t rowBytes = static_cast<uint64_t>(_desc.width) * _desc.bpe;
                const uint64_t span =
                    (static_cast<uint64_t>(_desc.height - 1u) * _iosBytesPerRow) + rowBytes;
                size_t planeOff = 0u;
                uint32_t linPitchPx = 0u;
                uint64_t linSliceBytes = 0ull;
                bool hostOk = false;
                gm::native::NativeBuffer hostBo{};
                gm::native::NativeSurfaceLayout impLayout{};
                if (base &&
                    gm::native::iosurface_host_import_allowed(
                        _iosPlan.path, static_cast<uint64_t>(lockedAlloc),
                        static_cast<uint32_t>(_iosBytesPerRow), _desc.bpe, planeBase) &&
                    gm::native::iosurface_locked_plane_bounds_ok(
                        surfBase, planeBase, span, lockedAlloc, &planeOff)) {
                    const uint64_t importBytes =
                        static_cast<uint64_t>(lockedAlloc) - static_cast<uint64_t>(planeOff);
                    std::string herr;
                    bool layoutOk = gm::native::validate_ioaccel_vram_layout_bounds(
                        true, _desc.width, _desc.height, _desc.bpe, 0ull,
                        static_cast<uint32_t>(_iosBytesPerRow), importBytes,
                        &linPitchPx, &linSliceBytes);
                    if (layoutOk && core->surfaceCtxReady) {
                        gm::native::NativeTextureDesc impDesc = make_native_tex_desc(_desc);
                        impDesc.linear = true;
                        impDesc.force_sw_64kb_2d = false;
                        impDesc.allow_dcc = false;
                        impDesc.scanout = true;
                        layoutOk = core->surfaceCtx.compute_layout(impDesc, impLayout, herr);
                        if (layoutOk) {
                            impLayout.surf_pitch = linPitchPx;
                            impLayout.surf_size = linSliceBytes;
                            impLayout.surf_slice_size = linSliceBytes;
                            impLayout.total_size = linSliceBytes;
                            impLayout.gfx12_dcc_enabled = false;
                            impLayout.dcc_max_compressed_block_size = 0u;
                        }
                    }
                    if (layoutOk && importBytes >= span) {
                        std::lock_guard<std::mutex> runLock(core->runnerMutex);
                        if (core->runner && core->runner->is_initialized()) {
                            hostOk = core->runner->import_host_buffer(
                                base, importBytes, readOnly, hostBo, herr);
                        }
                    }
                }
                /* Always release the transient read-only lock immediately after pinning pages. */
                IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
                if (hostOk) {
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
                    _bo = hostBo;
                    _ownsBO = YES;
                    _isIoSurfaceHostImport = YES;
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
        _surfaceLayout.gfx12_dcc_enabled = false;
        _surfaceLayout.dcc_max_compressed_block_size = 0u;
    }

    uint64_t allocBytes = _linearLayout.total_bytes;
    if (_surfaceLayout.valid && _surfaceLayout.total_size > allocBytes) {
        allocBytes = _surfaceLayout.total_size;
    }
    allocBytes = std::max<uint64_t>(allocBytes, 4096ull);
    const bool isPrivate = (_desc.storage_mode == gm::native::mtl::MtlStorageMode::Private);
    const bool isSharedDefault =
        (_desc.storage_mode == gm::native::mtl::MtlStorageMode::Shared &&
         _desc.cpu_cache == gm::native::mtl::MtlCpuCacheMode::DefaultCache);
    /* Non-ioaccel_vram IOSurface linear mirrors and Shared(DefaultCache) stay in GTT
     * on both Full-BAR and Small-BAR to prevent Issue #21 WC BAR0 CPU readback cliffs. */
    const bool preferVram =
        !_hasIoSurface &&
        (isPrivate || (!isSharedDefault && core->barInfo.bar_class == gm::native::BarClass::FullBar));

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
        if (isPrivate) {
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
        if (ok && (!isPrivate || !_bo.has_gfx12_dcc) && _surfaceLayout.valid) {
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
        _surfaceLayout.gfx12_dcc_enabled = false;
        _surfaceLayout.dcc_max_compressed_block_size = 0u;
    }
    _core = std::move(core);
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
    _ownsBO = NO;
    _surfaceLayout = parent->_surfaceLayout;
    _iosurface = parent->_iosurface;
    if (_iosurface) {
        CFRetain(_iosurface);
    }
    _iosurfacePlane = parent->_iosurfacePlane;
    _iosBytesPerRow = parent->_iosBytesPerRow;
    _hasIoSurface = parent->_hasIoSurface;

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
    const auto vst = gm::native::mtl::validate_texture_desc(in, core->maxWorkingSetBytes, _desc, err);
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
        if (!gm_swizzle_allowed(reqSwz, in.usage, false, in.texture_type)) {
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
        if (!gm_swizzle_allowed(reqSwz, in.usage, false, in.texture_type)) {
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
        if (!gm_swizzle_allowed(reqSwz, in.usage, false, in.texture_type)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"invalid or incompatible buffer MTLTextureDescriptor.swizzle");
            }
            return nil;
        }
        _swizzle = reqSwz;
    }
    const bool texelBuffer = in.texture_type == static_cast<uint64_t>(MTLTextureTypeTextureBuffer);
    std::string err;
    const auto vst = gm::native::mtl::validate_texture_desc(in, core->maxWorkingSetBytes, _desc, err);
    if (vst != gm::native::mtl::MtlStatus::Ok ||
        (_desc.texture_type != gm::native::mtl::MtlTextureType::Tex2D && !texelBuffer) ||
        _desc.mipmap_levels != 1u || _desc.array_length != 1u || _desc.bpe == 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, err.empty() ? @"buffer-backed texture requires 2D single-mip descriptor"
                               : [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    const uint64_t minRow = static_cast<uint64_t>(_desc.width) * _desc.bpe;
    if (texelBuffer && !bytesPerRow) bytesPerRow = minRow;
    if (bytesPerRow < minRow || (bytesPerRow % _desc.bpe) != 0u || _desc.height == 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid buffer texture bytesPerRow");
        }
        return nil;
    }
    const uint64_t rowCount = static_cast<uint64_t>(_desc.height);
    if (rowCount - 1u > (UINT64_MAX - minRow) / bytesPerRow) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"buffer texture size overflow");
        }
        return nil;
    }
    const uint64_t needed = (rowCount - 1u) * bytesPerRow + minRow;
    if (offset > subBO.size || needed > subBO.size - offset) {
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
    mip.pitch_bytes = static_cast<uint32_t>(bytesPerRow);
    mip.slice_bytes = static_cast<uint64_t>(bytesPerRow) * rowCount;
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
        /* The caller, not the surface library, chose the row pitch. */
        _surfaceLayout.surf_pitch = static_cast<uint32_t>(bytesPerRow / _desc.bpe);
        _surfaceLayout.surf_size = _surfaceLayout.surf_slice_size = _surfaceLayout.total_size = mip.slice_bytes;
        _surfaceLayout.gfx12_dcc_enabled = false;
        _surfaceLayout.dcc_max_compressed_block_size = 0u;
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
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_hizMetaBO);
        }
        _ownsHiZMetaBO = NO;
    }
    if (!_parentTexture && _parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmReleaseAllocHandle:_heapHandle];
        _heapHandle = 0ull;
        _parentHeap = nil;
    } else if (_ownsBO && _core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
    }
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}

- (nullable id)heap { return _parentHeap; }
- (NSUInteger)heapOffset { return _heapOffset; }
- (NSUInteger)allocatedSize { return static_cast<NSUInteger>(_bo.size); }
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
- (MTLTextureUsage)usage { return static_cast<MTLTextureUsage>(_desc.usage); }
- (MTLStorageMode)storageMode { return static_cast<MTLStorageMode>(_desc.storage_mode); }
- (MTLCPUCacheMode)cpuCacheMode { return static_cast<MTLCPUCacheMode>(_desc.cpu_cache); }
- (MTLResourceOptions)resourceOptions {
    return (static_cast<MTLResourceOptions>(_desc.storage_mode) << 4) |
           static_cast<MTLResourceOptions>(_desc.cpu_cache);
}
- (nullable GarnetNativeTexture *)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return _parentTexture ? _rootLevel - _parentTexture->_rootLevel : 0u; }
- (NSUInteger)parentRelativeSlice { return _parentTexture ? _rootSlice - _parentTexture->_rootSlice : 0u; }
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
- (uint64_t)gmBaseGpuVA { return _bo.gpu_va + _viewOffsetBytes; }
- (uint64_t)gmAllocationSize { return _bo.size; }
- (nullable void *)gmCpuPointer {
    if (!_bo.cpu) return nullptr;
    return static_cast<uint8_t *>(_bo.cpu) + _viewOffsetBytes;
}
- (BOOL)gmIsLinear { return _desc.prefer_linear ? YES : NO; }
- (BOOL)gmHasIoSurface { return _hasIoSurface; }
/* Only buffer-backed textures inherit a read-only mapping; IOSurface imports stay GPU-writable. */
- (BOOL)gmIsReadOnly {
    return _parentTexture ? [_parentTexture gmIsReadOnly] : [_parentBuffer gmIsReadOnly];
}
- (BOOL)gmHasHiZ {
    if (_parentTexture) return [_parentTexture gmHasHiZ];
    return (_surfaceLayout.valid && _surfaceLayout.has_hiz && _surfaceLayout.hiz_size > 0u &&
            _hizMetaBO.gpu_va != 0ull) ? YES : NO;
}
- (uint64_t)gmHiZGpuVA {
    if (_parentTexture) return [_parentTexture gmHiZGpuVA];
    if (!_surfaceLayout.valid || !_surfaceLayout.has_hiz) return 0ull;
    return _bo.gpu_va + _surfaceLayout.hiz_offset;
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
    vd.allow_dcc = _surfaceLayout.gfx12_dcc_enabled;
    vd.swizzle.r = static_cast<gm::native::SwizzleChannel>(_swizzle.red);
    vd.swizzle.g = static_cast<gm::native::SwizzleChannel>(_swizzle.green);
    vd.swizzle.b = static_cast<gm::native::SwizzleChannel>(_swizzle.blue);
    vd.swizzle.a = static_cast<gm::native::SwizzleChannel>(_swizzle.alpha);
    std::string err;
    uint32_t built[8] = {};
    if (!_core->surfaceCtx.build_image_descriptor(_surfaceLayout, _bo.gpu_va, vd, built, err)) {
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
    if (!root->_isIoAccelVram) return NO;
    std::lock_guard<std::mutex> lock(root->_ioAccelStateMu);
    return root->_ioAccelState.consume_gl2_inv() ? YES : NO;
}

- (BOOL)gmSyncIoAccelSeedWithSkipPageon:(BOOL)skipPageon
                               forWrite:(BOOL)forWrite
                                  error:(NSError * _Nullable * _Nullable)error {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root != self) {
        return [root gmSyncIoAccelSeedWithSkipPageon:skipPageon forWrite:forWrite error:error];
    }
    if (error) *error = nil;
    if (!_isIoAccelVram || !_iosurface || !_core) {
        return NO;
    }
    IoAccelResSyncInWire inRec = {};
    inRec.op = gm::native::kIoAccelSyncOpSyncSeed;
    inRec.flags = gm::native::IoAccelVramSurfaceState::build_sync_seed_flags(
        skipPageon != NO, forWrite != NO);
    {
        std::lock_guard<std::mutex> lock(_ioAccelStateMu);
        inRec.iosurface_id = _ioAccelState.iosurface_id;
        inRec.ioaccel_resource_id = _ioAccelState.ioaccel_resource_id;
    }
    inRec.cur_seed = IOSurfaceGetSeed(_iosurface);

    IoAccelResSyncOutWire outRec = {};
    size_t outSz = sizeof(outRec);
    std::string serr;
    bool ok = false;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            ok = _core->runner->call_kext_struct(
                gm::native::kIoAccelResSyncStateSelector,
                &inRec, sizeof(inRec), &outRec, &outSz, serr);
        }
    }
    if (!ok || outSz != sizeof(outRec) || outRec.status != 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ioaccel_vram SYNC_SEED failed (status=%u): %s",
                                              outRec.status, serr.c_str()]);
        }
        return NO;
    }
    std::lock_guard<std::mutex> lock(_ioAccelStateMu);
    _ioAccelState.apply_sync_seed_result(outRec.flags, outRec.synced_seed);
    if (forWrite) {
        _ioAccelState.note_gpu_write_submitted();
    }
    return YES;
}

- (BOOL)gmPublishIoAccelWriteWithError:(NSError * _Nullable * _Nullable)error {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (root != self) {
        return [root gmPublishIoAccelWriteWithError:error];
    }
    if (error) *error = nil;
    if (!_isIoAccelVram || !_iosurface || !_core) {
        return NO;
    }
    IoAccelResSyncInWire inRec = {};
    inRec.op = gm::native::kIoAccelSyncOpPublishWrite;
    inRec.flags = 0u;
    {
        std::lock_guard<std::mutex> lock(_ioAccelStateMu);
        inRec.iosurface_id = _ioAccelState.iosurface_id;
        inRec.ioaccel_resource_id = _ioAccelState.ioaccel_resource_id;
    }
    inRec.cur_seed = IOSurfaceGetSeed(_iosurface);

    IoAccelResSyncOutWire outRec = {};
    size_t outSz = sizeof(outRec);
    std::string serr;
    bool ok = false;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            ok = _core->runner->call_kext_struct(
                gm::native::kIoAccelResSyncStateSelector,
                &inRec, sizeof(inRec), &outRec, &outSz, serr);
        }
    }
    if (!ok || outSz != sizeof(outRec) || outRec.status != 0u) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ioaccel_vram PUBLISH_WRITE failed (status=%u): %s",
                                              outRec.status, serr.c_str()]);
        }
        return NO;
    }
    std::lock_guard<std::mutex> lock(_ioAccelStateMu);
    _ioAccelState.apply_publish_write_ok(outRec.synced_seed);
    return YES;
}

- (void)gmBeginIoSurfaceUse:(BOOL)write overwrite:(BOOL)overwrite {
    GarnetNativeTexture *root = [self gmRootTexture];
    if (!root->_hasIoSurface || root->_isIoSurfaceHostImport) return;
    if (root->_isIoAccelVram) {
        (void)[root gmSyncIoAccelSeedWithSkipPageon:overwrite forWrite:write error:nil];
        return;
    }
    std::lock_guard<std::mutex> lock(root->_iosMirrorMu);
    /* A pending GPU write makes the mirror newer than the surface. */
    if (!overwrite && !root->_iosMirrorWrites &&
        (!root->_iosMirrorSynced || root->_iosMirrorSeed != IOSurfaceGetSeed(root->_iosurface)))
        (void)[root gmSyncFromIoSurfaceWithError:nil];
    if (write) ++root->_iosMirrorWrites;
}

- (void)gmAbandonIoSurfaceWrite {
    GarnetNativeTexture *root = [self gmRootTexture];
    std::lock_guard<std::mutex> lock(root->_iosMirrorMu);
    if (root->_iosMirrorWrites) --root->_iosMirrorWrites;
    root->_iosMirrorSynced = NO;
}

- (BOOL)gmSyncFromIoSurfaceWithError:(NSError * _Nullable * _Nullable)error {
    if ([self gmIsIoAccelVram]) {
        return [self gmSyncIoAccelSeedWithSkipPageon:NO forWrite:NO error:error];
    }
    if ([self gmIsIoSurfaceHostImport]) {
        return YES;
    }
    if (!_hasIoSurface || !_iosurface || !_bo.cpu || _linearLayout.mips.empty()) {
        return NO;
    }
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"IOSurfaceLock(read) failed");
        }
        return NO;
    }
    void *base = IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane);
    const size_t allocSize = IOSurfaceGetAllocSize(_iosurface);
    const uintptr_t surfBase = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(_iosurface));
    const uintptr_t planeBase = reinterpret_cast<uintptr_t>(base);
    size_t planeOff = 0u;
    const uint64_t rowBytes = static_cast<uint64_t>(_desc.width) * _desc.bpe;
    const uint64_t span = (static_cast<uint64_t>(_desc.height - 1u) * _iosBytesPerRow) + rowBytes;
    const bool boundsOk = base && gm::native::iosurface_locked_plane_bounds_ok(
                                      surfBase, planeBase, span, allocSize, &planeOff);
    if (boundsOk) {
        const auto &mip0 = _linearLayout.mips[0];
        auto *dst = static_cast<uint8_t *>(_bo.cpu);
        const auto *src = static_cast<const uint8_t *>(base);
        for (uint32_t y = 0u; y < _desc.height; ++y) {
            std::memcpy(dst + static_cast<uint64_t>(y) * mip0.pitch_bytes,
                        src + static_cast<uint64_t>(y) * _iosBytesPerRow,
                        static_cast<size_t>(rowBytes));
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
    const uint64_t rowBytes = static_cast<uint64_t>(_desc.width) * _desc.bpe;
    const uint64_t span = (static_cast<uint64_t>(_desc.height - 1u) * _iosBytesPerRow) + rowBytes;
    const bool boundsOk = base && gm::native::iosurface_locked_plane_bounds_ok(
                                      surfBase, planeBase, span, allocSize, &planeOff);
    if (boundsOk) {
        cpu_barrier_acquire();
        const auto &mip0 = _linearLayout.mips[0];
        const auto *src = static_cast<const uint8_t *>(_bo.cpu);
        auto *dst = static_cast<uint8_t *>(base);
        if (mip0.pitch_bytes == _iosBytesPerRow) {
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
        if (root->_iosMirrorWrites) --root->_iosMirrorWrites;
        root->_iosMirrorSeed = IOSurfaceGetSeed(_iosurface);
        root->_iosMirrorSynced = boundsOk ? YES : NO;
    }
    if (!boundsOk && error) {
        *error = gm::native::mtl::make_native_objc_error(5, @"IOSurface locked plane bounds invalid");
    }
    return boundsOk ? YES : NO;
}

/* ---- CPU replaceRegion / getBytes ---- */
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    /* Read-only host imports are not CPU-writable through the texture. */
    if (!pixelBytes || [self gmIsReadOnly]) {
        return;
    }
    gm::native::mtl::TexRegionInput ri;
    ri.origin_x = region.origin.x;
    ri.origin_y = region.origin.y;
    ri.origin_z = region.origin.z;
    ri.width = region.size.width;
    ri.height = region.size.height;
    ri.depth = region.size.depth;
    ri.mip_level = level;
    ri.slice = slice;
    ri.bytes_per_row = bytesPerRow;
    ri.bytes_per_image = bytesPerImage;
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
            for (uint64_t r = 0ull; r < tplan.region.row_count; ++r) {
                std::memcpy(dst + r * tplan.bounce_row_pitch,
                            src + r * tplan.region.src_row_stride,
                            static_cast<size_t>(tplan.region.row_copy_bytes));
            }
            cpu_barrier_release();
            gm_native_blit_buf_tex_req_t rq{};
            rq.dir = GM_NATIVE_BLIT_BUF_TO_TEX;
            rq.buf_bo_id = bounceBo.gpu_va;
            rq.buf_gpu_va = bounceBo.gpu_va;
            rq.buf_offset = 0ull;
            rq.buf_len = bounceBo.size;
            rq.bytes_per_row = tplan.bounce_row_pitch;
            rq.bytes_per_image = tplan.bounce_bytes;
            rq.tex_bo_id = _bo.gpu_va;
            rq.tex_gpu_va = _bo.gpu_va;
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
            rq.depth = 1u;
            rq.bpp = _desc.bpe;
            rq.block_dim = _desc.blk_w ? _desc.blk_w : 1u;
            rq.tex_swizzle_mode = _surfaceLayout.swizzle_mode;
            rq.tile_swizzle = _surfaceLayout.tile_swizzle;
            rq.tex_is_linear = false;
            rq.tex_has_dcc = _surfaceLayout.gfx12_dcc_enabled;
            const auto routePlan = gm::native::hybrid::plan_buf_tex_blit_route(
                rq, _desc.is_depth, _desc.is_stencil, 1u);
            if ([self gmIsIoAccelVram]) {
                (void)[self gmSyncIoAccelSeedWithSkipPageon:NO forWrite:YES error:nil];
            }
            bool copied = false;
            if (routePlan.route == gm::native::hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow &&
                routePlan.tiled.valid()) {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                if (_core->runner) {
                    copied = _core->runner->run_sdma_tiled_sub_window(routePlan.tiled).ok;
                }
            } else if (routePlan.route == gm::native::hybrid::BufTexBlitRouteKind::ComputeBufTex &&
                       slice == 0u) {
                copied = (gm::native::mtl::submit_image_copy(
                              *_core, nil, {}, 0u, self, region.origin, level,
                              region.size, bounceBo.gpu_va, tplan.bounce_row_pitch) == nil);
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
    gm::native::mtl::copy_texture_region_cpu(
        [self gmCpuPointer], _linearLayout, _desc, vr, const_cast<void *>(pixelBytes), true, err);
    [self gmInvalidateHiZ];
    cpu_barrier_release();
    if (_hasIoSurface) {
        [self gmSyncToIoSurfaceWithError:nil];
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
    if (!pixelBytes) {
        return;
    }
    if ([self gmIsIoAccelVram]) {
        GarnetNativeTexture *root = [self gmRootTexture];
        bool needSync = false;
        bool isCompressedOrTiled = false;
        {
            std::lock_guard<std::mutex> lock(root->_ioAccelStateMu);
            needSync = root->_ioAccelState.requires_cpu_read_sync();
            isCompressedOrTiled =
                root->_ioAccelState.dcc_enabled || (root->_ioAccelState.swizzle_mode != gm::native::kAddr3Linear);
        }
        if (needSync) {
            if (![root gmPublishIoAccelWriteWithError:nil]) {
                return;
            }
        }
        /* Fail closed on tiled/DCC ioaccel_vram without CPU linear resolve: zero silent dirty read. */
        if (isCompressedOrTiled || !root->_iosurface || level != 0 || slice != 0 || region.size.depth != 1) {
            return;
        }
        if (IOSurfaceLock(root->_iosurface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            void *base = IOSurfaceGetBaseAddressOfPlane(root->_iosurface, root->_iosurfacePlane);
            const size_t allocSize = IOSurfaceGetAllocSize(root->_iosurface);
            const uintptr_t surfBase = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(root->_iosurface));
            const uintptr_t planeBase = reinterpret_cast<uintptr_t>(base);
            const uint64_t copyRow = static_cast<uint64_t>(region.size.width) * _desc.bpe;
            const uint64_t endY = static_cast<uint64_t>(region.origin.y) + region.size.height;
            const uint64_t endX = static_cast<uint64_t>(region.origin.x) + region.size.width;
            size_t planeOff = 0u;
            const uint64_t span = (static_cast<uint64_t>(root->_desc.height - 1u) * root->_iosBytesPerRow) +
                                  static_cast<uint64_t>(root->_desc.width) * root->_desc.bpe;
            if (base && endX <= _desc.width && endY <= _desc.height &&
                (bytesPerRow == 0 || bytesPerRow >= copyRow) &&
                gm::native::iosurface_locked_plane_bounds_ok(
                    surfBase, planeBase, span, allocSize, &planeOff)) {
                const uint64_t dstStride = bytesPerRow ? static_cast<uint64_t>(bytesPerRow) : copyRow;
                const auto *src = static_cast<const uint8_t *>(base);
                auto *dst = static_cast<uint8_t *>(pixelBytes);
                for (uint64_t y = 0; y < region.size.height; ++y) {
                    std::memcpy(dst + y * dstStride,
                                src + (region.origin.y + y) * root->_iosBytesPerRow +
                                    region.origin.x * _desc.bpe,
                                static_cast<size_t>(copyRow));
                }
                std::lock_guard<std::mutex> lock(root->_ioAccelStateMu);
                root->_ioAccelState.note_cpu_sync_completed();
            }
            IOSurfaceUnlock(root->_iosurface, kIOSurfaceLockReadOnly, nullptr);
        }
        return;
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
        ri.bytes_per_row = bytesPerRow;
        ri.bytes_per_image = bytesPerImage;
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
            rq.bytes_per_image = tplan.bounce_bytes;
            rq.tex_bo_id = _bo.gpu_va;
            rq.tex_gpu_va = _bo.gpu_va;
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
            rq.depth = 1u;
            rq.bpp = _desc.bpe;
            rq.block_dim = _desc.blk_w ? _desc.blk_w : 1u;
            rq.tex_swizzle_mode = _surfaceLayout.swizzle_mode;
            rq.tile_swizzle = _surfaceLayout.tile_swizzle;
            rq.tex_is_linear = false;
            rq.tex_has_dcc = _surfaceLayout.gfx12_dcc_enabled;
            const auto routePlan = gm::native::hybrid::plan_buf_tex_blit_route(
                rq, _desc.is_depth, _desc.is_stencil, 1u);
            bool copied = false;
            if (routePlan.route == gm::native::hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow &&
                routePlan.tiled.valid()) {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                if (_core->runner) {
                    copied = _core->runner->run_sdma_tiled_sub_window(routePlan.tiled).ok;
                }
            } else if (routePlan.route == gm::native::hybrid::BufTexBlitRouteKind::ComputeBufTex &&
                       slice == 0u) {
                copied = (gm::native::mtl::submit_image_copy(
                              *_core, self, region.origin, level, nil, {}, 0u,
                              region.size, bounceBo.gpu_va, tplan.bounce_row_pitch) == nil);
            }
            if (copied) {
                cpu_barrier_acquire();
                const auto *src = static_cast<const uint8_t *>(bounceBo.cpu);
                auto *dst = static_cast<uint8_t *>(pixelBytes);
                for (uint64_t r = 0ull; r < tplan.region.row_count; ++r) {
                    std::memcpy(dst + r * tplan.region.src_row_stride,
                                src + r * tplan.bounce_row_pitch,
                                static_cast<size_t>(tplan.region.row_copy_bytes));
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
    ri.bytes_per_row = bytesPerRow;
    ri.bytes_per_image = bytesPerImage;
    gm::native::mtl::ValidatedTexRegion vr;
    std::string err;
    if (gm::native::mtl::validate_texture_region(_desc, ri, true, vr, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return;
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

@implementation GarnetNativeSamplerState {
    uint32_t _sqSamp[4];
    gm::native::NativeSamplerDesc _desc;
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
    out->_supportArgumentBuffers = _supportArgumentBuffers;
    return out; /* No core or device: the core keeps this object. */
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

/* -------------------------------------------------------------------------
 * Texture <-> Buffer and Texture <-> Texture Blit Recorders
 * ------------------------------------------------------------------------- */

namespace gm::native::mtl {

namespace {

static bool single_level_2d(GarnetNativeTexture *tex) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    return sl.valid && !sl.is_linear && sl.desc.texture_type == TextureType::Tex2D &&
           sl.desc.mipmap_levels == 1 && sl.desc.sample_count == 1 &&
           sl.desc.width == td.width && sl.desc.height == td.height;
}

static const char *tiled_2d_level_reject_reason(GarnetNativeTexture *tex,
                                                NSUInteger level,
                                                NSUInteger slice) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    if (!sl.valid || sl.is_linear) return "invalid or linear surface layout";
    if (sl.desc.texture_type != TextureType::Tex2D &&
        sl.desc.texture_type != TextureType::Tex2DArray) return "non-Tex2D surface";
    if (sl.desc.sample_count != 1u) return "multisample surface";
    const NSUInteger first = [tex gmRootLevel];
    if (std::max<uint64_t>(1u, sl.desc.width >> first) != td.width ||
        std::max<uint64_t>(1u, sl.desc.height >> first) != td.height) return "surface dimension mismatch";
    if (level + [tex gmRootLevel] >= sl.desc.mipmap_levels) return "mip level out of range";
    if (slice + [tex gmRootSlice] >= sl.desc.array_length) return "array slice out of range";
    return nullptr;
}

static bool tiled_2d_level(GarnetNativeTexture *tex, NSUInteger level, NSUInteger slice) {
    return tiled_2d_level_reject_reason(tex, level, slice) == nullptr;
}

static gm::native::hybrid::TexSurfaceDesc make_tex_surface_desc(
    GarnetNativeTexture *tex, uint32_t mipLevel, uint32_t slice) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    const bool isLinear = [tex gmIsLinear] && (!sl.valid || sl.is_linear);
    gm::native::hybrid::TexSurfaceDesc s{};
    s.single_level_2d = single_level_2d(tex);
    s.tile_swizzle = sl.tile_swizzle;
    s.gpu_va = [tex gmBaseGpuVA];
    s.width = td.width;
    s.height = td.height;
    s.depth = td.depth;
    s.array_layers = td.effective_slices;
    s.mip_level = mipLevel;
    s.array_slice = slice;
    s.sample_count = td.sample_count;
    s.mtl_pixel_format = td.pixel_format;
    s.bpp = td.bpe;
    s.block_dim = td.blk_w ? td.blk_w : 1u;
    s.swizzle_mode = sl.valid
        ? sl.swizzle_mode
        : (isLinear ? gm::native::kAddr3Linear : GM_NATIVE_SDMA7_SW_64KB_2D);
    s.is_linear = isLinear;
    s.is_private = (td.storage_mode == MtlStorageMode::Private);
    s.has_dcc = sl.valid && sl.gfx12_dcc_enabled;
    s.is_depth = td.is_depth;
    s.is_stencil = td.is_stencil;
    s.is_read_only = false;
    return s;
}

static gm_native_blit_buf_tex_req_t make_buf_tex_req(
    gm_native_blit_tex_dir_t dir,
    GarnetNativeBuffer *buf,
    uint64_t bufOffset,
    uint64_t bytesPerRow,
    uint64_t bytesPerImage,
    GarnetNativeTexture *tex,
    uint32_t slice,
    uint32_t level,
    MTLOrigin origin,
    MTLSize size) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    const bool isLinear = [tex gmIsLinear] && (!sl.valid || sl.is_linear);
    gm_native_blit_buf_tex_req_t rq{};
    rq.dir = dir;
    rq.buf_bo_id = [buf gmBaseGpuVA];
    rq.buf_gpu_va = [buf gmBaseGpuVA];
    rq.buf_offset = bufOffset;
    rq.buf_len = static_cast<uint64_t>(buf.length);
    rq.bytes_per_row = bytesPerRow;
    rq.bytes_per_image = bytesPerImage;
    rq.tex_bo_id = [tex gmBaseGpuVA];
    rq.tex_gpu_va = [tex gmBaseGpuVA];
    rq.tex_width = td.width;
    rq.tex_height = td.height;
    rq.tex_depth = td.depth;
    rq.tex_array_layers = td.effective_slices;
    rq.mip_level = level;
    rq.array_slice = slice;
    rq.origin_x = static_cast<uint32_t>(origin.x);
    rq.origin_y = static_cast<uint32_t>(origin.y);
    rq.origin_z = static_cast<uint32_t>(origin.z);
    rq.width = static_cast<uint32_t>(size.width);
    rq.height = static_cast<uint32_t>(size.height);
    rq.depth = static_cast<uint32_t>(size.depth);
    rq.bpp = td.bpe;
    rq.block_dim = td.blk_w ? td.blk_w : 1u;
    rq.tex_is_linear = isLinear;
    rq.tex_has_dcc = sl.valid && sl.gfx12_dcc_enabled;
    if (single_level_2d(tex)) {
        rq.tex_swizzle_mode = sl.swizzle_mode;
        rq.tile_swizzle = sl.tile_swizzle;
    }
    rq.dst_read_only = false;
    return rq;
}

// Encode on the original command buffer so external batches keep their ordering and lifetime.
static NSError *encode_depth_copy(GarnetNativeCommandBuffer *cmd,
                                  GarnetNativeTexture *src, MTLOrigin from,
                                  GarnetNativeTexture *dst, MTLOrigin to, MTLSize size,
                                  GarnetNativeBuffer *buf, NSUInteger offset, NSUInteger pitch) {
    GarnetDevice *device = cmd.device;
    const MTLPixelFormat fmt = (src ?: dst).pixelFormat;
    const bool d16 = fmt == MTLPixelFormatDepth16Unorm;
    const NSUInteger step = d16 ? 2 : 4;
    if (!device || !size.width || !size.height || size.depth != 1 ||
        size.width > UINT16_MAX || size.height > UINT16_MAX || (!d16 && fmt != MTLPixelFormatDepth32Float) ||
        (src && (!single_level_2d(src) || src.device != device)) ||
        (dst && (!single_level_2d(dst) || dst.device != device || dst.pixelFormat != fmt)) ||
        (src && dst && [src gmBaseGpuVA] == [dst gmBaseGpuVA]) ||
        (buf && (buf.device != device || offset % step || pitch % step ||
                 pitch < size.width * step || pitch > UINT32_MAX / size.height)))
        return make_native_objc_error(5, @"unsupported depth blit layout");

    NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 depth_vs(uint i [[vertex_id]]) {"
        " return float4(float((i << 1) & 2) * 2 - 1, float(i & 2) * 2 - 1, 0, 1); }\n"
        "struct Z { float z [[depth(any)]]; };\n"
        "fragment Z upload(float4 p [[position]], constant uint4 &a [[buffer(0)]],"
        " device const %@ *b [[buffer(1)]]) { uint2 q=uint2(p.xy)-a.xy;"
        " if (any(q >= uint2(a.w & 65535u, a.w >> 16))) return Z{0.0f};"
        " return Z{float(b[q.y*a.z+q.x]) / %@}; }\n"
        "fragment Z transfer(float4 p [[position]], constant uint4 &a [[buffer(0)]],"
        " depth2d<float,access::read> t [[texture(0)]]) { return Z{t.read(uint2(p.xy)+a.xy)}; }\n"
        "fragment float download(float4 p [[position]], constant uint4 &a [[buffer(0)]],"
        " device %@ *b [[buffer(1)]], depth2d<float,access::read> t [[texture(0)]]) {"
        " uint2 q=uint2(p.xy); float z=t.read(q+a.xy); b[q.y*a.z+q.x]=%@; return z; }",
        d16 ? @"ushort" : @"float", d16 ? @"65535.0f" : @"1.0f",
        d16 ? @"ushort" : @"float", d16 ? @"ushort(round(z*65535.0f))" : @"z"];
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    if (!lib) return err ?: make_native_objc_error(4, @"depth blit library failed");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"depth_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:!src ? @"upload" : !dst ? @"download" : @"transfer"];
    if (!pd.vertexFunction || !pd.fragmentFunction)
        return make_native_objc_error(4, @"missing depth blit functions");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id state = nil;
    if (dst) {
        pd.depthAttachmentPixelFormat = fmt;
        pass.depthAttachment.texture = (id<MTLTexture>)dst;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
        ds.depthCompareFunction = MTLCompareFunctionAlways;
        ds.depthWriteEnabled = YES;
        state = [device newDepthStencilStateWithDescriptor:ds];
        if (!state) return make_native_objc_error(4, @"depth blit state failed");
    } else {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
            width:size.width height:size.height mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget;
        pd.colorAttachments[0].pixelFormat = td.pixelFormat;
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:td];
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        if (!pass.colorAttachments[0].texture) return make_native_objc_error(4, @"depth read target failed");
    }
    id pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pipeline) return err ?: make_native_objc_error(4, @"depth blit pipeline failed");
    GarnetNativeRenderCommandEncoder *enc = [[GarnetNativeRenderCommandEncoder alloc]
        initWithCommandBuffer:cmd device:device descriptor:pass error:&err];
    if (!enc) return err ?: make_native_objc_error(4, @"depth blit encoder failed");
    [enc setRenderPipelineState:pipeline];
    if (state) [enc setDepthStencilState:state];
    [enc setScissorRect:MTLScissorRect{to.x, to.y, size.width, size.height}];
    const uint32_t params[] = {uint32_t(src ? from.x - to.x : to.x), uint32_t(src ? from.y - to.y : to.y),
                               uint32_t(pitch / step), uint32_t(size.width | (size.height << 16))};
    [enc setFragmentBytes:params length:sizeof(params) atIndex:0];
    if (buf) [enc setFragmentBuffer:buf offset:offset atIndex:1];
    if (src) [enc setFragmentTexture:src atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return nil;
}

static constexpr uint64_t kAsyncBlitTimeoutNs = 10000000000ull;

/* The copy must read what the CPU last stored in a shared surface. */
static void begin_copy_surfaces(GarnetNativeTexture *dst, const std::vector<id> &used) {
    for (id object : used) {
        if (object != dst && [object isKindOfClass:GarnetNativeTexture.class])
            [(GarnetNativeTexture *)object gmBeginIoSurfaceUse:NO overwrite:NO];
    }
    [dst gmBeginIoSurfaceUse:YES overwrite:NO];
}

static void finish_copy_surfaces(GarnetNativeTexture *dst, bool submitted, RenderPassSubmitOut &out) {
    if (!dst || ![dst gmHasIoSurface]) return;
    if (!submitted) {
        [dst gmAbandonIoSurfaceWrite];
        return;
    }
    out.post_retire_block = [^(BOOL confirmed) {
        if (confirmed) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            [dst gmSyncToIoSurfaceWithError:nil];
        } else {
            [dst gmAbandonIoSurfaceWrite];
        }
    } copy];
}

static NSError *submit_tiled_copy_async(GarnetDeviceCore &core,
                                        const hybrid::TiledSdmaPacket &packet,
                                        GarnetNativeTexture *syncDst,
                                        std::vector<id> retained,
                                        RenderPassSubmitOut &out) {
    uint64_t seq = 0ull;
    NativeSubmitResult res;
    begin_copy_surfaces(syncDst, retained);
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        res = core.runner->run_sdma_tiled_sub_window_async(packet, kAsyncBlitTimeoutNs, seq);
    }
    out.retained_objects = std::move(retained);
    if (seq != 0ull) out.ticket = {gm::native::PendingGpuEngine::Sdma, seq, 0ull};
    finish_copy_surfaces(syncDst, seq != 0ull, out);
    if (!res.ok) {
        return make_native_objc_error(4, [NSString stringWithFormat:@"SDMA tiled copy failed: %s",
                                                                    res.error.c_str()]);
    }
    if (seq == 0ull) {
        return make_native_objc_error(4, @"SDMA tiled copy missing GPU retirement ticket");
    }
    if (syncDst) [syncDst gmInvalidateHiZ];
    return nil;
}

template <typename BuildFallbackFn>
static NSError *submit_linear_2d_or_rows_async(
    GarnetDeviceCore &core,
    const gm_native_sdma7_linear_sw_op_t *subWinOp,
    BuildFallbackFn &&buildFallbackOps,
    GarnetNativeTexture *syncDst,
    std::vector<id> retained,
    const char *label,
    RenderPassSubmitOut &out) {
    begin_copy_surfaces(syncDst, retained);
    out.retained_objects = std::move(retained);
    uint64_t lastSeq = 0ull;
    struct Finish {
        GarnetNativeTexture *dst;
        const uint64_t &seq;
        RenderPassSubmitOut &out;
        ~Finish() { finish_copy_surfaces(dst, seq != 0ull, out); }
    } finish{syncDst, lastSeq, out};
    hybrid::LinearSdmaPacket pkt{};
    if (subWinOp && hybrid::build_linear_sub_window_packet(*subWinOp, pkt)) {
        NativeSubmitResult res;
        {
            std::lock_guard<std::mutex> lock(core.runnerMutex);
            res = core.runner->run_sdma_linear_sub_window_async(pkt, kAsyncBlitTimeoutNs, lastSeq);
        }
        if (lastSeq != 0ull) {
            out.ticket = {gm::native::PendingGpuEngine::Sdma, lastSeq, 0ull};
        }
        if (!res.ok) {
            return make_native_objc_error(
                4, [NSString stringWithFormat:@"SDMA 2D %s copy failed: %s", label, res.error.c_str()]);
        }
        if (lastSeq == 0ull) {
            return make_native_objc_error(
                4, [NSString stringWithFormat:@"SDMA 2D %s copy missing GPU retirement ticket", label]);
        }
    } else {
        std::vector<NativeComputeRunner::NativeSdmaCopySpec> fallbackOps = buildFallbackOps();
        std::vector<NativeComputeRunner::NativeSdmaCopySpec> chunk;
        chunk.reserve(std::min<size_t>(fallbackOps.size(), kMaxSdmaCopiesPerBatch));
        for (size_t i = 0; i < fallbackOps.size(); ++i) {
            chunk.push_back(fallbackOps[i]);
            if (chunk.size() >= kMaxSdmaCopiesPerBatch || i + 1u == fallbackOps.size()) {
                uint64_t seq = 0ull;
                NativeSubmitResult res;
                {
                    std::lock_guard<std::mutex> lock(core.runnerMutex);
                    res = core.runner->run_sdma_copies_async(chunk, kAsyncBlitTimeoutNs, seq);
                }
                chunk.clear();
                if (seq != 0ull) lastSeq = seq;
                if (lastSeq != 0ull) {
                    out.ticket = {gm::native::PendingGpuEngine::Sdma, lastSeq, 0ull};
                }
                if (!res.ok) {
                    return make_native_objc_error(
                        4, [NSString stringWithFormat:@"SDMA %s copy failed: %s", label, res.error.c_str()]);
                }
                if (seq == 0ull) {
                    return make_native_objc_error(
                        4, [NSString stringWithFormat:@"SDMA %s copy missing GPU retirement ticket", label]);
                }
            }
        }
    }
    if (syncDst) [syncDst gmInvalidateHiZ];
    return nil;
}

} // namespace

void record_blit_buf_to_tex(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceBuffer, NSUInteger sourceOffset,
                            NSUInteger sourceBytesPerRow, NSUInteger sourceBytesPerImage,
                            MTLSize sourceSize, id destinationTexture,
                            NSUInteger destinationSlice, NSUInteger destinationLevel,
                            MTLOrigin destinationOrigin) {
    if (![sourceBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        ![destinationTexture isKindOfClass:[GarnetNativeTexture class]]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromBuffer:toTexture: requires GarnetNativeBuffer and GarnetNativeTexture")];
        return;
    }
    GarnetNativeBuffer *src = static_cast<GarnetNativeBuffer *>(sourceBuffer);
    GarnetNativeTexture *dst = static_cast<GarnetNativeTexture *>(destinationTexture);
    BufTexCopyValidation v;
    std::string err;
    const auto st = validate_buf_tex_copy(
        true, static_cast<uint64_t>(src.length), sourceOffset,
        sourceBytesPerRow, sourceBytesPerImage, [dst gmValidatedDesc],
        destinationSlice, destinationLevel,
        destinationOrigin.x, destinationOrigin.y, destinationOrigin.z,
        sourceSize.width, sourceSize.height, sourceSize.depth, v, err);
    if (st != MtlStatus::Ok) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) return;
    if ([dst gmIsReadOnly]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"copyFromBuffer:toTexture: destination is read-only")];
        return;
    }
    if ([dst gmHasIoSurface]) {
        [cmdBuf gmMarkIoSurfaceWrite];
    }

    auto core = [cmdBuf gmCore];
    const auto &td = [dst gmValidatedDesc];
    const auto req = make_buf_tex_req(
        GM_NATIVE_BLIT_BUF_TO_TEX, src, sourceOffset,
        sourceBytesPerRow, sourceBytesPerImage, dst,
        static_cast<uint32_t>(destinationSlice),
        static_cast<uint32_t>(destinationLevel),
        destinationOrigin, sourceSize);
    /* Fail-closed SDMA engine count until radeon_info exposes IPBlock::SDMA1 discovery. */
    const auto plan = gm::native::hybrid::plan_buf_tex_blit_route(
        req, td.is_depth, td.is_stencil, 1u);
    if (plan.route == hybrid::BufTexBlitRouteKind::DbFullscreenDepthDrawCopy) {
        if (NSError *failure = encode_depth_copy(cmdBuf, nil, {}, dst, destinationOrigin, sourceSize, src, sourceOffset, v.buf_row_stride))
            [cmdBuf gmRecordEncodeError:failure];
        return;
    }
    /* Compute-based tiled blits run on External so prior SDMA tickets drain before Compute reads/writes. */
    if (plan.route == hybrid::BufTexBlitRouteKind::ComputeBufTex) {
        [cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
            if (tiled_2d_level(dst, destinationLevel, destinationSlice)) {
                return submit_image_copy(*core, nil, {}, 0u, dst, destinationOrigin, destinationLevel,
                                         sourceSize, plan.buf_tex_plan.buf_start_va,
                                         plan.buf_tex_plan.row_stride_bytes, 0u, destinationSlice);
            }
            const char *reject = tiled_2d_level_reject_reason(dst, destinationLevel, destinationSlice);
            return make_native_objc_error(
                1, [NSString stringWithFormat:
                    @"UNSUPPORTED: copyFromBuffer:toTexture: planned route=%s (forbids_cp_dma=%d, sdma_pkt_dw=%u, wg=%ux%ux%u): %s%s%s",
                    gm::native::hybrid::buf_tex_blit_route_name(plan.route),
                    plan.forbids_cp_dma ? 1 : 0,
                    plan.tiled.dwords,
                    plan.buf_tex_plan.dispatch_groups[0],
                    plan.buf_tex_plan.dispatch_groups[1],
                    plan.buf_tex_plan.dispatch_groups[2],
                    plan.detail,
                    reject ? "; rejected: " : "",
                    reject ? reject : ""]);
        }];
        return;
    }
    [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
        if (plan.route == gm::native::hybrid::BufTexBlitRouteKind::Invalid) {
            return make_native_objc_error(
                5, [NSString stringWithFormat:@"copyFromBuffer:toTexture: invalid plan (status=%d): %s",
                                              static_cast<int>(plan.status), plan.detail]);
        }
        if (plan.route == hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow)
            return submit_tiled_copy_async(*core, plan.tiled, dst, {src, dst}, out);
        if (plan.route != hybrid::BufTexBlitRouteKind::SdmaLinearCopy) {
            return make_native_objc_error(
                1, [NSString stringWithFormat:
                    @"UNSUPPORTED: copyFromBuffer:toTexture: planned route=%s (forbids_cp_dma=%d, sdma_pkt_dw=%u, wg=%ux%ux%u): %s",
                    gm::native::hybrid::buf_tex_blit_route_name(plan.route),
                    plan.forbids_cp_dma ? 1 : 0,
                    plan.tiled.dwords,
                    plan.buf_tex_plan.dispatch_groups[0],
                    plan.buf_tex_plan.dispatch_groups[1],
                    plan.buf_tex_plan.dispatch_groups[2],
                    plan.detail]);
        }
        const auto &tl = [dst gmLinearLayout];
        if (destinationLevel >= tl.mips.size()) {
            return make_native_objc_error(5, @"destination mip level out of bounds");
        }
        const auto &ml = tl.mips[destinationLevel];
        const uint64_t xBlk = destinationOrigin.x / td.blk_w;
        const uint64_t yBlk = destinationOrigin.y / td.blk_h;
        const uint64_t sliceBase = destinationSlice * tl.slice_stride_bytes + ml.byte_offset;

        const uint64_t srcPitchPx64 = td.bpe ? (v.buf_row_stride / td.bpe) : 0ull;
        const uint64_t dstPitchPx64 = td.bpe ? (ml.pitch_bytes / td.bpe) : 0ull;
        const uint64_t widthPx64 = td.bpe ? (v.row_bytes / td.bpe) : 0ull;
        const uint64_t srcSlicePx64 = srcPitchPx64 * v.row_count;
        const uint64_t dstSlicePx64 = dstPitchPx64 * (yBlk + v.row_count);
        const bool trySubWin =
            (sourceSize.depth == 1u && td.bpe > 0u &&
             (v.buf_row_stride % td.bpe) == 0ull &&
             (ml.pitch_bytes % td.bpe) == 0ull &&
             (v.row_bytes % td.bpe) == 0ull &&
             srcPitchPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             dstPitchPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             widthPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             v.row_count <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             srcSlicePx64 <= (1ull << 28u) &&
             dstSlicePx64 <= (1ull << 28u));
        gm_native_sdma7_linear_sw_op_t lsw = {};
        if (trySubWin) {
            lsw.src_va = [src gmBaseGpuVA] + v.buf_start_offset;
            lsw.dst_va = [dst gmBaseGpuVA] + sliceBase + destinationOrigin.z * ml.slice_bytes;
            lsw.src_pitch_px = static_cast<uint32_t>(srcPitchPx64);
            lsw.src_slice_pitch_px = static_cast<uint32_t>(srcSlicePx64);
            lsw.dst_x = static_cast<uint32_t>(xBlk);
            lsw.dst_y = static_cast<uint32_t>(yBlk);
            lsw.dst_pitch_px = static_cast<uint32_t>(dstPitchPx64);
            lsw.dst_slice_pitch_px = static_cast<uint32_t>(dstSlicePx64);
            lsw.width = static_cast<uint32_t>(widthPx64);
            lsw.height = static_cast<uint32_t>(v.row_count);
            lsw.depth = 1u;
            lsw.bpe = static_cast<uint8_t>(td.bpe);
        }

        auto buildRows = [&]() {
            std::vector<NativeComputeRunner::NativeSdmaCopySpec> ops;
            ops.reserve(static_cast<size_t>(sourceSize.depth * v.row_count));
            for (uint64_t z = 0; z < sourceSize.depth; ++z) {
                const uint64_t dstZ = sliceBase + (destinationOrigin.z + z) * ml.slice_bytes;
                const uint64_t srcZ = v.buf_start_offset + z * v.buf_img_stride;
                for (uint64_t r = 0; r < v.row_count; ++r) {
                    const uint64_t dstOff = dstZ + (yBlk + r) * ml.pitch_bytes + xBlk * td.bpe;
                    const uint64_t srcOff = srcZ + r * v.buf_row_stride;
                    ops.push_back({[src gmBaseGpuVA] + srcOff, [dst gmBaseGpuVA] + dstOff, v.row_bytes});
                }
            }
            return ops;
        };
        return submit_linear_2d_or_rows_async(
            *core, trySubWin ? &lsw : nullptr, buildRows, dst, {src, dst}, "buf->tex", out);
    }];
}

void record_blit_tex_to_buf(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceTexture, NSUInteger sourceSlice,
                            NSUInteger sourceLevel, MTLOrigin sourceOrigin,
                            MTLSize sourceSize, id destinationBuffer,
                            NSUInteger destinationOffset, NSUInteger destinationBytesPerRow,
                            NSUInteger destinationBytesPerImage) {
    if (![sourceTexture isKindOfClass:[GarnetNativeTexture class]] ||
        ![destinationBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromTexture:toBuffer: requires GarnetNativeTexture and GarnetNativeBuffer")];
        return;
    }
    GarnetNativeTexture *src = static_cast<GarnetNativeTexture *>(sourceTexture);
    GarnetNativeBuffer *dst = static_cast<GarnetNativeBuffer *>(destinationBuffer);
    BufTexCopyValidation v;
    std::string err;
    const auto st = validate_buf_tex_copy(
        false, static_cast<uint64_t>(dst.length), destinationOffset,
        destinationBytesPerRow, destinationBytesPerImage, [src gmValidatedDesc],
        sourceSlice, sourceLevel,
        sourceOrigin.x, sourceOrigin.y, sourceOrigin.z,
        sourceSize.width, sourceSize.height, sourceSize.depth, v, err);
    if (st != MtlStatus::Ok) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) return;
    if ([dst gmIsReadOnly]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toBuffer: destination is a read-only no-copy buffer")];
        return;
    }

    auto core = [cmdBuf gmCore];
    const auto &td = [src gmValidatedDesc];
    const auto req = make_buf_tex_req(
        GM_NATIVE_BLIT_TEX_TO_BUF, dst, destinationOffset,
        destinationBytesPerRow, destinationBytesPerImage, src,
        static_cast<uint32_t>(sourceSlice),
        static_cast<uint32_t>(sourceLevel),
        sourceOrigin, sourceSize);
    const auto plan = gm::native::hybrid::plan_buf_tex_blit_route(
        req, td.is_depth, td.is_stencil, 1u);
    if (plan.route == hybrid::BufTexBlitRouteKind::DbFullscreenDepthDrawCopy) {
        if (NSError *failure = encode_depth_copy(cmdBuf, src, sourceOrigin, nil, {}, sourceSize, dst, destinationOffset, v.buf_row_stride))
            [cmdBuf gmRecordEncodeError:failure];
        return;
    }
    /* Compute-based tiled blits run on External so prior SDMA tickets drain before Compute reads/writes. */
    if (plan.route == hybrid::BufTexBlitRouteKind::ComputeBufTex) {
        [cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
            if (tiled_2d_level(src, sourceLevel, sourceSlice)) {
                return submit_image_copy(*core, src, sourceOrigin, sourceLevel, nil, {}, 0u,
                                         sourceSize, plan.buf_tex_plan.buf_start_va,
                                         plan.buf_tex_plan.row_stride_bytes, sourceSlice, 0u);
            }
            const char *reject = tiled_2d_level_reject_reason(src, sourceLevel, sourceSlice);
            return make_native_objc_error(
                1, [NSString stringWithFormat:
                    @"UNSUPPORTED: copyFromTexture:toBuffer: planned route=%s (forbids_cp_dma=%d, sdma_pkt_dw=%u, wg=%ux%ux%u): %s%s%s",
                    gm::native::hybrid::buf_tex_blit_route_name(plan.route),
                    plan.forbids_cp_dma ? 1 : 0,
                    plan.tiled.dwords,
                    plan.buf_tex_plan.dispatch_groups[0],
                    plan.buf_tex_plan.dispatch_groups[1],
                    plan.buf_tex_plan.dispatch_groups[2],
                    plan.detail,
                    reject ? "; rejected: " : "",
                    reject ? reject : ""]);
        }];
        return;
    }
    [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
        if (plan.route == gm::native::hybrid::BufTexBlitRouteKind::Invalid) {
            return make_native_objc_error(
                5, [NSString stringWithFormat:@"copyFromTexture:toBuffer: invalid plan (status=%d): %s",
                                              static_cast<int>(plan.status), plan.detail]);
        }
        if (plan.route == hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow)
            return submit_tiled_copy_async(*core, plan.tiled, nil, {src, dst}, out);
        if (plan.route != hybrid::BufTexBlitRouteKind::SdmaLinearCopy) {
            return make_native_objc_error(
                1, [NSString stringWithFormat:
                    @"UNSUPPORTED: copyFromTexture:toBuffer: planned route=%s (forbids_cp_dma=%d, sdma_pkt_dw=%u, wg=%ux%ux%u): %s",
                    gm::native::hybrid::buf_tex_blit_route_name(plan.route),
                    plan.forbids_cp_dma ? 1 : 0,
                    plan.tiled.dwords,
                    plan.buf_tex_plan.dispatch_groups[0],
                    plan.buf_tex_plan.dispatch_groups[1],
                    plan.buf_tex_plan.dispatch_groups[2],
                    plan.detail]);
        }
        const auto &tl = [src gmLinearLayout];
        if (sourceLevel >= tl.mips.size()) {
            return make_native_objc_error(5, @"source mip level out of bounds");
        }
        const auto &ml = tl.mips[sourceLevel];
        const uint64_t xBlk = sourceOrigin.x / td.blk_w;
        const uint64_t yBlk = sourceOrigin.y / td.blk_h;
        const uint64_t sliceBase = sourceSlice * tl.slice_stride_bytes + ml.byte_offset;

        const uint64_t srcPitchPx64 = td.bpe ? (ml.pitch_bytes / td.bpe) : 0ull;
        const uint64_t dstPitchPx64 = td.bpe ? (v.buf_row_stride / td.bpe) : 0ull;
        const uint64_t widthPx64 = td.bpe ? (v.row_bytes / td.bpe) : 0ull;
        const uint64_t srcSlicePx64 = srcPitchPx64 * (yBlk + v.row_count);
        const uint64_t dstSlicePx64 = dstPitchPx64 * v.row_count;
        const bool trySubWin =
            (sourceSize.depth == 1u && td.bpe > 0u &&
             (ml.pitch_bytes % td.bpe) == 0ull &&
             (v.buf_row_stride % td.bpe) == 0ull &&
             (v.row_bytes % td.bpe) == 0ull &&
             srcPitchPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             dstPitchPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             widthPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             v.row_count <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             srcSlicePx64 <= (1ull << 28u) &&
             dstSlicePx64 <= (1ull << 28u));
        gm_native_sdma7_linear_sw_op_t lsw = {};
        if (trySubWin) {
            lsw.src_va = [src gmBaseGpuVA] + sliceBase + sourceOrigin.z * ml.slice_bytes;
            lsw.dst_va = [dst gmBaseGpuVA] + v.buf_start_offset;
            lsw.src_x = static_cast<uint32_t>(xBlk);
            lsw.src_y = static_cast<uint32_t>(yBlk);
            lsw.src_pitch_px = static_cast<uint32_t>(srcPitchPx64);
            lsw.src_slice_pitch_px = static_cast<uint32_t>(srcSlicePx64);
            lsw.dst_pitch_px = static_cast<uint32_t>(dstPitchPx64);
            lsw.dst_slice_pitch_px = static_cast<uint32_t>(dstSlicePx64);
            lsw.width = static_cast<uint32_t>(widthPx64);
            lsw.height = static_cast<uint32_t>(v.row_count);
            lsw.depth = 1u;
            lsw.bpe = static_cast<uint8_t>(td.bpe);
        }

        auto buildRows = [&]() {
            std::vector<NativeComputeRunner::NativeSdmaCopySpec> ops;
            ops.reserve(static_cast<size_t>(sourceSize.depth * v.row_count));
            for (uint64_t z = 0; z < sourceSize.depth; ++z) {
                const uint64_t srcZ = sliceBase + (sourceOrigin.z + z) * ml.slice_bytes;
                const uint64_t dstZ = v.buf_start_offset + z * v.buf_img_stride;
                for (uint64_t r = 0; r < v.row_count; ++r) {
                    const uint64_t srcOff = srcZ + (yBlk + r) * ml.pitch_bytes + xBlk * td.bpe;
                    const uint64_t dstOff = dstZ + r * v.buf_row_stride;
                    ops.push_back({[src gmBaseGpuVA] + srcOff, [dst gmBaseGpuVA] + dstOff, v.row_bytes});
                }
            }
            return ops;
        };
        return submit_linear_2d_or_rows_async(
            *core, trySubWin ? &lsw : nullptr, buildRows, nil, {src, dst}, "tex->buf", out);
    }];
}

void record_blit_tex_to_tex(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceTexture, NSUInteger sourceSlice,
                            NSUInteger sourceLevel, MTLOrigin sourceOrigin,
                            MTLSize sourceSize, id destinationTexture,
                            NSUInteger destinationSlice, NSUInteger destinationLevel,
                            MTLOrigin destinationOrigin) {
    if (![sourceTexture isKindOfClass:[GarnetNativeTexture class]] ||
        ![destinationTexture isKindOfClass:[GarnetNativeTexture class]]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromTexture:toTexture: requires GarnetNativeTexture operands")];
        return;
    }
    GarnetNativeTexture *src = static_cast<GarnetNativeTexture *>(sourceTexture);
    GarnetNativeTexture *dst = static_cast<GarnetNativeTexture *>(destinationTexture);
    bool isNoop = false;
    std::string err;
    const auto st = validate_tex_tex_copy(
        [src gmValidatedDesc], sourceSlice, sourceLevel,
        sourceOrigin.x, sourceOrigin.y, sourceOrigin.z,
        [dst gmValidatedDesc], destinationSlice, destinationLevel,
        destinationOrigin.x, destinationOrigin.y, destinationOrigin.z,
        sourceSize.width, sourceSize.height, sourceSize.depth, isNoop, err);
    if (st != MtlStatus::Ok) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (isNoop) return;
    if ([dst gmIsReadOnly]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toTexture: destination is read-only")];
        return;
    }
    if ([dst gmHasIoSurface]) {
        [cmdBuf gmMarkIoSurfaceWrite];
    }

    auto core = [cmdBuf gmCore];
    gm::native::hybrid::TexCopyRouteRequest req{};
    req.src = make_tex_surface_desc(
        src, static_cast<uint32_t>(sourceLevel), static_cast<uint32_t>(sourceSlice));
    req.dst = make_tex_surface_desc(
        dst, static_cast<uint32_t>(destinationLevel), static_cast<uint32_t>(destinationSlice));
    req.src_origin_x = static_cast<uint32_t>(sourceOrigin.x);
    req.src_origin_y = static_cast<uint32_t>(sourceOrigin.y);
    req.src_origin_z = static_cast<uint32_t>(sourceOrigin.z);
    req.dst_origin_x = static_cast<uint32_t>(destinationOrigin.x);
    req.dst_origin_y = static_cast<uint32_t>(destinationOrigin.y);
    req.dst_origin_z = static_cast<uint32_t>(destinationOrigin.z);
    req.width = static_cast<uint32_t>(sourceSize.width);
    req.height = static_cast<uint32_t>(sourceSize.height);
    req.depth = static_cast<uint32_t>(sourceSize.depth);
    req.slice_count = 1u;
    req.sdma_active_instance_count = 1u;
    const auto plan = gm::native::hybrid::plan_tex_copy_route(req);
    if (plan.route == hybrid::BlitRouteKind::DbFullscreenDepthDrawCopy) {
        if (NSError *failure = encode_depth_copy(cmdBuf, src, sourceOrigin, dst, destinationOrigin, sourceSize, nil, 0, 0))
            [cmdBuf gmRecordEncodeError:failure];
        return;
    }
    /* Compute-based tiled blits run on External so prior SDMA tickets drain before Compute reads/writes. */
    const auto apart = [](NSUInteger a, NSUInteger b, NSUInteger n) { return a + n <= b || b + n <= a; };
    const bool overlap =
        [src gmRootTexture] == [dst gmRootTexture] &&
        sourceLevel + [src gmRootLevel] == destinationLevel + [dst gmRootLevel] &&
        sourceSlice + [src gmRootSlice] == destinationSlice + [dst gmRootSlice] &&
        !apart(sourceOrigin.x, destinationOrigin.x, sourceSize.width) &&
        !apart(sourceOrigin.y, destinationOrigin.y, sourceSize.height) &&
        !apart(sourceOrigin.z, destinationOrigin.z, sourceSize.depth);
    if (plan.route == hybrid::BlitRouteKind::RawViewTiled2DCopy ||
        plan.route == hybrid::BlitRouteKind::ComputeTexCopy) {
        [cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
            if (tiled_2d_level(src, sourceLevel, sourceSlice) &&
                tiled_2d_level(dst, destinationLevel, destinationSlice) &&
                !overlap && req.src.bpp == req.dst.bpp) {
                return submit_image_copy(*core, src, sourceOrigin, sourceLevel,
                                         dst, destinationOrigin, destinationLevel,
                                         sourceSize, 0, 0, sourceSlice, destinationSlice);
            }
            const char *reject = tiled_2d_level_reject_reason(src, sourceLevel, sourceSlice);
            if (!reject) reject = tiled_2d_level_reject_reason(dst, destinationLevel, destinationSlice);
            if (!reject && overlap) reject = "overlapping source and destination";
            if (!reject && req.src.bpp != req.dst.bpp) reject = "mismatched element byte size";
            return make_native_objc_error(
                1, [NSString stringWithFormat:
                    @"UNSUPPORTED: copyFromTexture:toTexture: planned route=%s (reason=%u, raw_view_fmt=%u, forbids_cp_dma=%d, wg=%ux%ux%u)%s%s",
                    gm::native::hybrid::blit_route_name(plan.route),
                    static_cast<unsigned>(plan.reason),
                    plan.raw_view_mtl_format,
                    plan.forbids_cp_dma ? 1 : 0,
                    plan.dispatch_groups[0],
                    plan.dispatch_groups[1],
                    plan.dispatch_groups[2],
                    reject ? "; rejected: " : "",
                    reject ? reject : ""]);
        }];
        return;
    }
    [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
        if (plan.route == gm::native::hybrid::BlitRouteKind::Invalid) {
            return make_native_objc_error(
                5, [NSString stringWithFormat:@"copyFromTexture:toTexture: invalid plan (status=%d)",
                                              static_cast<int>(plan.status)]);
        }
        if (plan.route == hybrid::BlitRouteKind::SdmaTiledToTiled)
            return submit_tiled_copy_async(*core, plan.tiled, dst, {src, dst}, out);
        if (plan.route != gm::native::hybrid::BlitRouteKind::SdmaLinearCopy &&
            plan.route != gm::native::hybrid::BlitRouteKind::CpDmaLinearCopy) {
            return make_native_objc_error(
                1, [NSString stringWithFormat:
                    @"UNSUPPORTED: copyFromTexture:toTexture: planned route=%s (reason=%u, raw_view_fmt=%u, forbids_cp_dma=%d, wg=%ux%ux%u)",
                    gm::native::hybrid::blit_route_name(plan.route),
                    static_cast<unsigned>(plan.reason),
                    plan.raw_view_mtl_format,
                    plan.forbids_cp_dma ? 1 : 0,
                    plan.dispatch_groups[0],
                    plan.dispatch_groups[1],
                    plan.dispatch_groups[2]]);
        }
        const auto &sd = [src gmValidatedDesc];
        const auto &sl = [src gmLinearLayout];
        const auto &dd = [dst gmValidatedDesc];
        const auto &dl = [dst gmLinearLayout];
        if (sourceLevel >= sl.mips.size() || destinationLevel >= dl.mips.size()) {
            return make_native_objc_error(5, @"texture-to-texture mip level out of bounds");
        }
        const auto &sml = sl.mips[sourceLevel];
        const auto &dml = dl.mips[destinationLevel];
        const uint64_t rowBytes = ((sourceSize.width + sd.blk_w - 1u) / sd.blk_w) * sd.bpe;
        const uint64_t rowCount = (sourceSize.height + sd.blk_h - 1u) / sd.blk_h;
        const uint64_t sBase = sourceSlice * sl.slice_stride_bytes + sml.byte_offset;
        const uint64_t dBase = destinationSlice * dl.slice_stride_bytes + dml.byte_offset;

        const uint64_t srcX64 = sourceOrigin.x / sd.blk_w;
        const uint64_t srcY64 = sourceOrigin.y / sd.blk_h;
        const uint64_t dstX64 = destinationOrigin.x / dd.blk_w;
        const uint64_t dstY64 = destinationOrigin.y / dd.blk_h;
        const uint64_t srcPitchPx64 = sd.bpe ? (sml.pitch_bytes / sd.bpe) : 0ull;
        const uint64_t dstPitchPx64 = dd.bpe ? (dml.pitch_bytes / dd.bpe) : 0ull;
        const uint64_t widthPx64 = sd.bpe ? (rowBytes / sd.bpe) : 0ull;
        const uint64_t srcSlicePx64 = srcPitchPx64 * (srcY64 + rowCount);
        const uint64_t dstSlicePx64 = dstPitchPx64 * (dstY64 + rowCount);
        const bool trySubWin =
            (sourceSize.depth == 1u && sd.bpe > 0u && sd.bpe == dd.bpe &&
             (sml.pitch_bytes % sd.bpe) == 0ull &&
             (dml.pitch_bytes % dd.bpe) == 0ull &&
             (rowBytes % sd.bpe) == 0ull &&
             srcPitchPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             dstPitchPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             widthPx64 <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             rowCount <= GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX &&
             srcSlicePx64 <= (1ull << 28u) &&
             dstSlicePx64 <= (1ull << 28u));
        gm_native_sdma7_linear_sw_op_t lsw = {};
        if (trySubWin) {
            lsw.src_va = [src gmBaseGpuVA] + sBase + sourceOrigin.z * sml.slice_bytes;
            lsw.dst_va = [dst gmBaseGpuVA] + dBase + destinationOrigin.z * dml.slice_bytes;
            lsw.src_x = static_cast<uint32_t>(srcX64);
            lsw.src_y = static_cast<uint32_t>(srcY64);
            lsw.src_pitch_px = static_cast<uint32_t>(srcPitchPx64);
            lsw.src_slice_pitch_px = static_cast<uint32_t>(srcSlicePx64);
            lsw.dst_x = static_cast<uint32_t>(dstX64);
            lsw.dst_y = static_cast<uint32_t>(dstY64);
            lsw.dst_pitch_px = static_cast<uint32_t>(dstPitchPx64);
            lsw.dst_slice_pitch_px = static_cast<uint32_t>(dstSlicePx64);
            lsw.width = static_cast<uint32_t>(widthPx64);
            lsw.height = static_cast<uint32_t>(rowCount);
            lsw.depth = 1u;
            lsw.bpe = static_cast<uint8_t>(sd.bpe);
        }

        auto buildRows = [&]() {
            std::vector<NativeComputeRunner::NativeSdmaCopySpec> ops;
            ops.reserve(static_cast<size_t>(sourceSize.depth * rowCount));
            for (uint64_t z = 0; z < sourceSize.depth; ++z) {
                const uint64_t sZ = sBase + (sourceOrigin.z + z) * sml.slice_bytes;
                const uint64_t dZ = dBase + (destinationOrigin.z + z) * dml.slice_bytes;
                for (uint64_t r = 0; r < rowCount; ++r) {
                    const uint64_t sOff =
                        sZ + ((sourceOrigin.y / sd.blk_h) + r) * sml.pitch_bytes + (sourceOrigin.x / sd.blk_w) * sd.bpe;
                    const uint64_t dOff =
                        dZ + ((destinationOrigin.y / dd.blk_h) + r) * dml.pitch_bytes + (destinationOrigin.x / dd.blk_w) * dd.bpe;
                    ops.push_back({[src gmBaseGpuVA] + sOff, [dst gmBaseGpuVA] + dOff, rowBytes});
                }
            }
            return ops;
        };
        return submit_linear_2d_or_rows_async(
            *core, trySubWin ? &lsw : nullptr, buildRows, dst, {src, dst}, "tex->tex", out);
    }];
}

} // namespace gm::native::mtl
