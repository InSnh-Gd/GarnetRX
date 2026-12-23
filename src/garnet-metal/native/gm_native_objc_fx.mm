/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_fx.mm - Pure-native MetalFX FSR 3.1.6 bridge over
 * gm_native_fsr3_layout.*, gm_native_fx_runner.*, and verified SHA-256
 * GMNIRB1 fsr3_gfx12.gmnirb1 (zero Vulkan, zero runtime SPIR-V).
 */
#import "gm_native_objc_fx.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_texture.h"

#include "gm_native_mtl_apps_state.h"
#include "gm_native_nir_bundle.h"

#import <objc/message.h>
#import <objc/runtime.h>

#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

static std::string resolve_fsr3_bundle_path() {
    if (const char *env = std::getenv("GARNET_FSR3_BUNDLE_PATH"); env && env[0]) {
        return std::string(env);
    }
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&resolve_fsr3_bundle_path), &info) && info.dli_fname) {
        std::string binPath(info.dli_fname);
        auto pos = binPath.rfind("/Contents/MacOS/");
        if (pos != std::string::npos) {
            return binPath.substr(0, pos) + "/Contents/Resources/fsr3_gfx12.gmnirb1";
        }
    }
    return {};
}

static std::shared_ptr<gm::native::Gmnirb1Bundle> get_fsr3_bundle(std::string &outError) {
    static std::mutex sMutex;
    static std::shared_ptr<gm::native::Gmnirb1Bundle> sBundle;
    static std::string sLoadedPath;

    std::lock_guard<std::mutex> lock(sMutex);
    const std::string path = resolve_fsr3_bundle_path();
    if (path.empty()) {
        outError = "fsr3_gfx12.gmnirb1 path not found (set GARNET_FSR3_BUNDLE_PATH or stage in Resources/)";
        return nullptr;
    }
    if (sBundle && sBundle->is_loaded() && sLoadedPath == path) {
        return sBundle;
    }

    auto b = std::make_shared<gm::native::Gmnirb1Bundle>();
    const auto st = b->load_from_file(path, 0ull);
    if (st != gm::native::Gmnirb1Status::Ok) {
        outError = std::string("Gmnirb1Bundle::load_from_file(") + path + ") failed: " +
                   gm::native::gmnirb1_status_name(st);
        return nullptr;
    }
    sBundle = b;
    sLoadedPath = path;
    return sBundle;
}

