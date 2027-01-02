/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#import "gm_native_objc_fx.h"
#import "gm_native_objc_fx_backend.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_sync.h"

#import <MetalFX/MetalFX.h>
#import <MetalFX/MTL4FXFrameInterpolator.h>
#import <MetalFX/MTL4FXTemporalDenoisedScaler.h>
#import <MetalFX/MTL4FXTemporalScaler.h>
#import <simd/simd.h>

#include <atomic>
#include <ctime>

namespace fx = gm::native::fx;

/* Conformance to the MetalFX protocols needs MTLTexture-typed properties; the objects behind
 * them are checked to be native textures before use. */
API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeFXEffect : NSObject <GarnetNativeFXDiagnostics>
@property (nonatomic, readonly, strong) GarnetDevice *device;
@property (nonatomic, strong, nullable) id<MTLTexture> colorTexture, depthTexture, motionTexture, outputTexture;
@property (nonatomic, strong, nullable) id<MTLFence> fence;
@property (nonatomic, readonly) MTLPixelFormat colorTextureFormat, depthTextureFormat, motionTextureFormat,
    outputTextureFormat;
@property (nonatomic, readonly) MTLTextureUsage colorTextureUsage, depthTextureUsage, motionTextureUsage,
    outputTextureUsage;
@property (nonatomic, readonly) NSUInteger inputWidth, inputHeight, outputWidth, outputHeight;
@property (nonatomic) float motionVectorScaleX, motionVectorScaleY, jitterOffsetX, jitterOffsetY;
@property (nonatomic, getter=isDepthReversed) BOOL depthReversed;
@end

/* Input content size, exposure and reactive mask, which both scalers have. */
API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeFXScaler : GarnetNativeFXEffect
@property (nonatomic) NSUInteger inputContentWidth, inputContentHeight;
@property (nonatomic, strong, nullable) id<MTLTexture> reactiveMaskTexture, exposureTexture;
@property (nonatomic) float preExposure;
@property (nonatomic, readonly) float inputContentMinScale, inputContentMaxScale;
@property (nonatomic, readonly) MTLPixelFormat reactiveMaskTextureFormat;
@property (nonatomic, readonly) MTLTextureUsage reactiveTextureUsage;
@end

@implementation GarnetNativeFXEffect {
@protected
    fx::EffectDesc _desc;
@private
    std::unique_ptr<fx::Effect> _effect;
    BOOL _effectReversed;
    /* Set when the GPU rejected a frame: the history images no longer match the SDK state. */
    std::shared_ptr<std::atomic<bool>> _failed;
    GarnetNativeFence *_history;
    __weak GarnetNativeCommandQueue *_lastQueue;
    BOOL _encoded;
    fx::EncodeStats _stats;
}

- (nullable instancetype)initWithDevice:(GarnetDevice *)device desc:(const fx::EffectDesc &)desc {
    std::string error;
    const char *invalid = fx::validate_effect(desc, 16384u);
    if (invalid) error = invalid;
    if (invalid || !(self = [super init])) {
        NSLog(@"Garnet MetalFX: %s", error.c_str());
        return nil;
    }
    _device = device;
    _desc = desc;
    _depthReversed = fx::kDefaultDepthReversed ? YES : NO;
    _effectReversed = _depthReversed;
    _failed = std::make_shared<std::atomic<bool>>(false);
    _history = [[GarnetNativeFence alloc] initWithDevice:device];
    _effect = fx::create_effect(device, desc, _depthReversed, error);
    if (!_effect || !_history) {
        NSLog(@"Garnet MetalFX: cannot create the effect: %s", error.c_str());
        return nil;
    }
    float mvScale[2];
    fx::default_motion_scale(desc, mvScale);
    _motionVectorScaleX = mvScale[0];
    _motionVectorScaleY = mvScale[1];
    return self;
}

- (NSUInteger)inputWidth { return _desc.input_width; }
- (NSUInteger)inputHeight { return _desc.input_height; }
- (NSUInteger)outputWidth { return _desc.output_width; }
- (NSUInteger)outputHeight { return _desc.output_height; }
- (MTLPixelFormat)colorTextureFormat { return static_cast<MTLPixelFormat>(_desc.color); }
- (MTLPixelFormat)depthTextureFormat { return static_cast<MTLPixelFormat>(_desc.depth); }
- (MTLPixelFormat)motionTextureFormat { return static_cast<MTLPixelFormat>(_desc.motion); }
- (MTLPixelFormat)outputTextureFormat { return static_cast<MTLPixelFormat>(_desc.output); }
- (MTLTextureUsage)colorTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)depthTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)motionTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)outputTextureUsage { return MTLTextureUsageShaderWrite; }

