/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#import "gm_native_objc_fx_backend.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_sync.h"

#include "gm_native_fsr3_layout.h"
#include "gm_native_nir_bundle.h"

#import <objc/runtime.h>

#include <cstdlib>
#include <dlfcn.h>
#include <map>
#include <mutex>

#if defined(GARNET_NATIVE_FSR3)
#include "../../garnet-fx/garnet_fx_denoise_params.h"
#include "gm_fsr3_slots.h"

#include "host-compat.h"
#include <api/internal/ffx_interface.h>
#include <api/internal/ffx_util.h>
#include <framegeneration/fsr3/include/ffx_frameinterpolation.h>
#include <framegeneration/fsr3/include/ffx_opticalflow.h>
#include <upscalers/fsr3/include/ffx_fsr3upscaler.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <vector>
#endif

using gm::native::Gmnirb1Bundle;
using gm::native::NativeFsr3DescKind;
using gm::native::NativeFsr3Layout;

namespace {

std::string bundle_path() {
    if (const char *env = std::getenv("GARNET_FSR3_BUNDLE_PATH"); env && env[0])
        return env;
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(&bundle_path), &info) && info.dli_fname) {
        const std::string binary(info.dli_fname);
        const auto pos = binary.rfind("/Contents/MacOS/");
        if (pos != std::string::npos)
            return binary.substr(0, pos) + "/Contents/Resources/fsr3_gfx12.gmnirb1";
    }
    return {};
}

/* Loading hashes about 76 MB, so the result is shared by the whole process. */
std::shared_ptr<Gmnirb1Bundle> shared_bundle(std::string &error) {
    static std::mutex mutex;
    static std::shared_ptr<Gmnirb1Bundle> bundle;
    static std::string loaded_path;
    std::lock_guard<std::mutex> lock(mutex);
    const std::string path = bundle_path();
    if (path.empty()) {
        error = "fsr3_gfx12.gmnirb1 was not found";
        return nullptr;
    }
    if (bundle && loaded_path == path)
        return bundle;
    auto candidate = std::make_shared<Gmnirb1Bundle>();
    const auto status = candidate->load_from_file(path, 0ull);
    if (status != gm::native::Gmnirb1Status::Ok) {
        error = std::string("fsr3_gfx12.gmnirb1 cannot be used: ") + gm::native::gmnirb1_status_name(status);
        return nullptr;
    }
    /* Older bundles lack the kernels outside the SDK; every effect would fail later. */
    const uint32_t one[3] = {1u, 1u, 1u};
    for (uint32_t i = 0u; i < gm::native::kNativeFxKernelCount; ++i) {
        gm::native::NativeFsr3DispatchPlan plan;
        if (!gm::native::native_fx_plan_kernel(*candidate, static_cast<gm::native::NativeFxKernel>(i), one, plan)) {
            error = "fsr3_gfx12.gmnirb1 has no MetalFX helper kernels; bake it again";
            return nullptr;
        }
    }
    bundle = std::move(candidate);
    loaded_path = path;
    return bundle;
}

} // namespace

#if !defined(GARNET_NATIVE_FSR3)

namespace gm::native::fx {

bool effects_available(GarnetDevice *, std::string &error) {
    error = "this build has no FidelityFX SDK (build-native-metal.sh --fsr3-sdk)";
    return false;
}

size_t bundle_entry_count(GarnetDevice *) {
    std::string error;
    const auto bundle = shared_bundle(error);
    return bundle ? bundle->entries().size() : 0u;
}

std::unique_ptr<Effect> create_effect(GarnetDevice *device, const EffectDesc &, bool, std::string &error) {
    effects_available(device, error);
    return nullptr;
}

} // namespace gm::native::fx

#else

/* A bundled kernel seen by the encoder as an ordinary compute pipeline. */
__attribute__((visibility("hidden")))
@interface GarnetNativeFXKernel : GarnetNativeComputePipelineState
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 name:(const std::string &)name
                               layout:(const NativeFsr3Layout &)layout
                               kernel:(const gm::native::NativeCompiledKernel &)kernel;
- (const NativeFsr3Layout &)gmLayout;
- (const std::string &)gmEntry;
@end

@implementation GarnetNativeFXKernel {
    __weak GarnetDevice *_fxDevice;
    GarnetNativeFunction *_fxFunction;
    NativeFsr3Layout _fxLayout;
    gm::native::NativeCompiledKernel _fxKernel;
    std::string _entry;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 name:(const std::string &)name
                               layout:(const NativeFsr3Layout &)layout
                               kernel:(const gm::native::NativeCompiledKernel &)kernel {
    gm::native::mtl::ComputeResources resources;
    resources.hasImages = true;
    /* The encoder builds the binding table from this; compiled kernels get theirs from AIR. */
    auto bindings = std::make_shared<gm::native::NativeKernelBindings>();
    constexpr uint8_t kDim2D = 2u;
    for (uint32_t i = 0u; i < layout.binding_count; ++i) {
        const auto &binding = layout.bindings[i];
        switch (binding.kind) {
        case NativeFsr3DescKind::SampledImage:
        case NativeFsr3DescKind::StorageImage:
            if (binding.slot >= gm::native::kNativeComputeTexDescLimit) return nil;
            /* Storage images may also be read; the texture only has to allow writes. */
            bindings->images.push_back({static_cast<uint8_t>(binding.slot), kDim2D,
                                        static_cast<uint8_t>(binding.kind == NativeFsr3DescKind::SampledImage ? 1u : 2u)});
            break;
        case NativeFsr3DescKind::Sampler:
            if (binding.slot < 192u || binding.slot > 193u) return nil;
            bindings->sampler_mask |= 1u << (binding.slot - 192u);
            break;
        default: {
            const uint32_t slot = gm_fsr3_buffer_slot(binding.slot);
            if (slot == kGmFsr3InvalidSlot) return nil;
            if (binding.kind == NativeFsr3DescKind::StorageBuffer && binding.slot >= 64u)
                resources.bufferWriteMask |= 1u << slot;
            else
                resources.bufferReadOnlyMask |= 1u << slot;
            break;
        }
        }
    }
    if (!(self = [super init])) return nil;
    _fxDevice = device;
    _fxLayout = layout;
    _fxKernel = kernel;
    _fxKernel.bindings = std::move(bindings);
    _entry = name;
    NSString *label = @(name.c_str());
    _fxFunction = [[GarnetNativeFunction alloc] initWithCore:std::move(core)
                                                      device:device
                                                        name:label
                                                   entryName:label
                                                functionType:MTLFunctionTypeKernel
                                                 bitcodeData:[NSData data]
                                                 reqdWGSize0:layout.local_size[0]
                                                 reqdWGSize1:layout.local_size[1]
                                                 reqdWGSize2:layout.local_size[2]
                                        maxTotalThreadsPerTG:0u
                                         requiresSimdgroup32:kernel.wave_size == 32u];
    _fxFunction.gmComputeResources = resources;
    return self;
}

- (GarnetDevice *)device { return _fxDevice; }
- (NSString *)label { return _fxFunction.name; }
- (GarnetNativeFunction *)gmFunction { return _fxFunction; }
- (const NativeFsr3Layout &)gmLayout { return _fxLayout; }
- (const std::string &)gmEntry { return _entry; }
- (NSUInteger)threadExecutionWidth { return _fxKernel.wave_size; }
- (NSUInteger)staticThreadgroupMemoryLength { return _fxKernel.lds_bytes; }
- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return NSUInteger(_fxLayout.local_size[0]) * _fxLayout.local_size[1] * _fxLayout.local_size[2];
}
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (BOOL)gmChecksAddresses { return YES; }
- (const std::shared_ptr<const gm::native::NativeKernelBindings> &)gmBindings { return _fxKernel.bindings; }
- (uint64_t)gmEnsureIcbMirrorGpuVA { return 0ull; }
- (BOOL)gmMatchesMlxWmma:(gm::native::NativeWmmaKernelMatch &)outMatch {
    (void)outMatch;
    return NO;
}
- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
                      outKernel:(gm::native::NativeCompiledKernel &)outKernel
                          error:(NSError * _Nullable * _Nullable)error {
    if (partial || std::memcmp(localSize, _fxLayout.local_size, sizeof(_fxLayout.local_size)) != 0) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"MetalFX kernels have a fixed threadgroup size");
        return NO;
    }
    outKernel = _fxKernel;
    return YES;
}
@end

/* Kernels and samplers of one device. The runner keeps uploaded code until the device goes
 * away, so kernels are shared by all effects instead of being compiled per effect. */