static NSUInteger get_uint_prop(id obj, const char *selName, NSUInteger fallback = 0) {
    if (!obj) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

static BOOL read_fx_config_from_desc(id descriptor,
                                     bool isInterpolator,
                                     gm::native::mtl::FxScalerConfig &outCfg,
                                     std::string &outError) {
    if (!descriptor) {
        outError = "MetalFX descriptor is nil";
        return NO;
    }
    outCfg = {};
    outCfg.input_width = static_cast<uint32_t>(get_uint_prop(descriptor, "inputWidth", 0));
    outCfg.input_height = static_cast<uint32_t>(get_uint_prop(descriptor, "inputHeight", 0));
    outCfg.output_width = static_cast<uint32_t>(get_uint_prop(descriptor, "outputWidth", 0));
    outCfg.output_height = static_cast<uint32_t>(get_uint_prop(descriptor, "outputHeight", 0));
    outCfg.color_fmt = static_cast<uint64_t>(get_uint_prop(descriptor, "colorTextureFormat", 0));
    outCfg.depth_fmt = static_cast<uint64_t>(get_uint_prop(descriptor, "depthTextureFormat", 0));
    outCfg.motion_fmt = static_cast<uint64_t>(get_uint_prop(descriptor, "motionTextureFormat", 0));
    outCfg.output_fmt = static_cast<uint64_t>(get_uint_prop(descriptor, "outputTextureFormat", 0));
    outCfg.is_interpolator = isInterpolator;
    return gm::native::mtl::validate_fx_scaler_config(outCfg, outError) ? YES : NO;
}

static BOOL build_fsr3_stage_table_and_dispatch(
    GarnetNativeCommandBuffer *cmdBuf,
    const gm::native::NativeFsr3DispatchPlan &plan,
    const gm::native::NativeCompiledKernel &kernel,
    id colorTex,
    id depthTex,
    id motionTex,
    id reactiveTex,
    id outputTex,
    const float paramsData[16],
    uint32_t outW,
    uint32_t outH,
    NSError * _Nullable * _Nullable error) {
    auto core = [cmdBuf gmCore];
    if (!core) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"device core null");
        return NO;
    }

    /* Populate Stage Table dynamically from decoded GMFL1 binding metadata:
     *   - UniformBuffer (cbFSR3Upscaler / cbFSR3FI): zero-initialized UBO >= cbytes
     *   - SampledImage (SRV slots 0..2): map motion / depth / color textures
     *   - StorageImage (UAV slots 64+): bind output or real scratch RGBA16F/R32 image BO
     * Note: real SQ_IMG_RSRC descriptors are written directly using GarnetNativeTexture. */
    uint8_t stageBytes[8192];
    std::memset(stageBytes, 0, sizeof(stageBytes));
    std::vector<gm::native::NativeBuffer> tempBOs;
    auto freeTemps = [&]() {
        if (!tempBOs.empty()) {
            std::lock_guard<std::mutex> lock(core->runnerMutex);
            for (auto &bo : tempBOs) core->runner->free_buffer(bo);
            tempBOs.clear();
        }
    };

    uint64_t cbVA = 0ull;
    uint32_t maxCbBytes = 256u;
    for (uint32_t i = 0u; i < plan.layout.binding_count; ++i) {
        if (plan.layout.bindings[i].kind == gm::native::NativeFsr3DescKind::UniformBuffer &&
            plan.layout.bindings[i].constant_bytes > maxCbBytes) {
            maxCbBytes = (plan.layout.bindings[i].constant_bytes + 255u) & ~255u;
        }
    }
    std::vector<uint8_t> cbData(maxCbBytes, 0u);
    std::memcpy(cbData.data(), paramsData, std::min<size_t>(maxCbBytes, 16u * sizeof(float)));
    if (![cmdBuf gmAllocateTransientBytes:cbData.data()
                                  length:cbData.size()
                                outGpuVA:cbVA
                                   error:error]) {
        return NO;
    }

    std::vector<uint64_t> bufVAs;
    std::vector<uint32_t> accessFlags;
    bufVAs.push_back(cbVA);
    accessFlags.push_back(GM_NATIVE_HAZARD_ACCESS_READ);

    auto pickTexForSlot = [&](const gm::native::NativeFsr3Binding &b) -> id {
        if (std::strstr(b.name, "motion")) return motionTex;
        if (std::strstr(b.name, "depth")) return depthTex;
        if (std::strstr(b.name, "reactive") || std::strstr(b.name, "prev")) return reactiveTex ?: colorTex;
        if (std::strstr(b.name, "color")) return colorTex;
        if (std::strstr(b.name, "output")) return outputTex;
        return outputTex;
    };

    /* Write SQ_IMG_RSRC / SQ_IMG_SAMP descriptors into Stage Table at exact
     * gm_mesa_aco_descriptors.cpp offsets:
     *   [0..7]        : cbFSR3Upscaler / cbFSR3FI VA (buffer slot 0)
     *   [512..515]    : buffer slot 0 byte length
     *   [1024..5119]  : 128 x 32B T# descriptors (tex slot = 32 + binding => offset = 1024 + binding*32)
     *   [5120..5631]  : 32 x 16B S# descriptors (samp slot = 160 + (binding - 192)) */
    constexpr size_t kBufLenBase = 512u;
    constexpr size_t kTexDescBase = 1024u;
    constexpr size_t kSampDescBase = 5120u;
    std::memcpy(stageBytes + 0u, &cbVA, sizeof(cbVA));
    const uint32_t cbLen = static_cast<uint32_t>(cbData.size());
    std::memcpy(stageBytes + kBufLenBase, &cbLen, sizeof(cbLen));

    for (uint32_t i = 0u; i < plan.layout.binding_count; ++i) {
        const auto &b = plan.layout.bindings[i];
        if (b.kind == gm::native::NativeFsr3DescKind::SampledImage ||
            b.kind == gm::native::NativeFsr3DescKind::StorageImage) {
            if (b.slot >= 128u) continue;
            id texObj = pickTexForSlot(b);
            uint32_t rsrc[8] = {};
            if (texObj && [texObj isKindOfClass:[GarnetNativeTexture class]]) {
                NSError *rErr = nil;
                (void)[static_cast<GarnetNativeTexture *>(texObj) gmBuildSqImgRsrc:rsrc error:&rErr];
            }
            if (rsrc[0] == 0u) {
                /* Allocate a real zeroed scratch backing buffer for intermediate/unbound image slots. */
                gm::native::NativeBuffer sbo{};
                std::string aErr;
                const uint64_t sz = std::max<uint64_t>(4096ull,
                    static_cast<uint64_t>(outW) * static_cast<uint64_t>(outH) * 8ull);
                std::lock_guard<std::mutex> lock(core->runnerMutex);
                if (core->runner->alloc_buffer(sz, false, sbo, aErr)) {
                    if (sbo.cpu) std::memset(sbo.cpu, 0, static_cast<size_t>(sz));
                    rsrc[0] = static_cast<uint32_t>(sbo.gpu_va & 0xFFFFFFFFull);
                    rsrc[1] = static_cast<uint32_t>((sbo.gpu_va >> 32u) & 0xFFFFull);
                    tempBOs.push_back(sbo);
                }
            }
            const size_t tableOff = kTexDescBase + static_cast<size_t>(b.slot) * 32u;
            if (tableOff + 32u <= sizeof(stageBytes)) {
                std::memcpy(stageBytes + tableOff, rsrc, sizeof(rsrc));
            }
        } else if (b.kind == gm::native::NativeFsr3DescKind::Sampler) {
            const uint32_t sIdx = (b.slot >= 192u) ? (b.slot - 192u) : b.slot;
            if (sIdx < 32u) {
                const uint32_t samp[4] = {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u};
                const size_t tableOff = kSampDescBase + static_cast<size_t>(sIdx) * 16u;
                if (tableOff + 16u <= sizeof(stageBytes)) {
                    std::memcpy(stageBytes + tableOff, samp, sizeof(samp));
                }
            }
        }
    }

    uint64_t stageVA = 0ull;
    if (![cmdBuf gmAllocateTransientBytes:stageBytes
                                  length:sizeof(stageBytes)
                                outGpuVA:stageVA
                                   error:error]) {
        freeTemps();
        return NO;
    }

    const uint32_t local[3] = {
        plan.layout.local_size[0] ? plan.layout.local_size[0] : 8u,
        plan.layout.local_size[1] ? plan.layout.local_size[1] : 8u,
        plan.layout.local_size[2] ? plan.layout.local_size[2] : 1u,
    };

    gm::native::NativeDispatchSpec disp;
    disp.kernel = &kernel;
    disp.threads[0] = local[0];
    disp.threads[1] = local[1];
    disp.threads[2] = local[2];
    disp.groups[0] = plan.groups[0];
    disp.groups[1] = plan.groups[1];
    disp.groups[2] = plan.groups[2];
    disp.custom_stage_table_va = stageVA;
    disp.buffer_vas = bufVAs;
    disp.buffer_access_flags = accessFlags;

    gm::native::NativeSubmitResult res;
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        res = core->runner->run_dispatches({disp});
    }
    freeTemps();
    if (!res.ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"FSR 3.1.6 dispatch '%s' failed: %s",
                                              plan.nir_entry_name.c_str(), res.error.c_str()]);
        }
        return NO;
    }
    return YES;
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeFXTemporalScaler
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeFXTemporalScaler {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::shared_ptr<gm::native::Gmnirb1Bundle> _bundle;
    gm::native::NativeFsr3DispatchPlan _plan;
    gm::native::NativeCompiledKernel _kernel;
    BOOL _compiled;
    uint32_t _dispatchedPasses;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               bundle:(std::shared_ptr<gm::native::Gmnirb1Bundle>)bundle
                               config:(const gm::native::mtl::FxScalerConfig &)cfg
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    uint32_t groups[3] = {1u, 1u, 1u};
    if (!gm::native::mtl::compute_fx_groups_2d(cfg.output_width, cfg.output_height, 8u, 8u, groups)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid FSR3 output dims");
        return nil;
    }

    /* Plan FSR 3.1.6 Upscaler pass 0 (prepare/luma) with verified zero-SPIR-V GMNIRB1. */
    if (!gm::native::native_fsr3_plan_dispatch(
            *bundle, gm::native::NativeFsr3Effect::Upscaler, 0u, 0u, groups, 0u, _plan)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"fsr3_gfx12.gmnirb1 missing valid Upscaler pass 0 entry/layout");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _bundle = std::move(bundle);
    _inputWidth = cfg.input_width;
    _inputHeight = cfg.input_height;
    _outputWidth = cfg.output_width;
    _outputHeight = cfg.output_height;
    _colorTextureFormat = static_cast<MTLPixelFormat>(cfg.color_fmt);
    _depthTextureFormat = static_cast<MTLPixelFormat>(cfg.depth_fmt);
    _motionTextureFormat = static_cast<MTLPixelFormat>(cfg.motion_fmt);
    _outputTextureFormat = static_cast<MTLPixelFormat>(cfg.output_fmt);
    _motionVectorScaleX = 1.0f;
    _motionVectorScaleY = 1.0f;
    return self;
}