- (NSUInteger)gmLoadedBundleEntries { return fx::bundle_entry_count(_device); }
- (NSString *)gmPlannedEntryName { return @(_stats.last_entry.c_str()); }
- (uint32_t)gmDispatchedPassCount { return _stats.passes; }

/* Checks one texture against the descriptor. Optional textures may be nil. */
- (BOOL)gmTake:(id)texture
        format:(uint64_t)format
         width:(uint64_t)width
        height:(uint64_t)height
      required:(BOOL)required
        output:(BOOL)output
          name:(const char *)name
          into:(GarnetNativeTexture *__strong &)out
         error:(std::string &)error {
    out = nil;
    if (!texture && !required) return YES;
    const char *problem = nullptr;
    if (![texture isKindOfClass:GarnetNativeTexture.class]) {
        problem = texture ? " is not a native texture" : " is missing";
    } else {
        GarnetNativeTexture *native = texture;
        const MTLTextureUsage usage = output ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
        if (native.device != _device) problem = " belongs to another device";
        else if (format == fx::kInvalid) problem = " was not enabled in the descriptor";
        else if (native.pixelFormat != format || native.width != width || native.height != height)
            problem = " does not match the descriptor's format or size";
        else if (native.textureType != MTLTextureType2D || native.sampleCount != 1 || native.framebufferOnly)
            problem = " must be a plain 2D texture";
        else if (native.usage != MTLTextureUsageUnknown && !(native.usage & usage))
            problem = output ? " needs ShaderWrite usage" : " needs ShaderRead usage";
        out = native;
    }
    if (!problem) return YES;
    error = std::string(name) + problem;
    return NO;
}

/* Depth, motion and output, which every effect needs. */
- (BOOL)gmTakeCommon:(fx::FrameTextures &)textures error:(std::string &)error {
    return [self gmTake:_depthTexture format:_desc.depth width:_desc.input_width height:_desc.input_height
               required:YES output:NO name:"depthTexture" into:textures.depth error:error] &&
           [self gmTake:_motionTexture format:_desc.motion width:_desc.input_width height:_desc.input_height
               required:YES output:NO name:"motionTexture" into:textures.motion error:error] &&
           [self gmTake:_outputTexture format:_desc.output width:_desc.output_width height:_desc.output_height
               required:YES output:YES name:"outputTexture" into:textures.output error:error];
}

/* Subclasses fill the frame from their properties. */
- (BOOL)gmPrepare:(fx::FrameTextures &)textures params:(fx::FrameParams &)params error:(std::string &)error {
    (void)textures;
    (void)params;
    error = "abstract effect";
    return NO;
}

- (const char *)gmInputError { return "Invalid FSR inputs"; }

- (GarnetNativeCommandBuffer *)gmCommand:(id)commandBuffer {
    const BOOL metal4 = [commandBuffer isKindOfClass:GarnetNativeMTL4CommandBuffer.class];
    if ((!metal4 && ![commandBuffer isKindOfClass:GarnetNativeCommandBuffer.class]) ||
        [commandBuffer device] != (id)_device)
        [NSException raise:NSInvalidArgumentException
                    format:@"FSR requires a Garnet command buffer from the same device"];
    if (!metal4) return commandBuffer;
    GarnetNativeCommandBuffer *recording = [static_cast<GarnetNativeMTL4CommandBuffer *>(commandBuffer) gmRecordingBuffer];
    if (!recording)
        [NSException raise:NSInternalInconsistencyException format:@"Cannot initialize Metal 4 recording for FSR"];
    return recording;
}