static NSString *const kGmFxExposureSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void gm_fx_exposure_scale(texture2d<float, access::read> src [[texture(0)]],\n"
     "                                 texture2d<float, access::write> dst [[texture(1)]],\n"
     "                                 constant float &pre_exposure [[buffer(0)]]) {\n"
     "    float e = src.read(uint2(0, 0)).x;\n"
     "    float out_e = (e == 0.0f ? 1.0f : e) / pre_exposure;\n"
     "    dst.write(float4(out_e, 0.0f, 0.0f, 0.0f), uint2(0, 0));\n"
     "}\n"
     "kernel void gm_fx_exposure_const(texture2d<float, access::write> dst [[texture(0)]],\n"
     "                                 constant float &pre_exposure [[buffer(0)]]) {\n"
     "    dst.write(float4(1.0f / pre_exposure, 0.0f, 0.0f, 0.0f), uint2(0, 0));\n"
     "}\n";

__attribute__((visibility("hidden")))
@interface GarnetNativeFXLibrary : NSObject
@property (nonatomic, readonly, strong) id pointSampler;
@property (nonatomic, readonly, strong) id linearSampler;
+ (nullable GarnetNativeFXLibrary *)libraryForDevice:(GarnetDevice *)device error:(std::string &)error;
- (const Gmnirb1Bundle &)gmBundle;
- (nullable GarnetNativeFXKernel *)kernelForPlan:(const gm::native::NativeFsr3DispatchPlan &)plan
                                           error:(std::string &)error;
- (nullable id<MTLComputePipelineState>)exposurePipelineWithSource:(BOOL)hasSource error:(std::string &)error;
@end

@implementation GarnetNativeFXLibrary {
    __weak GarnetDevice *_device;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::shared_ptr<Gmnirb1Bundle> _bundle;
    NSMutableDictionary<NSString *, GarnetNativeFXKernel *> *_kernels;
    id<MTLLibrary> _exposureLibrary;
    id<MTLComputePipelineState> _exposureScalePipeline;
    id<MTLComputePipelineState> _exposureConstPipeline;
}

+ (nullable GarnetNativeFXLibrary *)libraryForDevice:(GarnetDevice *)device error:(std::string &)error {
    static char key;
    if (!device) {
        error = "the device is gone";
        return nil;
    }
    @synchronized (device) {
        GarnetNativeFXLibrary *library = objc_getAssociatedObject(device, &key);
        if (library) return library;
        auto core = [device gmDeviceCore];
        if (!core || !core->runner || !core->runner->is_initialized() || !core->surfaceCtxReady) {
            error = "the device cannot run compute kernels with textures";
            return nil;
        }
        auto bundle = shared_bundle(error);
        if (!bundle) return nil;
        library = [GarnetNativeFXLibrary new];
        library->_device = device;
        library->_core = std::move(core);
        library->_bundle = std::move(bundle);
        library->_kernels = [NSMutableDictionary dictionary];
        for (int linear = 0; linear < 2; ++linear) {
            MTLSamplerDescriptor *desc = [MTLSamplerDescriptor new];
            desc.minFilter = desc.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            desc.mipFilter = linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
            desc.sAddressMode = desc.tAddressMode = desc.rAddressMode = MTLSamplerAddressModeClampToEdge;
            id sampler = [device newSamplerStateWithDescriptor:desc];
            if (!sampler) {
                error = "cannot create the FSR samplers";
                return nil;
            }
            if (linear) library->_linearSampler = sampler;
            else library->_pointSampler = sampler;
        }
        objc_setAssociatedObject(device, &key, library, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return library;
    }
}

- (const Gmnirb1Bundle &)gmBundle { return *_bundle; }

- (nullable GarnetNativeFXKernel *)kernelForPlan:(const gm::native::NativeFsr3DispatchPlan &)plan
                                           error:(std::string &)error {
    NSString *key = [NSString stringWithFormat:@"%s/%u", plan.nir_entry_name.c_str(), plan.required_subgroup_size];
    @synchronized (self) {
        GarnetNativeFXKernel *kernel = _kernels[key];
        if (kernel) return kernel;
        gm::native::NativeCompiledKernel compiled;
        {
            std::lock_guard<std::mutex> lock(_core->runnerMutex);
            if (!_core->runner->compile_fsr3_nir(plan.nir_entry->nir_data, plan.nir_entry->nir_size,
                                                 plan.nir_entry_name, plan.required_subgroup_size, compiled, error))
                return nil;
        }
        if (plan.required_subgroup_size && compiled.wave_size != plan.required_subgroup_size) {
            error = plan.nir_entry_name + " was compiled for the wrong subgroup size";
            return nil;
        }
        kernel = [[GarnetNativeFXKernel alloc] initWithCore:_core
                                                     device:_device
                                                       name:plan.nir_entry_name
                                                     layout:plan.layout
                                                     kernel:compiled];
        if (!kernel) {
            error = plan.nir_entry_name + " uses a binding the native encoder does not have";
            return nil;
        }
        _kernels[key] = kernel;
        return kernel;
    }
}

- (nullable id<MTLComputePipelineState>)exposurePipelineWithSource:(BOOL)hasSource error:(std::string &)error {
    @synchronized (self) {
        id<MTLComputePipelineState> cached = hasSource ? _exposureScalePipeline : _exposureConstPipeline;
        if (cached) return cached;
        GarnetDevice *device = _device;
        if (!device) {
            error = "the device is gone";
            return nil;
        }
        NSError *nsErr = nil;
        if (!_exposureLibrary) {
            _exposureLibrary = [(id<MTLDevice>)device newLibraryWithSource:kGmFxExposureSource
                                                                   options:nil
                                                                     error:&nsErr];
            if (!_exposureLibrary) {
                error = std::string("cannot compile MetalFX pre-exposure shader: ") +
                        (nsErr ? nsErr.localizedDescription.UTF8String : "unknown error");
                return nil;
            }
        }
        NSString *fnName = hasSource ? @"gm_fx_exposure_scale" : @"gm_fx_exposure_const";
        id<MTLFunction> fn = [_exposureLibrary newFunctionWithName:fnName];
        if (!fn) {
            error = "cannot find MetalFX pre-exposure kernel function";
            return nil;
        }
        id<MTLComputePipelineState> pipeline = [(id<MTLDevice>)device newComputePipelineStateWithFunction:fn
                                                                                                    error:&nsErr];
        if (!pipeline) {
            error = std::string("cannot build MetalFX pre-exposure pipeline: ") +
                    (nsErr ? nsErr.localizedDescription.UTF8String : "unknown error");
            return nil;
        }
        if (hasSource) _exposureScalePipeline = pipeline;
        else _exposureConstPipeline = pipeline;
        return pipeline;
    }
}
@end

namespace gm::native::fx {
namespace {

/* Optical flow search runs at wave32 on GFX12, the size the SDK shaders are tuned for. */
constexpr uint32_t kSearchWave = 32u;

struct FormatPair {
    FfxApiSurfaceFormat ffx;
    uint64_t mtl;
    uint32_t bytes;
};

constexpr FormatPair kFormats[] = {
    {FFX_API_SURFACE_FORMAT_R8_UNORM, kR8Unorm, 1},
    {FFX_API_SURFACE_FORMAT_R8_UINT, kR8Uint, 1},
    {FFX_API_SURFACE_FORMAT_R8G8_UNORM, kRG8Unorm, 2},
    {FFX_API_SURFACE_FORMAT_R16_FLOAT, kR16Float, 2},
    {FFX_API_SURFACE_FORMAT_R16_SNORM, kR16Snorm, 2},
    {FFX_API_SURFACE_FORMAT_R16_UNORM, kR16Unorm, 2},
    {FFX_API_SURFACE_FORMAT_R16G16_FLOAT, kRG16Float, 4},
    {FFX_API_SURFACE_FORMAT_R16G16_SINT, kRG16Sint, 4},
    {FFX_API_SURFACE_FORMAT_R32_FLOAT, kR32Float, 4},
    {FFX_API_SURFACE_FORMAT_R32_UINT, kR32Uint, 4},
    {FFX_API_SURFACE_FORMAT_R32G32_FLOAT, kRG32Float, 8},
    {FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM, kRGBA8Unorm, 4},
    {FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB, kRGBA8Unorm_sRGB, 4},
    {FFX_API_SURFACE_FORMAT_B8G8R8A8_UNORM, kBGRA8Unorm, 4},
    {FFX_API_SURFACE_FORMAT_B8G8R8A8_SRGB, kBGRA8Unorm_sRGB, 4},
    {FFX_API_SURFACE_FORMAT_R11G11B10_FLOAT, kRG11B10Float, 4},
    {FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM, kRGB10A2Unorm, 4},
    {FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT, kRGBA16Float, 8},
    {FFX_API_SURFACE_FORMAT_R32G32B32A32_FLOAT, kRGBA32Float, 16},
};

#define GM_FX_FORMAT(name) static_assert(static_cast<uint64_t>(MTLPixelFormat##name) == k##name, #name)
GM_FX_FORMAT(R8Unorm);
GM_FX_FORMAT(R8Uint);
GM_FX_FORMAT(RG8Unorm);
GM_FX_FORMAT(R16Float);
GM_FX_FORMAT(R16Snorm);
GM_FX_FORMAT(R16Unorm);
GM_FX_FORMAT(RG16Float);
GM_FX_FORMAT(RG16Sint);
GM_FX_FORMAT(RG16Snorm);
GM_FX_FORMAT(R32Float);
GM_FX_FORMAT(R32Uint);
GM_FX_FORMAT(RG32Float);
GM_FX_FORMAT(RGBA8Unorm);
GM_FX_FORMAT(RGBA8Unorm_sRGB);
GM_FX_FORMAT(RGBA8Snorm);
GM_FX_FORMAT(BGRA8Unorm);
GM_FX_FORMAT(BGRA8Unorm_sRGB);
GM_FX_FORMAT(RGB10A2Unorm);
GM_FX_FORMAT(BGR10A2Unorm);
GM_FX_FORMAT(RG11B10Float);
GM_FX_FORMAT(RGBA16Snorm);
GM_FX_FORMAT(RGBA16Float);
GM_FX_FORMAT(RGBA32Float);
GM_FX_FORMAT(Depth32Float);
#undef GM_FX_FORMAT

const FormatPair *find_ffx_format(uint32_t format) {
    for (const auto &entry : kFormats)
        if (static_cast<uint32_t>(entry.ffx) == format) return &entry;
    return nullptr;
}

GarnetNativeTexture *new_texture(GarnetDevice *device, uint64_t format, uint32_t width, uint32_t height,
                                 uint32_t levels, bool writable, const void *initial, uint32_t bytes_per_row) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor new];
    desc.textureType = MTLTextureType2D;
    desc.pixelFormat = static_cast<MTLPixelFormat>(format);
    desc.width = width;
    desc.height = height;
    desc.mipmapLevelCount = levels;
    desc.usage = MTLTextureUsageShaderRead | (writable ? MTLTextureUsageShaderWrite : 0);
    desc.storageMode = initial ? MTLStorageModeShared : MTLStorageModePrivate;
    id texture = [device newTextureWithDescriptor:desc];
    if (![texture isKindOfClass:GarnetNativeTexture.class]) return nil;
    if (initial)
        [texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
                   mipmapLevel:0
                     withBytes:initial
                   bytesPerRow:bytes_per_row];
    return texture;
}

/* Records kernels into one command buffer, opening encoders as needed. Dispatches in one
 * encoder that touch images are ordered by the native command buffer, so no explicit
 * barriers are needed between passes. */
class Recorder {
public:
    Recorder(GarnetNativeCommandBuffer *command, GarnetNativeFXLibrary *library, id wait_fence, id history_fence,
             bool wait_history, EncodeStats &stats)
        : command_(command), library_(library), stats_(stats) {
        if (GarnetNativeComputeCommandEncoder *encoder = compute()) {
            if (wait_fence) [encoder waitForFence:wait_fence];
            if (wait_history) [encoder waitForFence:history_fence];
        }
    }
    ~Recorder() { close(); }

    GarnetNativeFXLibrary *library() const { return library_; }

    GarnetNativeComputeCommandEncoder *compute() {
        if (blit_) {
            [blit_ endEncoding];
            blit_ = nil;
        }
        if (!compute_) compute_ = [command_ computeCommandEncoder];
        return compute_;
    }

    bool fill_zero(GarnetNativeBuffer *buffer) {
        if (compute_) {
            [compute_ endEncoding];
            compute_ = nil;
        }
        if (!blit_) blit_ = [command_ blitCommandEncoder];
        if (!blit_) return false;
        [blit_ fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:0];
        return true;
    }

    void bind_texture(GarnetNativeTexture *texture, uint32_t slot) {
        if (GarnetNativeComputeCommandEncoder *encoder = compute()) {
            [encoder setTexture:texture atIndex:slot];
            if (slot < 128u) bound_tex_mask_[slot >> 6] |= 1ull << (slot & 63u);
        }
    }

    void bind_buffer(GarnetNativeBuffer *buffer, uint32_t offset, uint32_t slot) {
        if (GarnetNativeComputeCommandEncoder *encoder = compute()) {
            [encoder setBuffer:buffer offset:offset atIndex:slot];
            if (slot < 31u) bound_buf_mask_ |= 1u << slot;
        }
    }

    void bind_bytes(const void *data, size_t bytes, uint32_t slot) {
        if (GarnetNativeComputeCommandEncoder *encoder = compute()) {
            [encoder setBytes:data length:bytes atIndex:slot];
            if (slot < 31u) bound_buf_mask_ |= 1u << slot;
        }
    }

    void clear_bindings() {
        if (!compute_) {
            bound_buf_mask_ = 0u;
            bound_tex_mask_[0] = bound_tex_mask_[1] = 0ull;
            return;
        }
        for (uint32_t m = bound_buf_mask_; m != 0u; m &= m - 1u) {
            const uint32_t slot = static_cast<uint32_t>(__builtin_ctz(m));
            [compute_ setBuffer:nil offset:0 atIndex:slot];
        }
        for (uint32_t word = 0u; word < 2u; ++word) {
            for (uint64_t m = bound_tex_mask_[word]; m != 0ull; m &= m - 1ull) {
                const uint32_t slot = word * 64u + static_cast<uint32_t>(__builtin_ctzll(m));
                [compute_ setTexture:nil atIndex:slot];
            }
        }
        bound_buf_mask_ = 0u;
        bound_tex_mask_[0] = bound_tex_mask_[1] = 0ull;
    }

    /* The caller has bound every resource named by the kernel's layout. */
    bool dispatch(GarnetNativeFXKernel *kernel, const uint32_t groups[3]) {
        GarnetNativeComputeCommandEncoder *encoder = compute();
        if (!encoder) return false;
        const auto &local = [kernel gmLayout].local_size;
        [encoder setSamplerState:library_.pointSampler atIndex:0];
        [encoder setSamplerState:library_.linearSampler atIndex:1];
        [encoder setComputePipelineState:kernel];
        [encoder dispatchThreadgroups:MTLSizeMake(groups[0], groups[1], groups[2])
                threadsPerThreadgroup:MTLSizeMake(local[0], local[1], local[2])];
        clear_bindings();
        ++stats_.passes;
        stats_.last_entry = [kernel gmEntry];
        return true;
    }

    bool dispatch_pipeline(id<MTLComputePipelineState> pipeline, const uint32_t groups[3],
                           const uint32_t threads[3], const char *entry_name) {
        GarnetNativeComputeCommandEncoder *encoder = compute();
        if (!encoder) return false;
        [encoder setComputePipelineState:pipeline];
        [encoder dispatchThreadgroups:MTLSizeMake(groups[0], groups[1], groups[2])
                threadsPerThreadgroup:MTLSizeMake(threads[0], threads[1], threads[2])];
        clear_bindings();
        ++stats_.passes;
        if (entry_name) stats_.last_entry = entry_name;
        return true;
    }

    /* Runs a kernel outside the SDK over `size` pixels. */
    bool run(NativeFxKernel which, const void *constants, size_t constant_bytes,
             std::initializer_list<GarnetNativeTexture *> inputs,
             std::initializer_list<GarnetNativeTexture *> outputs, Size size, std::string &error) {
        const uint32_t groups[3] = {(size.width + 7u) / 8u, (size.height + 7u) / 8u, 1u};
        NativeFsr3DispatchPlan plan;
        if (!native_fx_plan_kernel([library_ gmBundle], which, groups, plan) ||
            plan.layout.local_size[0] != 8u || plan.layout.local_size[1] != 8u) {
            error = "MetalFX helper kernel is missing from the bundle";
            return false;
        }
        GarnetNativeFXKernel *kernel = [library_ kernelForPlan:plan error:error];
        GarnetNativeComputeCommandEncoder *encoder = kernel ? compute() : nil;
        if (!encoder) {
            if (error.empty()) error = "cannot open a compute encoder";
            return false;
        }
        uint32_t slot = 0u;
        for (GarnetNativeTexture *texture : inputs) bind_texture(texture, slot++);
        slot = 64u;
        for (GarnetNativeTexture *texture : outputs) bind_texture(texture, slot++);
        if (constants)
            bind_bytes(constants, constant_bytes, gm_fsr3_buffer_slot(128u));
        return dispatch(kernel, groups);
    }

    void finish(id update_fence, id history_fence) {
        if (GarnetNativeComputeCommandEncoder *encoder = compute()) {
            if (update_fence) [encoder updateFence:update_fence];
            [encoder updateFence:history_fence];
        }
        close();
    }

private:
    GarnetNativeCommandBuffer *command_;
    GarnetNativeFXLibrary *library_;
    EncodeStats &stats_;
    GarnetNativeComputeCommandEncoder *compute_ = nil;
    GarnetNativeBlitCommandEncoder *blit_ = nil;
    uint32_t bound_buf_mask_ = 0u;
    uint64_t bound_tex_mask_[2] = {0ull, 0ull};

    void close() {
        [compute_ endEncoding];
        [blit_ endEncoding];
        compute_ = nil;
        blit_ = nil;
    }
};

struct Resource {
    FfxApiResourceDescription description{};
    GarnetNativeTexture *texture = nil;
    GarnetNativeBuffer *buffer = nil;
    std::vector<GarnetNativeTexture *> levels; /* single-level views for storage access */
    bool borrowed = false;
};

/* FfxInterface over native Metal objects. */
class Backend {
public:
    Backend(GarnetDevice *device, GarnetNativeFXLibrary *library, uint32_t search_wave)
        : device_(device), library_(library), search_wave_(search_wave) {}
    Backend(const Backend &) = delete;
    Backend &operator=(const Backend &) = delete;

    FfxInterface interface();
    bool create_shared(const FfxCreateResourceDescription &desc, FfxApiResource &out) {
        FfxResourceInternal resource{};
        if (create(desc, resource) != FFX_OK) return false;
        out = exported(resource);
        return true;
    }

    /* The returned resource points at storage owned by the backend until finish(). */
    FfxApiResource wrap(GarnetNativeTexture *texture, bool writable) {
        if (!texture) return {};
        auto &resource = wrapped_.emplace_back();
        resource.texture = texture;
        resource.borrowed = true;
        uint32_t format = FFX_API_SURFACE_FORMAT_UNKNOWN;
        const uint64_t mtl = texture.pixelFormat == MTLPixelFormatDepth32Float ? uint64_t(kR32Float) : texture.pixelFormat;
        for (const auto &entry : kFormats)
            if (entry.mtl == mtl) format = entry.ffx;
        resource.description = {FFX_API_RESOURCE_TYPE_TEXTURE2D, format, {uint32_t(texture.width)},
                                {uint32_t(texture.height)}, {1}, 1, FFX_API_RESOURCE_FLAGS_NONE,
                                uint32_t(writable ? FFX_API_RESOURCE_USAGE_UAV : FFX_API_RESOURCE_USAGE_READ_ONLY)};
        FfxApiResource out{};
        out.resource = &resource;
        out.description = resource.description;
        out.state = writable ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ;
        return out;
    }

    void begin(Recorder &recorder) {
        reset_jobs();
        recorder_ = &recorder;
    }
    bool finish(FfxErrorCode sdk_result, std::string &error) {
        recorder_ = nullptr;
        release_borrowed();
        wrapped_.clear();
        reset_jobs();
        if (sdk_result != FFX_OK && error_.empty())
            error_ = "the FidelityFX SDK rejected the frame (" + std::to_string(sdk_result) + ")";
        error = error_;
        return error_.empty();
    }
    const std::string &error() const { return error_; }

private:
    static constexpr size_t kMaxResources = 512u;
    static constexpr size_t kMaxConstantBytes = 256u * 1024u;

    GarnetDevice *__weak device_;
    GarnetNativeFXLibrary *library_;
    uint32_t search_wave_;
    std::array<std::unique_ptr<Resource>, kMaxResources> resources_{};
    std::deque<Resource> wrapped_;
    std::vector<FfxGpuJobDescription> jobs_;
    std::deque<std::vector<uint32_t>> constants_;
    size_t constant_bytes_ = 0u;
    Recorder *recorder_ = nullptr;
    std::string error_;

    static Backend &from(FfxInterface *interface) { return *static_cast<Backend *>(interface->device); }

    FfxErrorCode fail(std::string reason) {
        if (error_.empty()) error_ = std::move(reason);
        return FFX_ERROR_BACKEND_API_ERROR;
    }
    void reset_jobs() {
        jobs_.clear();
        constants_.clear();
        constant_bytes_ = 0u;
    }
    void release_borrowed() {
        for (auto &resource : resources_)
            if (resource && resource->borrowed) resource.reset();
    }
    Resource *find(FfxResourceInternal handle) const {
        const auto index = static_cast<uint32_t>(handle.internalIndex);
        return index < resources_.size() ? resources_[index].get() : nullptr;
    }
    /* Slot 0 stands for "no resource". The SDK also releases index + 1 of every resource,
     * so odd slots stay empty. */
    size_t free_slot() const {
        size_t slot = 2u;
        while (slot < resources_.size() && resources_[slot]) slot += 2u;
        return slot;
    }
    FfxApiResource exported(FfxResourceInternal handle) const {
        Resource *resource = find(handle);
        if (!resource || !resource->texture) return {};
        FfxApiResource out{};
        out.resource = resource;
        out.description = resource->description;
        out.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        return out;
    }

    FfxErrorCode create(const FfxCreateResourceDescription &source, FfxResourceInternal &out);
    FfxErrorCode create_pipeline(const FfxShaderBlob *blob, const FfxPipelineDescription &desc, FfxPipelineState &out);
    bool run(const FfxGpuJobDescription &job);
    bool run_compute(const FfxComputeJobDescription &job);
    bool run_clear(const FfxClearFloatJobDescription &job);
    bool bind_image(uint32_t slot, bool write, FfxResourceInternal handle, uint32_t mip);
    bool bind_buffer(uint32_t slot, FfxResourceInternal handle, uint32_t offset, uint32_t size);
};

FfxErrorCode Backend::create(const FfxCreateResourceDescription &source, FfxResourceInternal &out) {
    out = {};
    const size_t slot = free_slot();
    if (slot >= resources_.size()) return fail("too many FSR resources");
    GarnetDevice *device = device_;
    if (!device) return fail("the device is gone");
    const auto &desc = source.resourceDescription;
    const auto &initial = source.initData;
    auto resource = std::make_unique<Resource>();
    resource->description = desc;

    const bool is_buffer = desc.type == FFX_API_RESOURCE_TYPE_BUFFER;
    const FormatPair *format = is_buffer ? nullptr : find_ffx_format(desc.format);
    if (!is_buffer && (!format || desc.type != FFX_API_RESOURCE_TYPE_TEXTURE2D || !desc.width || !desc.height ||
                       desc.depth != 1))
        return fail("unsupported FSR texture description");

    std::vector<uint8_t> data;
    if (initial.size) {
        const uint64_t expected = is_buffer ? desc.size : uint64_t(desc.width) * desc.height * format->bytes;
        if (initial.size != expected || (!is_buffer && desc.mipCount != 1) ||
            (initial.type != FFX_RESOURCE_INIT_DATA_TYPE_VALUE &&
             (initial.type != FFX_RESOURCE_INIT_DATA_TYPE_BUFFER || !initial.buffer)))
            return fail("invalid FSR initial data");
        data.resize(initial.size);
        if (initial.type == FFX_RESOURCE_INIT_DATA_TYPE_VALUE)
            std::memset(data.data(), initial.value, data.size());
        else
            std::memcpy(data.data(), initial.buffer, data.size());
    }

    if (is_buffer) {
        if (!desc.size || desc.size % 4u) return fail("invalid FSR buffer size");
        id buffer = data.empty() ? [device newBufferWithLength:desc.size options:MTLResourceStorageModePrivate]
                                 : [device newBufferWithBytes:data.data() length:data.size()
                                                      options:MTLResourceStorageModeShared];
        if (![buffer isKindOfClass:GarnetNativeBuffer.class]) return fail("cannot allocate an FSR buffer");
        resource->buffer = buffer;
    } else {
        const bool writable = desc.usage & FFX_API_RESOURCE_USAGE_UAV;
        uint32_t max_levels = 1u;
        for (uint32_t extent = std::max(desc.width, desc.height); extent > 1u; extent >>= 1u) ++max_levels;
        const uint32_t levels = desc.mipCount ? desc.mipCount : max_levels;
        if (levels > max_levels) return fail("too many FSR mip levels");
        resource->description.mipCount = levels;
        resource->texture = new_texture(device, format->mtl, desc.width, desc.height, levels, writable,
                                        data.empty() ? nullptr : data.data(), desc.width * format->bytes);
        if (!resource->texture)
            return fail("cannot allocate a " + std::to_string(desc.width) + "x" + std::to_string(desc.height) +
                        " FSR texture with pixel format " + std::to_string(format->mtl));
        if (writable) {
            for (uint32_t level = 0u; level < levels; ++level) {
                GarnetNativeTexture *view = levels == 1u ? resource->texture :
                    [resource->texture newTextureViewWithPixelFormat:resource->texture.pixelFormat
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(level, 1)
                                                              slices:NSMakeRange(0, 1)];
                if (!view) return fail("cannot create an FSR mip view");
                resource->levels.push_back(view);
            }
        }
    }
    resources_[slot] = std::move(resource);
    out.internalIndex = static_cast<int32_t>(slot);
    return FFX_OK;
}

template <size_t capacity>
bool add_binding(FfxResourceBinding (&entries)[capacity], uint32_t &count, const NativeFsr3Binding &source) {
    const size_t length = ::strnlen(source.name, sizeof(source.name));
    if (count == capacity || !length || length == sizeof(source.name) || length >= FFX_RESOURCE_NAME_SIZE) return false;
    auto &entry = entries[count++];
    entry = {};
    entry.slotIndex = source.slot;
    for (size_t i = 0u; i < length; ++i) {
        if (static_cast<unsigned char>(source.name[i]) > 0x7fu) return false;
        entry.name[i] = source.name[i];
    }
    return true;
}

FfxErrorCode Backend::create_pipeline(const FfxShaderBlob *blob, const FfxPipelineDescription &desc,
                                      FfxPipelineState &out) {
    /* The SDK build replaces shader blobs by keys: effect, pass and permutation. */
    if (!blob || !blob->entryName || std::strcmp(blob->entryName, "GARNET_FSR3_SHADER_KEY") != 0)
        return fail("unexpected FSR shader blob");
    if (desc.stage != FFX_BIND_COMPUTE_SHADER_STAGE || desc.indirectWorkload)
        return fail("unsupported FSR pipeline type");
    NativeFsr3Effect effect;
    switch (static_cast<FfxEffect>(blob->size)) {
    case FFX_EFFECT_FSR3UPSCALER: effect = NativeFsr3Effect::Upscaler; break;
    case FFX_EFFECT_OPTICALFLOW: effect = NativeFsr3Effect::OpticalFlow; break;
    case FFX_EFFECT_FRAMEINTERPOLATION: effect = NativeFsr3Effect::Interpolation; break;
    default: return fail("unknown FSR effect");
    }
    const uint32_t one[3] = {1u, 1u, 1u};
    NativeFsr3DispatchPlan plan;
    if (!native_fsr3_plan_dispatch([library_ gmBundle], effect, blob->cbvCount, blob->srvTextureCount, one,
                                   search_wave_, plan))
        return fail("FSR shader variant is not in the bundle (effect " + std::to_string(blob->size) + ", pass " +
                    std::to_string(blob->cbvCount) + ", options " + std::to_string(blob->srvTextureCount) + ")");
    std::string error;
    GarnetNativeFXKernel *kernel = [library_ kernelForPlan:plan error:error];
    if (!kernel) return fail(error);

    out = {};
    for (uint32_t i = 0u; i < plan.layout.binding_count; ++i) {
        const auto &binding = plan.layout.bindings[i];
        bool bound = true;
        switch (binding.kind) {
        case NativeFsr3DescKind::SampledImage:
            bound = add_binding(out.srvTextureBindings, out.srvTextureCount, binding);
            break;
        case NativeFsr3DescKind::StorageImage:
            bound = add_binding(out.uavTextureBindings, out.uavTextureCount, binding);
            break;
        case NativeFsr3DescKind::StorageBuffer:
            bound = binding.slot < 64u ? add_binding(out.srvBufferBindings, out.srvBufferCount, binding)
                                       : add_binding(out.uavBufferBindings, out.uavBufferCount, binding);
            break;
        case NativeFsr3DescKind::UniformBuffer:
            bound = add_binding(out.constantBufferBindings, out.constCount, binding);
            break;
        case NativeFsr3DescKind::Sampler:
            break;
        default:
            bound = false;
            break;
        }
        if (!bound) return fail(plan.nir_entry_name + " has bindings the SDK cannot describe");
    }
    for (size_t i = 0u; i + 1u < std::size(out.name) && i < std::size(desc.name) && desc.name[i]; ++i)
        out.name[i] = desc.name[i];
    out.pipeline = (__bridge void *)kernel; /* kept alive by the library */
    return FFX_OK;
}

bool Backend::bind_image(uint32_t slot, bool write, FfxResourceInternal handle, uint32_t mip) {
    Resource *resource = find(handle);
    if (!resource || !resource->texture) return false;
    GarnetNativeTexture *texture = resource->texture;
    if (write) {
        if (!(resource->description.usage & FFX_API_RESOURCE_USAGE_UAV)) return false;
        /* The SDK binds every pyramid slot and repeats the last level past the end. */
        if (!resource->borrowed) texture = resource->levels[std::min<size_t>(mip, resource->levels.size() - 1u)];
        else if (mip) return false;
    }
    recorder_->bind_texture(texture, slot);
    return true;
}

bool Backend::bind_buffer(uint32_t slot, FfxResourceInternal handle, uint32_t offset, uint32_t size) {
    Resource *resource = find(handle);
    if (!resource || !resource->buffer || offset % 4u || offset >= resource->description.size ||
        size > resource->description.size - offset)
        return false;
    recorder_->bind_buffer(resource->buffer, offset, gm_fsr3_buffer_slot(slot));
    return true;
}

bool Backend::run_compute(const FfxComputeJobDescription &job) {
    if (!job.pipeline || !job.pipeline->pipeline || job.pipeline->cmdSignature) return false;
    const auto &pipeline = *job.pipeline;
    GarnetNativeFXKernel *kernel = (__bridge GarnetNativeFXKernel *)pipeline.pipeline;
    const NativeFsr3Layout &layout = [kernel gmLayout];
    uint32_t sampled = 0u, storage = 0u, read_buffers = 0u, write_buffers = 0u, constants = 0u;
    for (uint32_t i = 0u; i < layout.binding_count; ++i) {
        const auto &binding = layout.bindings[i];
        bool bound = true;
        switch (binding.kind) {
        case NativeFsr3DescKind::SampledImage:
            bound = sampled < pipeline.srvTextureCount &&
                    bind_image(binding.slot, false, job.srvTextures[sampled].resource, 0u);
            ++sampled;
            break;
        case NativeFsr3DescKind::StorageImage:
            bound = storage < pipeline.uavTextureCount &&
                    bind_image(binding.slot, true, job.uavTextures[storage].resource, job.uavTextures[storage].mip);
            ++storage;
            break;
        case NativeFsr3DescKind::StorageBuffer:
            if (binding.slot < 64u) {
                const auto &input = job.srvBuffers[read_buffers];
                bound = read_buffers < pipeline.srvBufferCount &&
                        bind_buffer(binding.slot, input.resource, input.offset, input.size);
                ++read_buffers;
            } else {
                const auto &output = job.uavBuffers[write_buffers];
                bound = write_buffers < pipeline.uavBufferCount &&
                        bind_buffer(binding.slot, output.resource, output.offset, output.size);
                ++write_buffers;
            }
            break;
        case NativeFsr3DescKind::UniformBuffer: {
            const auto &constant = job.cbs[constants];
            const size_t bytes = size_t(constant.num32BitEntries) * sizeof(uint32_t);
            bound = constants < pipeline.constCount && constant.data && bytes >= binding.constant_bytes;
            if (bound)
                recorder_->bind_bytes(constant.data, bytes, gm_fsr3_buffer_slot(binding.slot));
            ++constants;
            break;
        }
        default:
            break;
        }
        if (!bound) {
            fail([kernel gmEntry] + ": nothing valid is bound to " + binding.name);
            return false;
        }
    }
    for (uint32_t groups : job.dimensions)
        if (!groups || groups > kNativeFsr3MaxGroupsPerDim) {
            fail([kernel gmEntry] + ": invalid dispatch size");
            return false;
        }
    return recorder_->dispatch(kernel, job.dimensions);
}

bool Backend::run_clear(const FfxClearFloatJobDescription &job) {
    Resource *resource = find(job.target);
    if (!resource || resource->borrowed) return false;
    if (resource->buffer) return job.color[0] == 0.0f && recorder_->fill_zero(resource->buffer);
    uint32_t texel[4];
    if (resource->levels.empty() || !clear_texel(resource->texture.pixelFormat, job.color, texel)) return false;
    for (GarnetNativeTexture *level : resource->levels) {
        std::string error;
        if (!recorder_->run(NativeFxKernel::Clear, texel, sizeof(texel), {}, {level},
                            {uint32_t(level.width), uint32_t(level.height)}, error)) {
            fail(error);
            return false;
        }
    }
    return true;
}

bool Backend::run(const FfxGpuJobDescription &job) {
    switch (job.jobType) {
    case FFX_GPU_JOB_COMPUTE: return run_compute(job.computeJobDescriptor);
    case FFX_GPU_JOB_CLEAR_FLOAT: return run_clear(job.clearJobDescriptor);
    case FFX_GPU_JOB_BARRIER:
    case FFX_GPU_JOB_DISCARD: return true;
    default: return false;
    }
}

FfxInterface Backend::interface() {
    FfxInterface interface{};
    interface.device = this;
    interface.scratchBuffer = this;
    interface.scratchBufferSize = sizeof(*this);
    interface.fpCreateBackendContext = [](FfxInterface *, FfxEffect, FfxEffectBindlessConfig *,
                                          FfxUInt32 *context) -> FfxErrorCode {
        *context = 0;
        return FFX_OK;
    };
    interface.fpDestroyBackendContext = [](FfxInterface *, FfxUInt32) -> FfxErrorCode { return FFX_OK; };
    interface.fpGetDeviceCapabilities = [](FfxInterface *self, FfxDeviceCapabilities *caps) -> FfxErrorCode {
        *caps = {};
        caps->maximumSupportedShaderModel = FFX_SHADER_MODEL_6_2;
        caps->waveLaneCountMin = caps->waveLaneCountMax = from(self).search_wave_;
        return FFX_OK;
    };
    interface.fpCreateResource = [](FfxInterface *self, const FfxCreateResourceDescription *desc, FfxUInt32,
                                    FfxResourceInternal *out) -> FfxErrorCode {
        return from(self).create(*desc, *out);
    };
    interface.fpDestroyResource = [](FfxInterface *self, FfxResourceInternal handle, FfxUInt32) -> FfxErrorCode {
        if (from(self).find(handle)) from(self).resources_[static_cast<size_t>(handle.internalIndex)].reset();
        return FFX_OK;
    };
    interface.fpRegisterResource = [](FfxInterface *self, const FfxApiResource *external, FfxUInt32,
                                      FfxResourceInternal *out) -> FfxErrorCode {
        *out = {};
        if (!external->resource) return FFX_OK;
        auto &backend = from(self);
        for (size_t i = 1u; i < backend.resources_.size(); ++i) {
            if (backend.resources_[i].get() == external->resource) {
                out->internalIndex = static_cast<int32_t>(i);
                return FFX_OK;
            }
        }
        const size_t slot = backend.free_slot();
        if (slot >= backend.resources_.size()) return backend.fail("too many FSR resources");
        backend.resources_[slot] = std::make_unique<Resource>(*static_cast<const Resource *>(external->resource));
        out->internalIndex = static_cast<int32_t>(slot);
        return FFX_OK;
    };
    interface.fpUnregisterResources = [](FfxInterface *self, FfxCommandList, FfxUInt32) -> FfxErrorCode {
        from(self).release_borrowed();
        return FFX_OK;
    };
    interface.fpGetResource = [](FfxInterface *self, FfxResourceInternal handle) { return from(self).exported(handle); };
    interface.fpGetResourceDescription = [](FfxInterface *self, FfxResourceInternal handle) {
        const Resource *resource = from(self).find(handle);
        return resource ? resource->description : FfxApiResourceDescription{};
    };
    interface.fpStageConstantBufferDataFunc = [](FfxInterface *self, void *data, FfxUInt32 size,
                                                 FfxConstantBuffer *out) -> FfxErrorCode {
        auto &backend = from(self);
        if (!data || !out || !size || size % sizeof(uint32_t) || size > kMaxConstantBytes - backend.constant_bytes_)
            return backend.fail("invalid FSR constant data");
        auto &stored = backend.constants_.emplace_back(size / sizeof(uint32_t));
        std::memcpy(stored.data(), data, size);
        backend.constant_bytes_ += size;
        *out = {static_cast<uint32_t>(stored.size()), stored.data()};
        return FFX_OK;
    };
    interface.fpCreatePipeline = [](FfxInterface *self, FfxShaderBlob *blob, const FfxPipelineDescription *desc,
                                    FfxUInt32, FfxPipelineState *out) -> FfxErrorCode {
        return from(self).create_pipeline(blob, *desc, *out);
    };
    interface.fpDestroyPipeline = [](FfxInterface *, FfxPipelineState *pipeline, FfxUInt32) -> FfxErrorCode {
        pipeline->pipeline = nullptr;
        return FFX_OK;
    };
    interface.fpScheduleGpuJob = [](FfxInterface *self, const FfxGpuJobDescription *job) -> FfxErrorCode {
        auto &backend = from(self);
        if (!job || backend.jobs_.size() == FFX_MAX_GPU_JOBS) return backend.fail("too many FSR jobs");
        backend.jobs_.push_back(*job);
        return FFX_OK;
    };
    interface.fpExecuteGpuJobs = [](FfxInterface *self, FfxCommandList command, FfxUInt32) -> FfxErrorCode {
        auto &backend = from(self);
        if (!command || command != backend.recorder_) return backend.fail("FSR jobs executed outside an encode");
        if (!backend.error_.empty()) return FFX_ERROR_BACKEND_API_ERROR;
        for (const auto &job : backend.jobs_) {
            if (!backend.run(job)) {
                std::string label;
                for (const wchar_t c : job.jobLabel) {
                    if (!c) break;
                    label += c < 0x80 ? static_cast<char>(c) : '?';
                }
                return backend.fail("FSR job failed: " + label);
            }
        }
        backend.jobs_.clear();
        return FFX_OK;
    };
    return interface;
}

/* HDR code values are scRGB. The SDK normalizes them by this luminance range (in nits, 1.0 is
 * 80 nits); an empty range would turn every luma into infinity and disable optical flow. */
constexpr float kMaxLuminance = 1000.0f;

class Upscaler {
public:
    static std::unique_ptr<Upscaler> create(GarnetDevice *device, GarnetNativeFXLibrary *library,
                                            const EffectDesc &desc, bool reversed, std::string &error) {
        auto effect = std::unique_ptr<Upscaler>(new Upscaler(device, library));
        const bool ok = effect->init(desc, reversed);
        if (ok) return effect;
        error = effect->backend_.error();
        if (error.empty()) error = "the FidelityFX SDK rejected the upscaler description";
        return nullptr;
    }
    ~Upscaler() {
        if (created_) ffxFsr3UpscalerContextDestroy(&sdk_);
    }

    bool encode(Recorder &recorder, const FrameTextures &textures, GarnetNativeTexture *color,
                GarnetNativeTexture *output, const FrameParams &frame, std::string &error) {
        GarnetNativeTexture *exposure = textures.exposure;
        if (needs_pre_exposure_pass(auto_exposure_, frame.pre_exposure)) {
            if (!scaled_exposure_) {
                GarnetDevice *device = device_;
                if (!device) {
                    error = "the device is gone";
                    return false;
                }
                scaled_exposure_ = new_texture(device, kR16Float, 1u, 1u, 1u, true, nullptr, 0u);
                if (!scaled_exposure_) {
                    error = "cannot allocate the MetalFX pre-exposure texture";
                    return false;
                }
            }
            const bool has_source = textures.exposure != nil;
            id<MTLComputePipelineState> pipeline = [library_ exposurePipelineWithSource:has_source error:error];
            if (!pipeline) return false;
            if (has_source) {
                recorder.bind_texture(textures.exposure, 0u);
                recorder.bind_texture(scaled_exposure_, 1u);
            } else {
                recorder.bind_texture(scaled_exposure_, 0u);
            }
            recorder.bind_bytes(&frame.pre_exposure, sizeof(frame.pre_exposure), 0u);
            const uint32_t one[3] = {1u, 1u, 1u};
            if (!recorder.dispatch_pipeline(pipeline, one, one,
                                            has_source ? "gm_fx_exposure_scale" : "gm_fx_exposure_const")) {
                error = "cannot dispatch MetalFX pre-exposure pass";
                return false;
            }
            exposure = scaled_exposure_;
        }
        FfxFsr3UpscalerDispatchDescription dispatch{};
        dispatch.commandList = &recorder;
        dispatch.color = backend_.wrap(color, false);
        dispatch.depth = backend_.wrap(textures.depth, false);
        dispatch.motionVectors = backend_.wrap(textures.motion, false);
        dispatch.output = backend_.wrap(output, true);
        dispatch.reactive = backend_.wrap(textures.reactive, false);
        dispatch.exposure = backend_.wrap(exposure, false);
        dispatch.dilatedDepth = depth_;
        dispatch.dilatedMotionVectors = motion_;
        dispatch.reconstructedPrevNearestDepth = reconstructed_;
        dispatch.renderSize = {frame.render.width, frame.render.height};
        dispatch.upscaleSize = {display_.width, display_.height};
        dispatch.jitterOffset = {frame.jitter[0], frame.jitter[1]};
        dispatch.motionVectorScale = {frame.motion_scale[0], frame.motion_scale[1]};
        dispatch.frameTimeDelta = frame.delta_ms;
        dispatch.cameraNear = frame.near_plane;
        dispatch.cameraFar = frame.far_plane;
        dispatch.cameraFovAngleVertical = frame.vertical_fov;
        dispatch.viewSpaceToMetersFactor = 1.0f;
        dispatch.preExposure = frame.pre_exposure;
        dispatch.enableSharpening = true;
        dispatch.sharpness = 0.25f;
        dispatch.reset = frame.reset;
        backend_.begin(recorder);
        return backend_.finish(ffxFsr3UpscalerContextDispatch(&sdk_, &dispatch), error);
    }

private:
    Upscaler(GarnetDevice *device, GarnetNativeFXLibrary *library)
        : device_(device), library_(library), backend_(device, library, 0u) {}

    bool init(const EffectDesc &config, bool reversed) {
        display_ = config.display();
        auto_exposure_ = config.auto_exposure;
        FfxFsr3UpscalerContextDescription desc{};
        desc.backendInterface = backend_.interface();
        desc.maxRenderSize = {config.input().width, config.input().height};
        desc.maxUpscaleSize = {display_.width, display_.height};
        desc.flags = FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
        if (reversed) desc.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
        if (color_format(config.color).hdr) desc.flags |= FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE;
        if (config.auto_exposure) desc.flags |= FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
        if (ffxFsr3UpscalerContextCreate(&sdk_, &desc) != FFX_OK) return false;
        created_ = true;
        FfxFsr3UpscalerSharedResourceDescriptions shared{};
        return ffxFsr3UpscalerGetSharedResourceDescriptions(&sdk_, &shared) == FFX_OK &&
               backend_.create_shared(shared.dilatedDepth, depth_) &&
               backend_.create_shared(shared.dilatedMotionVectors, motion_) &&
               backend_.create_shared(shared.reconstructedPrevNearestDepth, reconstructed_);
    }

    GarnetDevice *__weak device_;
    GarnetNativeFXLibrary *library_;
    Backend backend_;
    alignas(std::max_align_t) FfxFsr3UpscalerContext sdk_{};
    FfxApiResource depth_{}, motion_{}, reconstructed_{};
    GarnetNativeTexture *scaled_exposure_ = nil;
    Size display_;
    bool auto_exposure_ = false;
    bool created_ = false;
};

/* Shared part of all effects: the RGBA16F work image and the final format conversion. */
class EffectBase : public Effect {
public:
    bool encode(GarnetNativeCommandBuffer *command, const FrameTextures &textures, const FrameParams &params,
                id fence, id history_fence, bool wait_history, EncodeStats &stats, std::string &error) final {
        Recorder recorder(command, library_, fence, history_fence, wait_history, stats);
        GarnetNativeTexture *output = textures.output;
        const ColorFormat format = color_format(desc_.output);
        if (format.srgb || output.mipmapLevelCount > 1) {
            /* Shaders write one level, and image stores never encode sRGB, so sRGB outputs are
             * written through a UNORM view with the conversion done in the kernel. */
            output = [output newTextureViewWithPixelFormat:static_cast<MTLPixelFormat>(format.storage)
                                               textureType:MTLTextureType2D
                                                    levels:NSMakeRange(0, 1)
                                                    slices:NSMakeRange(0, 1)];
            if (!output) {
                error = "cannot create a writable view of the output texture";
                return false;
            }
        }
        /* Interpolation reads back what it wrote, but apps only owe the output ShaderWrite usage. */
        const bool direct = desc_.output == kRGBA16Float &&
                            (!reads_output_ || output.usage == MTLTextureUsageUnknown ||
                             (output.usage & MTLTextureUsageShaderRead));
        if (!direct && !allocate_work(output.device, error)) return false;
        GarnetNativeTexture *target = direct ? output : work_;
        if (!record(recorder, textures, target, params, error)) return false;
        if (!direct) {
            NativeFxConvertParams convert{};
            convert.encode_srgb = format.srgb ? 1u : 0u;
            if (!recorder.run(NativeFxKernel::Convert, &convert, sizeof(convert), {work_}, {output},
                              desc_.display(), error))
                return false;
        }
        recorder.finish(fence, history_fence);
        return true;
    }

protected:
    EffectBase(GarnetNativeFXLibrary *library, const EffectDesc &desc, bool reads_output)
        : library_(library), desc_(desc), reads_output_(reads_output) {}

    virtual bool record(Recorder &recorder, const FrameTextures &textures, GarnetNativeTexture *target,
                        const FrameParams &params, std::string &error) = 0;

    GarnetNativeFXLibrary *library_;
    EffectDesc desc_;

private:
    bool allocate_work(GarnetDevice *device, std::string &error) {
        if (!work_)
            work_ = new_texture(device, kRGBA16Float, desc_.display().width, desc_.display().height, 1u, true, nullptr,
                                0u);
        if (!work_) error = "cannot allocate the MetalFX output image";
        return work_ != nil;
    }

    bool reads_output_;
    GarnetNativeTexture *work_ = nil;
};

class ScalerEffect final : public EffectBase {
public:
    ScalerEffect(GarnetNativeFXLibrary *library, const EffectDesc &desc) : EffectBase(library, desc, false) {}
    bool init(GarnetDevice *device, bool reversed, std::string &error) {
        upscaler_ = Upscaler::create(device, library_, desc_, reversed, error);
        return upscaler_ != nullptr;
    }

protected:
    bool record(Recorder &recorder, const FrameTextures &textures, GarnetNativeTexture *target,
                const FrameParams &params, std::string &error) override {
        return upscaler_->encode(recorder, textures, textures.color, target, params, error);
    }

private:
    std::unique_ptr<Upscaler> upscaler_;
};

/* Denoises at input resolution, then upscales the denoised image. */
class DenoisedEffect final : public EffectBase {
public:
    DenoisedEffect(GarnetNativeFXLibrary *library, const EffectDesc &desc) : EffectBase(library, desc, false) {}
    bool init(GarnetDevice *device, bool reversed, std::string &error) {
        reversed_ = reversed;
        spatial_ = garnet_fx_denoised_parse_quality(std::getenv("GARNET_DENOISE_QUALITY")) ==
                   GARNET_FX_DENOISE_QUALITY_SPATIAL;
        const Size size = desc_.input();
        for (int i = 0; i < 2; ++i) {
            history_[i] = new_texture(device, kRGBA16Float, size.width, size.height, 1u, true, nullptr, 0u);
            geometry_[i] = new_texture(device, kRGBA32Float, size.width, size.height, 1u, true, nullptr, 0u);
        }
        if (spatial_) filtered_ = new_texture(device, kRGBA16Float, size.width, size.height, 1u, true, nullptr, 0u);
        if (!history_[0] || !history_[1] || !geometry_[0] || !geometry_[1] || (spatial_ && !filtered_)) {
            error = "cannot allocate the denoiser history";
            return false;
        }
        upscaler_ = Upscaler::create(device, library_, desc_, reversed, error);
        return upscaler_ != nullptr;
    }

protected:
    bool record(Recorder &recorder, const FrameTextures &t, GarnetNativeTexture *target,
                const FrameParams &params, std::string &error) override {
        const uint32_t read = parity_, write = parity_ ^ 1u;
        const uint32_t render[2] = {params.render.width, params.render.height};
        const uint32_t extent[2] = {desc_.input().width, desc_.input().height};
        const bool normal_unorm = normal_format_is_unorm(desc_.normal);
        /* Every slot needs a texture; the flags tell the shader which ones carry data. */
        GarnetNativeTexture *normal = t.normal ?: geometry_[read];
        GarnetNativeTexture *mask = t.denoise_mask ?: t.depth;
        GarnetNativeTexture *color = t.color;
        if (spatial_) {
            garnet_fx_spatial_denoise_ubo_t ubo;
            garnet_fx_spatial_denoise_params(&ubo, render, params.pre_exposure, params.view_to_clip, reversed_,
                                             t.diffuse != nil, t.specular != nil, t.normal != nil, normal_unorm,
                                             t.roughness != nil, t.hit_distance != nil, t.denoise_mask != nil,
                                             t.overlay != nil);
            if (!recorder.run(NativeFxKernel::SpatialDenoise, &ubo, sizeof(ubo),
                              {t.color, t.depth, t.diffuse ?: t.color, t.specular ?: t.color, normal,
                               t.roughness ?: t.depth, t.hit_distance ?: t.depth, mask, t.overlay ?: t.color},
                              {filtered_}, params.render, error))
                return false;
            color = filtered_;
        }
        garnet_fx_temporal_denoise_ubo_t ubo;
        garnet_fx_temporal_denoise_params(&ubo, render, previous_render_, extent, params.motion_scale[0],
                                          params.motion_scale[1], params.jitter[0], params.jitter[1],
                                          params.pre_exposure, params.view_to_clip, params.world_to_view,
                                          params.reset || !has_history_, reversed_, t.normal != nil, normal_unorm,
                                          t.denoise_mask != nil);
        if (!recorder.run(NativeFxKernel::TemporalDenoise, &ubo, sizeof(ubo),
                          {color, history_[read], t.depth, t.motion, geometry_[read], normal, mask},
                          {history_[write], geometry_[write]}, params.render, error) ||
            !upscaler_->encode(recorder, t, history_[write], target, params, error))
            return false;
        parity_ = write;
        has_history_ = true;
        previous_render_[0] = render[0];
        previous_render_[1] = render[1];
        return true;
    }

private:
    std::unique_ptr<Upscaler> upscaler_;
    GarnetNativeTexture *history_[2] = {};
    GarnetNativeTexture *geometry_[2] = {};
    GarnetNativeTexture *filtered_ = nil;
    uint32_t parity_ = 0u;
    uint32_t previous_render_[2] = {};
    bool reversed_ = false;
    bool spatial_ = false;
    bool has_history_ = false;
};

class InterpolatorEffect final : public EffectBase {
public:
    InterpolatorEffect(GarnetDevice *device, GarnetNativeFXLibrary *library, const EffectDesc &desc)
        : EffectBase(library, desc, true), backend_(device, library, kSearchWave) {}
    ~InterpolatorEffect() override {
        if (interpolation_created_) ffxFrameInterpolationContextDestroy(&interpolation_);
        if (flow_created_) ffxOpticalflowContextDestroy(&flow_);
    }
    bool init(GarnetDevice *device, bool reversed, std::string &error) {
        if (init_sdk(reversed)) return true;
        error = backend_.error();
        if (error.empty()) error = "the FidelityFX SDK rejected the frame interpolation description";
        return false;
    }

protected:
    bool record(Recorder &recorder, const FrameTextures &t, GarnetNativeTexture *target,
                const FrameParams &frame, std::string &error) override {
        const Size display = desc_.display();
        const auto transfer = color_is_linear(desc_.color) ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB
                                                           : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        FfxFrameInterpolationPrepareDescription prepare{};
        prepare.commandList = &recorder;
        prepare.renderSize = {frame.render.width, frame.render.height};
        prepare.jitterOffset = {frame.jitter[0], frame.jitter[1]};
        prepare.motionVectorScale = {frame.motion_scale[0], frame.motion_scale[1]};
        prepare.frameTimeDelta = frame.delta_ms;
        prepare.cameraNear = frame.near_plane;
        prepare.cameraFar = frame.far_plane;
        prepare.cameraFovAngleVertical = frame.vertical_fov;
        prepare.viewSpaceToMetersFactor = 1.0f;
        prepare.frameID = frame_id_;
        prepare.depth = backend_.wrap(t.depth, false);
        prepare.motionVectors = backend_.wrap(t.motion, false);
        prepare.dilatedDepth = depth_;
        prepare.dilatedMotionVectors = motion_;
        prepare.reconstructedPrevDepth = reconstructed_;

        FfxOpticalflowDispatchDescription flow{};
        flow.commandList = &recorder;
        flow.color = backend_.wrap(t.color, false);
        flow.previousColor = backend_.wrap(t.previous, false);
        flow.opticalFlowVector = vectors_;
        flow.opticalFlowSCD = scene_change_;
        flow.reset = frame.reset || !frame_id_;
        flow.backbufferTransferFunction = transfer;
        flow.minMaxLuminance = {0.0f, kMaxLuminance};

        FfxFrameInterpolationDispatchDescription dispatch{};
        dispatch.commandList = &recorder;
        dispatch.renderSize = prepare.renderSize;
        dispatch.displaySize = {display.width, display.height};
        dispatch.currentBackBuffer = flow.color;
        if (frame.ui_composited) {
            dispatch.currentBackBuffer = backend_.wrap(t.ui, false);
            dispatch.currentBackBuffer_HUDLess = flow.color;
        }
        dispatch.previousInterpolationSource = flow.previousColor;
        dispatch.output = backend_.wrap(target, true);
        dispatch.interpolationRect.width = display.width;
        dispatch.interpolationRect.height = display.height;
        dispatch.opticalFlowVector = vectors_;
        dispatch.opticalFlowSceneChangeDetection = scene_change_;
        dispatch.opticalFlowBufferSize = {vectors_.description.width, vectors_.description.height};
        dispatch.opticalFlowScale = {1.0f / display.width, 1.0f / display.height};
        dispatch.opticalFlowBlockSize = 8;
        dispatch.cameraNear = prepare.cameraNear;
        dispatch.cameraFar = prepare.cameraFar;
        dispatch.cameraFovAngleVertical = prepare.cameraFovAngleVertical;
        dispatch.viewSpaceToMetersFactor = prepare.viewSpaceToMetersFactor;
        dispatch.frameTimeDelta = frame.delta_ms;
        dispatch.reset = flow.reset;
        dispatch.backBufferTransferFunction = transfer;
        dispatch.minMaxLuminance[1] = kMaxLuminance;
        dispatch.frameID = prepare.frameID;
        dispatch.dilatedDepth = depth_;
        dispatch.dilatedMotionVectors = motion_;
        dispatch.reconstructedPrevDepth = reconstructed_;

        backend_.begin(recorder);
        FfxErrorCode result = ffxFrameInterpolationPrepare(&interpolation_, &prepare);
        if (result == FFX_OK) result = ffxOpticalflowContextDispatch(&flow_, &flow);
        if (result == FFX_OK) result = ffxFrameInterpolationDispatch(&interpolation_, &dispatch);
        if (!backend_.finish(result, error)) return false;
        if (t.ui && !frame.ui_composited &&
            !recorder.run(NativeFxKernel::FrameUi, nullptr, 0u, {t.ui}, {target}, display, error))
            return false;
        ++frame_id_;
        return true;
    }

private:
    bool init_sdk(bool reversed) {
        const Size display = desc_.display();
        FfxOpticalflowContextDescription flow{};
        flow.backendInterface = backend_.interface();
        flow.resolution = {display.width, display.height};
        if (ffxOpticalflowContextCreate(&flow_, &flow) != FFX_OK) return false;
        flow_created_ = true;

        FfxFrameInterpolationContextDescription desc{};
        desc.backendInterface = flow.backendInterface;
        desc.maxRenderSize = {desc_.input().width, desc_.input().height};
        desc.displaySize = flow.resolution;
        desc.backBufferFormat = desc.previousInterpolationSourceFormat = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
        if (reversed) desc.flags |= FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED;
        if (color_is_linear(desc_.color)) desc.flags |= FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT;
        if (ffxFrameInterpolationContextCreate(&interpolation_, &desc) != FFX_OK) return false;
        interpolation_created_ = true;

        FfxFrameInterpolationSharedResourceDescriptions images{};
        FfxOpticalflowSharedResourceDescriptions optical{};
        return ffxFrameInterpolationGetSharedResourceDescriptions(&interpolation_, &images) == FFX_OK &&
               ffxOpticalflowGetSharedResourceDescriptions(&flow_, &optical) == FFX_OK &&
               backend_.create_shared(images.dilatedDepth, depth_) &&
               backend_.create_shared(images.dilatedMotionVectors, motion_) &&
               backend_.create_shared(images.reconstructedPrevNearestDepth, reconstructed_) &&
               backend_.create_shared(optical.opticalFlowVector, vectors_) &&
               backend_.create_shared(optical.opticalFlowSCD, scene_change_);
    }

    Backend backend_;
    alignas(std::max_align_t) FfxFrameInterpolationContext interpolation_{};
    alignas(std::max_align_t) FfxOpticalflowContext flow_{};
    FfxApiResource depth_{}, motion_{}, reconstructed_{}, vectors_{}, scene_change_{};
    uint64_t frame_id_ = 0u;
    bool interpolation_created_ = false;
    bool flow_created_ = false;
};

} // namespace

bool effects_available(GarnetDevice *device, std::string &error) {
    if (!device) {
        error = "MetalFX device is nil";
        return false;
    }
    const std::string path = bundle_path();
    if (path.empty()) {
        error = "fsr3_gfx12.gmnirb1 was not found";
        return false;
    }
    /* Probe only the 128-byte header so capability queries do not read/hash 76 MB
     * into every process; full bundle load + SHA-256 runs lazily in create_effect(). */
    const auto status = Gmnirb1Bundle::probe_file_header(path, 0ull);
    if (status != gm::native::Gmnirb1Status::Ok) {
        error = std::string("fsr3_gfx12.gmnirb1 cannot be used: ") + gm::native::gmnirb1_status_name(status);
        return false;
    }
    return true;
}

size_t bundle_entry_count(GarnetDevice *device) {
    std::string error;
    GarnetNativeFXLibrary *library = [GarnetNativeFXLibrary libraryForDevice:device error:error];
    return library ? [library gmBundle].entries().size() : 0u;
}

std::unique_ptr<Effect> create_effect(GarnetDevice *device, const EffectDesc &desc, bool reversed_depth,
                                      std::string &error) {
    GarnetNativeFXLibrary *library = [GarnetNativeFXLibrary libraryForDevice:device error:error];
    if (!library) return nullptr;
    const auto init = [&](auto effect) -> std::unique_ptr<Effect> {
        if (!effect->init(device, reversed_depth, error)) return nullptr;
        return effect;
    };
    switch (desc.kind) {
    case EffectKind::TemporalScaler: return init(std::make_unique<ScalerEffect>(library, desc));
    case EffectKind::DenoisedScaler: return init(std::make_unique<DenoisedEffect>(library, desc));
    case EffectKind::FrameInterpolator: return init(std::make_unique<InterpolatorEffect>(device, library, desc));
    }
    return nullptr;
}

} // namespace gm::native::fx

#endif /* GARNET_NATIVE_FSR3 */