- (NSUInteger)gmLoadedBundleEntries {
    return _bundle ? _bundle->entries().size() : 0;
}

- (NSString *)gmPlannedEntryName {
    return [NSString stringWithUTF8String:_plan.nir_entry_name.c_str()] ?: @"";
}

- (uint32_t)gmDispatchedPassCount {
    return _dispatchedPasses;
}

- (void)encodeToCommandBuffer:(id)commandBuffer {
    if (!commandBuffer || ![commandBuffer isKindOfClass:[GarnetNativeCommandBuffer class]]) {
        return;
    }
    auto *cb = static_cast<GarnetNativeCommandBuffer *>(commandBuffer);
    if (!_colorTexture || !_depthTexture || !_motionTexture || !_outputTexture) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"MTLFXTemporalScaler missing required color/depth/motion/output texture")];
        return;
    }
    if ([_outputTexture gmHasIoSurface]) {
        [cb gmMarkIoSurfaceWrite];
    }

    [cb gmAppendExternalBatch:^NSError * _Nullable {
        std::string err;
        if (!_compiled) {
            std::lock_guard<std::mutex> lock(_core->runnerMutex);
            if (!_core->runner || !_core->runner->compile_fsr3_nir(
                    _plan.nir_entry->nir_data,
                    _plan.nir_entry->nir_size,
                    _plan.nir_entry_name,
                    _plan.required_subgroup_size,
                    _kernel,
                    err)) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"FSR 3.1.6 NIR->ACO compile failed: %s",
                                                  err.c_str()]);
            }
            _compiled = YES;
        }
        float params[16] = {
            static_cast<float>(_inputWidth), static_cast<float>(_inputHeight),
            static_cast<float>(_outputWidth), static_cast<float>(_outputHeight),
            _jitterOffsetX, _jitterOffsetY,
            _motionVectorScaleX, _motionVectorScaleY,
            _depthReversed ? 1.0f : 0.0f, _reset ? 1.0f : 0.0f,
            0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        };
        NSError *dErr = nil;
        if (!build_fsr3_stage_table_and_dispatch(
                cb, _plan, _kernel,
                _colorTexture, _depthTexture, _motionTexture, _reactiveMaskTexture, _outputTexture,
                params, static_cast<uint32_t>(_outputWidth), static_cast<uint32_t>(_outputHeight), &dErr)) {
            return dErr;
        }
        _dispatchedPasses += 1u;
        return nil;
    }];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeFXFrameInterpolator
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeFXFrameInterpolator {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::shared_ptr<gm::native::Gmnirb1Bundle> _bundle;
    gm::native::NativeFsr3DispatchPlan _plan;
    gm::native::NativeCompiledKernel _kernel;
    BOOL _compiled;
    uint32_t _dispatchedPasses;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               bundle:(std::shared_ptr<gm::native::Gmnirb1Bundle>)bundle
                               config:(const gm::native::mtl::FxScalerConfig &)cfg
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    uint32_t groups[3] = {1u, 1u, 1u};
    if (!gm::native::mtl::compute_fx_groups_2d(cfg.output_width, cfg.output_height, 8u, 8u, groups)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid FSR3 FI output dims");
        return nil;
    }

    if (!gm::native::native_fsr3_plan_dispatch(
            *bundle, gm::native::NativeFsr3Effect::Interpolation, 0u, 0u, groups, 0u, _plan)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"fsr3_gfx12.gmnirb1 missing valid Interpolation pass 0 entry/layout");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _bundle = std::move(bundle);
    _inputWidth = cfg.input_width;
    _inputHeight = cfg.input_height;
    _outputWidth = cfg.output_width;
    _outputHeight = cfg.output_height;
    _colorTextureFormat = static_cast<MTLPixelFormat>(cfg.color_fmt);
    _depthTextureFormat = static_cast<MTLPixelFormat>(cfg.depth_fmt);
    _motionTextureFormat = static_cast<MTLPixelFormat>(cfg.motion_fmt);
    _outputTextureFormat = static_cast<MTLPixelFormat>(cfg.output_fmt);
    _motionVectorScaleX = 1.0f;
    _motionVectorScaleY = 1.0f;
    _deltaTime = 1.0f / 60.0f;
    return self;
}