- (void)gmEncode:(id)commandBuffer {
    const BOOL metal4 = [commandBuffer isKindOfClass:GarnetNativeMTL4CommandBuffer.class];
    GarnetNativeCommandBuffer *command = [self gmCommand:commandBuffer];
    @synchronized (self) {
        std::string error;
        fx::FrameTextures textures;
        fx::FrameParams params;
        params.jitter[0] = _jitterOffsetX;
        params.jitter[1] = _jitterOffsetY;
        params.motion_scale[0] = _motionVectorScaleX;
        params.motion_scale[1] = _motionVectorScaleY;
        BOOL ready = [self gmPrepare:textures params:params error:error];
        if (ready) {
            GarnetNativeTexture *output = textures.output.parentTexture ?: textures.output;
            for (GarnetNativeTexture *input : {textures.color, textures.depth, textures.motion, textures.previous,
                     textures.ui, textures.reactive, textures.exposure, textures.diffuse, textures.specular,
                     textures.normal, textures.roughness, textures.hit_distance, textures.denoise_mask,
                     textures.overlay})
                if (input && (input.parentTexture ?: input) == output) {
                    error = "outputTexture is also an input";
                    ready = NO;
                }
        }
        if (ready) {
            if (const char *invalid = fx::validate_frame(_desc, params)) {
                error = invalid;
                ready = NO;
            }
        }
        if (ready && _fence && (![(id)_fence isKindOfClass:GarnetNativeFence.class] || (id)_fence.device != (id)_device)) {
            error = "fence belongs to another device";
            ready = NO;
        }
        if (!ready) {
            [self gmFail:command message:std::string([self gmInputError]) + ": " + error];
            return;
        }

        /* Depth direction is baked into the kernels, so changing it restarts the history. */
        if (!_effect || _effectReversed != _depthReversed || _failed->load(std::memory_order_acquire)) {
            _effect.reset();
            _effect = fx::create_effect(_device, _desc, _depthReversed, error);
            _effectReversed = _depthReversed;
            _failed = std::make_shared<std::atomic<bool>>(false);
            if (!_effect) {
                [self gmFail:command message:"cannot create the FSR effect: " + error];
                return;
            }
        }
        /* One Metal 3 queue runs its command buffers in order; only a queue change needs the fence.
         * Metal 4 command buffers attach to a queue at commit time rather than encode time, so
         * reusing an effect across queues cannot rely on command.commandQueue and always waits. */
        GarnetNativeCommandQueue *queue = command.commandQueue;
        const bool wait_history = _encoded && (metal4 || queue == nil || _lastQueue != queue);
        if (!_effect->encode(command, textures, params, _fence, _history, wait_history, _stats, error)) {
            _effect.reset();
            [self gmFail:command message:"FSR encoding failed: " + error];
            return;
        }
        _lastQueue = queue;
        _encoded = YES;
        auto failed = _failed;
        [command addCompletedHandler:^(id finished) {
            if ([(id<MTLCommandBuffer>)finished error]) failed->store(true, std::memory_order_release);
        }];
    }
}

- (void)gmFail:(GarnetNativeCommandBuffer *)command message:(const std::string &)message {
    [command gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @(message.c_str()))];
}

@end

@implementation GarnetNativeFXScaler {
    uint64_t _lastEncode;
}

- (nullable instancetype)initWithDevice:(GarnetDevice *)device desc:(const fx::EffectDesc &)desc {
    if (!(self = [super initWithDevice:device desc:desc])) return nil;
    fx::apply_default_content_scales(_desc);
    _inputContentWidth = desc.input_width;
    _inputContentHeight = desc.input_height;
    _preExposure = fx::kDefaultPreExposure;
    return self;
}

- (float)inputContentMinScale { return _desc.min_scale; }
- (float)inputContentMaxScale { return _desc.max_scale; }
- (MTLPixelFormat)reactiveMaskTextureFormat { return static_cast<MTLPixelFormat>(_desc.reactive); }
- (MTLTextureUsage)reactiveTextureUsage { return MTLTextureUsageShaderRead; }

- (BOOL)gmPrepareScaler:(fx::FrameTextures &)textures
                 params:(fx::FrameParams &)params
                  reset:(BOOL)reset
                  error:(std::string &)error {
    /* Auto exposure replaces the app's exposure texture. */
    id<MTLTexture> exposure = _desc.auto_exposure ? nil : _exposureTexture;
    if (![self gmTakeCommon:textures error:error] ||
        ![self gmTake:self.colorTexture format:_desc.color width:_desc.input_width height:_desc.input_height
             required:YES output:NO name:"colorTexture" into:textures.color error:error] ||
        ![self gmTake:_reactiveMaskTexture format:_desc.reactive width:_desc.input_width height:_desc.input_height
             required:NO output:NO name:"reactiveMaskTexture" into:textures.reactive error:error] ||
        ![self gmTake:exposure format:fx::kR16Float width:1 height:1
             required:NO output:NO name:"exposureTexture" into:textures.exposure error:error])
        return NO;
    if (_inputContentWidth > _desc.input_width || _inputContentHeight > _desc.input_height) {
        error = "input content size is larger than the input textures";
        return NO;
    }
    params.render = {uint32_t(_inputContentWidth), uint32_t(_inputContentHeight)};
    params.pre_exposure = _preExposure;
    params.reset = reset;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    params.delta_ms = fx::measured_delta_ms(_lastEncode, now, reset);
    _lastEncode = now;
    return YES;
}