- (NSUInteger)gmLoadedBundleEntries {
    return _bundle ? _bundle->entries().size() : 0;
}

- (NSString *)gmPlannedEntryName {
    return [NSString stringWithUTF8String:_plan.nir_entry_name.c_str()] ?: @"";
}

- (uint32_t)gmDispatchedPassCount {
    return _dispatchedPasses;
}

- (void)encodeToCommandBuffer:(id)commandBuffer {
    if (!commandBuffer || ![commandBuffer isKindOfClass:[GarnetNativeCommandBuffer class]]) {
        return;
    }
    auto *cb = static_cast<GarnetNativeCommandBuffer *>(commandBuffer);
    if (!_prevColorTexture || !_colorTexture || !_depthTexture || !_motionTexture || !_outputTexture) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"MTLFXFrameInterpolator missing required input/output texture")];
        return;
    }
    if ([_outputTexture gmHasIoSurface]) {
        [cb gmMarkIoSurfaceWrite];
    }

    [cb gmAppendExternalBatch:^NSError * _Nullable {
        std::string err;
        if (!_compiled) {
            std::lock_guard<std::mutex> lock(_core->runnerMutex);
            if (!_core->runner || !_core->runner->compile_fsr3_nir(
                    _plan.nir_entry->nir_data,
                    _plan.nir_entry->nir_size,
                    _plan.nir_entry_name,
                    _plan.required_subgroup_size,
                    _kernel,
                    err)) {
                return gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"FSR 3.1.6 FI NIR->ACO compile failed: %s",
                                                  err.c_str()]);
            }
            _compiled = YES;
        }
        float params[16] = {
            static_cast<float>(_inputWidth), static_cast<float>(_inputHeight),
            static_cast<float>(_outputWidth), static_cast<float>(_outputHeight),
            _jitterOffsetX, _jitterOffsetY,
            _motionVectorScaleX, _motionVectorScaleY,
            _depthReversed ? 1.0f : 0.0f, _shouldResetHistory ? 1.0f : 0.0f,
            _deltaTime, _nearPlane, _farPlane, _fieldOfView, _aspectRatio, 0.0f,
        };
        NSError *dErr = nil;
        if (!build_fsr3_stage_table_and_dispatch(
                cb, _plan, _kernel,
                _colorTexture, _depthTexture, _motionTexture, _prevColorTexture, _outputTexture,
                params, static_cast<uint32_t>(_outputWidth), static_cast<uint32_t>(_outputHeight), &dErr)) {
            return dErr;
        }
        _dispatchedPasses += 1u;
        return nil;
    }];
}