@end

/* ---- Temporal scaler ---- */

API_AVAILABLE(macos(26.0))
@interface GarnetNativeFXTemporalScalerCore : GarnetNativeFXScaler
@property (nonatomic) BOOL reset;
@end

@implementation GarnetNativeFXTemporalScalerCore

- (nullable instancetype)initWithDevice:(GarnetDevice *)device descriptor:(MTLFXTemporalScalerDescriptor *)source {
    fx::EffectDesc desc;
    desc.kind = fx::EffectKind::TemporalScaler;
    desc.input_width = source.inputWidth;
    desc.input_height = source.inputHeight;
    desc.output_width = source.outputWidth;
    desc.output_height = source.outputHeight;
    desc.color = source.colorTextureFormat;
    desc.output = source.outputTextureFormat;
    desc.depth = source.depthTextureFormat;
    desc.motion = source.motionTextureFormat;
    if (source.isReactiveMaskTextureEnabled) desc.reactive = source.reactiveMaskTextureFormat;
    desc.auto_exposure = source.isAutoExposureEnabled;
    desc.dynamic_input = source.isInputContentPropertiesEnabled;
    if (desc.dynamic_input) {
        desc.min_scale = source.inputContentMinScale;
        desc.max_scale = source.inputContentMaxScale;
    } else {
        fx::apply_default_content_scales(desc);
    }
    if (!(self = [super initWithDevice:device desc:desc])) return nil;
    _reset = fx::kDefaultTemporalReset ? YES : NO;
    return self;
}

- (const char *)gmInputError { return "Invalid FSR temporal scaler inputs"; }

- (BOOL)gmPrepare:(fx::FrameTextures &)textures params:(fx::FrameParams &)params error:(std::string &)error {
    return [self gmPrepareScaler:textures params:params reset:_reset error:error];
}

@end

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeFXTemporalScaler : GarnetNativeFXTemporalScalerCore <MTLFXTemporalScaler>
@end
@implementation GarnetNativeFXTemporalScaler
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commandBuffer { [self gmEncode:commandBuffer]; }
@end

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4FXTemporalScaler : GarnetNativeFXTemporalScalerCore <MTL4FXTemporalScaler>
@end
@implementation GarnetNativeMTL4FXTemporalScaler
- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer { [self gmEncode:commandBuffer]; }
@end

/* ---- Frame interpolator ---- */

API_AVAILABLE(macos(26.0))
@interface GarnetNativeFXFrameInterpolatorCore : GarnetNativeFXEffect
@property (nonatomic, strong, nullable) id<MTLTexture> prevColorTexture;
@property (nonatomic, strong, nullable, setter=setUITexture:) id<MTLTexture> uiTexture;
@property (nonatomic, getter=isUITextureComposited, setter=setIsUITextureComposited:) BOOL uiTextureComposited;
@property (nonatomic) float deltaTime, nearPlane, farPlane, fieldOfView, aspectRatio;
@property (nonatomic) simd_float4x4 viewToClipMatrix, worldToViewMatrix;
@property (nonatomic) BOOL shouldResetHistory;
@property (nonatomic, readonly) MTLPixelFormat uiTextureFormat;
@property (nonatomic, readonly) MTLTextureUsage uiTextureUsage;
@end