@end

/* -------------------------------------------------------------------------
 * GarnetDevice (GarnetM5Fx)
 * ------------------------------------------------------------------------- */

@implementation GarnetDevice (GarnetM5Fx)

- (BOOL)supportsMetalFXTemporalScaler {
    std::string err;
    return get_fsr3_bundle(err) != nullptr ? YES : NO;
}

- (BOOL)supportsMetalFXFrameInterpolator {
    std::string err;
    return get_fsr3_bundle(err) != nullptr ? YES : NO;
}

- (nullable id)newTemporalScalerWithDescriptor:(id)descriptor {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) return nil;
    gm::native::mtl::FxScalerConfig cfg{};
    std::string err;
    if (!read_fx_config_from_desc(descriptor, false, cfg, err)) return nil;
    auto bundle = get_fsr3_bundle(err);
    if (!bundle) return nil;
    return [[GarnetNativeFXTemporalScaler alloc] initWithCore:core
                                                       device:self
                                                       bundle:bundle
                                                       config:cfg
                                                        error:nil];
}

- (nullable id)newFrameInterpolatorWithDescriptor:(id)descriptor {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) return nil;
    gm::native::mtl::FxScalerConfig cfg{};
    std::string err;
    if (!read_fx_config_from_desc(descriptor, true, cfg, err)) return nil;
    auto bundle = get_fsr3_bundle(err);
    if (!bundle) return nil;
    return [[GarnetNativeFXFrameInterpolator alloc] initWithCore:core
                                                          device:self
                                                          bundle:bundle
                                                          config:cfg
                                                           error:nil];
}

@end