@implementation GarnetNativeFXFrameInterpolatorCore {
    GarnetNativeFXScaler *_pairedScaler;
}

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                             descriptor:(MTLFXFrameInterpolatorDescriptor *)source {
    fx::EffectDesc desc;
    desc.kind = fx::EffectKind::FrameInterpolator;
    desc.input_width = source.inputWidth;
    desc.input_height = source.inputHeight;
    desc.output_width = source.outputWidth;
    desc.output_height = source.outputHeight;
    desc.color = source.colorTextureFormat;
    desc.output = source.outputTextureFormat;
    desc.depth = source.depthTextureFormat;
    desc.motion = source.motionTextureFormat;
    desc.ui = source.uiTextureFormat;
    GarnetNativeFXScaler *paired = nil;
    if (id scaler = source.scaler) {
        paired = [scaler isKindOfClass:GarnetNativeFXScaler.class] ? scaler : nil;
        if (!paired || paired.device != device || paired.outputWidth != desc.output_width ||
            paired.outputHeight != desc.output_height || paired.outputTextureFormat != source.colorTextureFormat) {
            NSLog(@"Garnet MetalFX: the frame interpolator's scaler does not match its descriptor");
            return nil;
        }
    }
    if (!(self = [super initWithDevice:device desc:desc])) return nil;
    _pairedScaler = paired;
    _deltaTime = 1.0f / 60.0f;
    _nearPlane = 0.1f;
    _farPlane = 1000.0f;
    _fieldOfView = 60.0f;
    _aspectRatio = float(desc.input_width) / float(desc.input_height);
    _viewToClipMatrix = _worldToViewMatrix = matrix_identity_float4x4;
    return self;
}

- (MTLPixelFormat)uiTextureFormat { return static_cast<MTLPixelFormat>(_desc.ui); }
- (MTLTextureUsage)uiTextureUsage { return MTLTextureUsageShaderRead; }
- (const char *)gmInputError { return "Invalid FSR frame interpolator inputs"; }

- (BOOL)gmPrepare:(fx::FrameTextures &)textures params:(fx::FrameParams &)params error:(std::string &)error {
    id<MTLTexture> color = self.colorTexture ?: _pairedScaler.outputTexture;
    id<MTLTexture> previous = _prevColorTexture ?: (_shouldResetHistory ? color : nil);
    if (![self gmTakeCommon:textures error:error] ||
        ![self gmTake:color format:_desc.color width:_desc.output_width height:_desc.output_height
             required:YES output:NO name:"colorTexture" into:textures.color error:error] ||
        ![self gmTake:previous format:_desc.color width:_desc.output_width height:_desc.output_height
             required:YES output:NO name:"prevColorTexture" into:textures.previous error:error] ||
        ![self gmTake:_uiTexture format:_desc.ui width:_desc.output_width height:_desc.output_height
             required:_uiTextureComposited output:NO name:"uiTexture" into:textures.ui error:error])
        return NO;
    params.render = _desc.input();
    params.delta_ms = _deltaTime * 1000.0f;
    params.near_plane = _nearPlane;
    params.far_plane = _farPlane;
    params.vertical_fov = _fieldOfView * (3.14159265358979323846f / 180.0f);
    params.reset = _shouldResetHistory;
    params.ui_composited = _uiTextureComposited;
    return YES;
}

@end

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeFXFrameInterpolator : GarnetNativeFXFrameInterpolatorCore <MTLFXFrameInterpolator>
@end
@implementation GarnetNativeFXFrameInterpolator
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commandBuffer { [self gmEncode:commandBuffer]; }
@end

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4FXFrameInterpolator : GarnetNativeFXFrameInterpolatorCore <MTL4FXFrameInterpolator>
@end
@implementation GarnetNativeMTL4FXFrameInterpolator
- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer { [self gmEncode:commandBuffer]; }
@end

/* ---- Temporal denoised scaler ---- */

API_AVAILABLE(macos(26.0))
@interface GarnetNativeFXDenoisedScalerCore : GarnetNativeFXScaler
@property (nonatomic, strong, nullable) id<MTLTexture> diffuseAlbedoTexture, specularAlbedoTexture, normalTexture,
    roughnessTexture, specularHitDistanceTexture, denoiseStrengthMaskTexture, transparencyOverlayTexture;
@property (nonatomic) BOOL shouldResetHistory;
@property (nonatomic) simd_float4x4 viewToClipMatrix, worldToViewMatrix;
@property (nonatomic, readonly) MTLPixelFormat diffuseAlbedoTextureFormat, specularAlbedoTextureFormat,
    normalTextureFormat, roughnessTextureFormat, specularHitDistanceTextureFormat, denoiseStrengthMaskTextureFormat,
    transparencyOverlayTextureFormat;
@property (nonatomic, readonly) MTLTextureUsage diffuseAlbedoTextureUsage, specularAlbedoTextureUsage,
    normalTextureUsage, roughnessTextureUsage, specularHitDistanceTextureUsage, denoiseStrengthMaskTextureUsage,
    transparencyOverlayTextureUsage, reactiveMaskTextureUsage;
@end

@implementation GarnetNativeFXDenoisedScalerCore

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                             descriptor:(MTLFXTemporalDenoisedScalerDescriptor *)source {
    fx::EffectDesc desc;
    desc.kind = fx::EffectKind::DenoisedScaler;
    desc.input_width = source.inputWidth;
    desc.input_height = source.inputHeight;
    desc.output_width = source.outputWidth;
    desc.output_height = source.outputHeight;
    desc.color = source.colorTextureFormat;
    desc.output = source.outputTextureFormat;
    desc.depth = source.depthTextureFormat;
    desc.motion = source.motionTextureFormat;
    desc.diffuse = source.diffuseAlbedoTextureFormat;
    desc.specular = source.specularAlbedoTextureFormat;
    desc.normal = source.normalTextureFormat;
    desc.roughness = source.roughnessTextureFormat;
    if (source.isReactiveMaskTextureEnabled) desc.reactive = source.reactiveMaskTextureFormat;
    if (source.isSpecularHitDistanceTextureEnabled) desc.hit_distance = source.specularHitDistanceTextureFormat;
    if (source.isDenoiseStrengthMaskTextureEnabled) desc.denoise_mask = source.denoiseStrengthMaskTextureFormat;
    if (source.isTransparencyOverlayTextureEnabled) desc.overlay = source.transparencyOverlayTextureFormat;
    desc.auto_exposure = source.isAutoExposureEnabled;
    /* Not every SDK declares the content properties on this descriptor. */
    if ([source respondsToSelector:@selector(isInputContentPropertiesEnabled)])
        desc.dynamic_input = [[source valueForKey:@"inputContentPropertiesEnabled"] boolValue];
    if (desc.dynamic_input) {
        if ([source respondsToSelector:@selector(inputContentMinScale)])
            desc.min_scale = [[source valueForKey:@"inputContentMinScale"] floatValue];
        if ([source respondsToSelector:@selector(inputContentMaxScale)])
            desc.max_scale = [[source valueForKey:@"inputContentMaxScale"] floatValue];
    } else {
        fx::apply_default_content_scales(desc);
    }
    if (!(self = [super initWithDevice:device desc:desc])) return nil;
    _viewToClipMatrix = _worldToViewMatrix = matrix_identity_float4x4;
    return self;
}

- (MTLPixelFormat)diffuseAlbedoTextureFormat { return static_cast<MTLPixelFormat>(_desc.diffuse); }
- (MTLPixelFormat)specularAlbedoTextureFormat { return static_cast<MTLPixelFormat>(_desc.specular); }
- (MTLPixelFormat)normalTextureFormat { return static_cast<MTLPixelFormat>(_desc.normal); }
- (MTLPixelFormat)roughnessTextureFormat { return static_cast<MTLPixelFormat>(_desc.roughness); }
- (MTLPixelFormat)specularHitDistanceTextureFormat { return static_cast<MTLPixelFormat>(_desc.hit_distance); }
- (MTLPixelFormat)denoiseStrengthMaskTextureFormat { return static_cast<MTLPixelFormat>(_desc.denoise_mask); }
- (MTLPixelFormat)transparencyOverlayTextureFormat { return static_cast<MTLPixelFormat>(_desc.overlay); }
- (MTLTextureUsage)diffuseAlbedoTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)specularAlbedoTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)normalTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)roughnessTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)specularHitDistanceTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)denoiseStrengthMaskTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)transparencyOverlayTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)reactiveMaskTextureUsage { return MTLTextureUsageShaderRead; }

- (const char *)gmInputError { return "Invalid FSR temporal denoised scaler inputs"; }

- (BOOL)gmPrepare:(fx::FrameTextures &)t params:(fx::FrameParams &)params error:(std::string &)error {
    const auto take = [&](id texture, uint64_t format, const char *name, GarnetNativeTexture *__strong &out) {
        return [self gmTake:texture format:format width:_desc.input_width height:_desc.input_height
                   required:NO output:NO name:name into:out error:error];
    };
    if (![self gmPrepareScaler:t params:params reset:_shouldResetHistory error:error] ||
        !take(_diffuseAlbedoTexture, _desc.diffuse, "diffuseAlbedoTexture", t.diffuse) ||
        !take(_specularAlbedoTexture, _desc.specular, "specularAlbedoTexture", t.specular) ||
        !take(_normalTexture, _desc.normal, "normalTexture", t.normal) ||
        !take(_roughnessTexture, _desc.roughness, "roughnessTexture", t.roughness) ||
        !take(_specularHitDistanceTexture, _desc.hit_distance, "specularHitDistanceTexture", t.hit_distance) ||
        !take(_denoiseStrengthMaskTexture, _desc.denoise_mask, "denoiseStrengthMaskTexture", t.denoise_mask) ||
        !take(_transparencyOverlayTexture, _desc.overlay, "transparencyOverlayTexture", t.overlay))
        return NO;
    static_assert(sizeof(params.view_to_clip) == sizeof(_viewToClipMatrix), "4x4 float matrix");
    std::memcpy(params.view_to_clip, &_viewToClipMatrix, sizeof(params.view_to_clip));
    std::memcpy(params.world_to_view, &_worldToViewMatrix, sizeof(params.world_to_view));
    return YES;
}

@end

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeFXDenoisedScaler : GarnetNativeFXDenoisedScalerCore <MTLFXTemporalDenoisedScaler>
@end
@implementation GarnetNativeFXDenoisedScaler
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)commandBuffer { [self gmEncode:commandBuffer]; }
@end

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4FXDenoisedScaler : GarnetNativeFXDenoisedScalerCore <MTL4FXTemporalDenoisedScaler>
@end
@implementation GarnetNativeMTL4FXDenoisedScaler
- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commandBuffer { [self gmEncode:commandBuffer]; }
@end

/* ---- Device entry points ---- */

@implementation GarnetDevice (GarnetNativeFX)

- (BOOL)gmFXAvailable {
    if (!self.isReady) return NO;
    static std::atomic<int> sCached{-1};
    const int cached = sCached.load(std::memory_order_acquire);
    if (cached >= 0) return cached != 0 ? YES : NO;
    std::string error;
    const bool ok = fx::effects_available(self, error);
    sCached.store(ok ? 1 : 0, std::memory_order_release);
    if (!ok) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{ NSLog(@"Garnet MetalFX is unavailable: %s", error.c_str()); });
    }
    return ok ? YES : NO;
}

- (BOOL)supportsMetalFXTemporalScaler { return [self gmFXAvailable]; }
- (BOOL)supportsMetalFXFrameInterpolator { return [self gmFXAvailable]; }
- (BOOL)supportsMetalFXTemporalDenoisedScaler { return [self gmFXAvailable]; }

- (nullable id)newTemporalScalerWithDescriptor:(id)descriptor {
    if (@available(macOS 26.0, *))
        return [self gmFXAvailable] ? [[GarnetNativeFXTemporalScaler alloc] initWithDevice:self descriptor:descriptor] : nil;
    return nil;
}
- (nullable id)newFrameInterpolatorWithDescriptor:(id)descriptor {
    if (@available(macOS 26.0, *))
        return [self gmFXAvailable] ? [[GarnetNativeFXFrameInterpolator alloc] initWithDevice:self descriptor:descriptor] : nil;
    return nil;
}
- (nullable id)newTemporalDenoisedScalerWithDescriptor:(id)descriptor {
    if (@available(macOS 26.0, *))
        return [self gmFXAvailable] ? [[GarnetNativeFXDenoisedScaler alloc] initWithDevice:self descriptor:descriptor] : nil;
    return nil;
}
- (nullable id)gmNewMetal4TemporalScalerWithDescriptor:(id)descriptor {
    if (@available(macOS 26.0, *))
        return [self gmFXAvailable] ? [[GarnetNativeMTL4FXTemporalScaler alloc] initWithDevice:self descriptor:descriptor] : nil;
    return nil;
}
- (nullable id)gmNewMetal4FrameInterpolatorWithDescriptor:(id)descriptor {
    if (@available(macOS 26.0, *))
        return [self gmFXAvailable] ? [[GarnetNativeMTL4FXFrameInterpolator alloc] initWithDevice:self descriptor:descriptor] : nil;
    return nil;
}
- (nullable id)gmNewMetal4TemporalDenoisedScalerWithDescriptor:(id)descriptor {
    if (@available(macOS 26.0, *))
        return [self gmFXAvailable] ? [[GarnetNativeMTL4FXDenoisedScaler alloc] initWithDevice:self descriptor:descriptor] : nil;
    return nil;
}

@end
