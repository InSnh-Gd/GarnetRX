#include <math.h>
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Compiler.h>
#import <MetalFX/MetalFX.h>
#import <MetalFX/MTL4FXTemporalScaler.h>
#import <MetalFX/MTL4FXTemporalDenoisedScaler.h>
#import <MetalFX/MTL4FXFrameInterpolator.h>
#import <QuartzCore/QuartzCore.h>
#include <assert.h>
#include <string.h>
#include "../../garnet-fx/garnet_fx_pacing.h"

static id<MTLTexture> fx_texture(id<MTLDevice> device, MTLPixelFormat format, NSUInteger extent, MTLTextureUsage usage) {
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:extent height:extent mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = usage;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    assert(texture);
    return texture;
}

static void fx_clear(id<MTLCommandBuffer> command, id<MTLTexture> texture, double red, double green, double blue) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(red, green, blue, 1);
    id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
    assert(render);
    [render endEncoding];
}

static void fx_finish(id<MTLCommandBuffer> command) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [command addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        if (finished.error) fprintf(stderr, "%s\n", finished.error.localizedDescription.UTF8String);
        dispatch_semaphore_signal(done);
    }];
    [command commit];
    assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    assert(command.status == MTLCommandBufferStatusCompleted);
}

static float fx_half(uint16_t h) {
    const int exponent = (h >> 10) & 31;
    const float value = exponent ? ldexpf((float)((h & 1023) + 1024), exponent - 25) : ldexpf((float)(h & 1023), -24);
    return exponent == 31 ? NAN : ((h & 0x8000) ? -value : value);
}

/* The inputs are one flat, static color, so every effect has to return that color away from the edges. */
static void fx_expect_flat(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> texture, const char *name,
                           float red, float green, float blue) {
    const NSUInteger width = texture.width, height = texture.height, row = width * 8;
    id<MTLBuffer> pixels = [device newBufferWithLength:row * height options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(width, height, 1) toBuffer:pixels destinationOffset:0
   destinationBytesPerRow:row destinationBytesPerImage:row * height];
    [blit endEncoding];
    fx_finish(command);
    const float want[3] = {red, green, blue};
    const uint16_t *data = pixels.contents;
    float worst = 0;
    for (NSUInteger y = 16; y + 16 < height; ++y)
        for (NSUInteger x = 16; x + 16 < width; ++x)
            for (int c = 0; c < 3; ++c) {
                const float error = fabsf(fx_half(data[(y * width + x) * 4 + c]) - want[c]);
                if (!(error <= worst)) worst = isnan(error) ? INFINITY : error;
            }
    const uint16_t *mid = data + (height / 2 * width + width / 2) * 4;
    printf("MTL4FX_OUTPUT %s center=%.3f,%.3f,%.3f worst_error=%.4f\n", name, fx_half(mid[0]), fx_half(mid[1]),
           fx_half(mid[2]), worst);
    fflush(stdout);
    assert(worst < 0.03f);
}

static void fx_pump_appkit(CFTimeInterval seconds) {
    NSDate *until = (seconds > 0.0) ? [NSDate dateWithTimeIntervalSinceNow:seconds] : [NSDate distantPast];
    for (;;) {
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:until
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        if (!ev) break;
        [NSApp sendEvent:ev];
        until = [NSDate distantPast];
    }
    [NSApp updateWindows];
}

static void verify_presentation(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    enum { input = 128, output = 256 };
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, output, output)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    window.title = @"MetalFX Presentation Test";
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatRGBA16Float;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(output, output);
    layer.maximumDrawableCount = 3;
    window.contentView.layer = layer;
    window.contentView.wantsLayer = YES;
    [window center];
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    fx_pump_appkit(0.1);
    const NSInteger refresh = window.screen.maximumFramesPerSecond;
    assert(refresh > 0);
    const uint64_t period = NSEC_PER_SEC / (uint64_t)refresh;

    MTLFXFrameInterpolatorDescriptor *descriptor = [MTLFXFrameInterpolatorDescriptor new];
    descriptor.inputWidth = descriptor.inputHeight = input;
    descriptor.outputWidth = descriptor.outputHeight = output;
    descriptor.colorTextureFormat = descriptor.outputTextureFormat = MTLPixelFormatRGBA16Float;
    descriptor.depthTextureFormat = MTLPixelFormatR32Float;
    descriptor.motionTextureFormat = MTLPixelFormatRG16Float;
    id<MTLFXFrameInterpolator> interpolator = [descriptor newFrameInterpolatorWithDevice:device];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    assert(interpolator && queue);
    /* Warm up the newly opened NSWindow/CAMetalLayer until WindowServer reports a live presentedTime (> 0);
     * CoreAnimation returns presentedTime == 0.0 for the first 1-2 frames while attaching a fresh layer. */
    for (int warm = 0; warm < 8; ++warm) {
        __block CFTimeInterval warmTime = 0;
        dispatch_semaphore_t warmSem = dispatch_semaphore_create(0);
        @autoreleasepool {
            id<CAMetalDrawable> wd = [layer nextDrawable];
            assert(wd);
            id<MTLCommandBuffer> wcmd = [queue commandBuffer];
            assert(wcmd);
            fx_clear(wcmd, wd.texture, 0.1, 0.1, 0.1);
            [wd addPresentedHandler:^(id<MTLDrawable> presented) {
                warmTime = presented.presentedTime;
                dispatch_semaphore_signal(warmSem);
            }];
            [wcmd presentDrawable:wd];
            [wcmd commit];
        }
        const CFTimeInterval wdl = CACurrentMediaTime() + 1.0;
        while (dispatch_semaphore_wait(warmSem, DISPATCH_TIME_NOW) != 0 && CACurrentMediaTime() < wdl)
            fx_pump_appkit(0.005);
        if (warmTime > 0) break;
    }
    const MTLTextureUsage sourceUsage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> previous = fx_texture(device, descriptor.colorTextureFormat, output, sourceUsage);
    id<MTLTexture> current = fx_texture(device, descriptor.colorTextureFormat, output, sourceUsage);
    id<MTLTexture> midpoint = fx_texture(device, descriptor.outputTextureFormat, output, MTLTextureUsageShaderWrite);
    interpolator.colorTexture = current;
    interpolator.prevColorTexture = previous;
    interpolator.outputTexture = midpoint;
    interpolator.depthTexture = fx_texture(device, descriptor.depthTextureFormat, input, sourceUsage);
    interpolator.motionTexture = fx_texture(device, descriptor.motionTextureFormat, input, sourceUsage);
    interpolator.deltaTime = (float)(2.0 * period / NSEC_PER_SEC);
    id<MTLCommandBuffer> command = [queue commandBuffer];
    fx_clear(command, previous, 0.25, 0.5, 0.75);
    fx_clear(command, current, 0.25, 0.5, 0.75);
    fx_clear(command, interpolator.depthTexture, 0.5, 0, 0);
    fx_clear(command, interpolator.motionTexture, 0, 0, 0);
    interpolator.shouldResetHistory = YES;
    [interpolator encodeToCommandBuffer:command];
    fx_finish(command);

    command = [queue commandBuffer];
    interpolator.shouldResetHistory = NO;
    [interpolator encodeToCommandBuffer:command];
    fx_finish(command);

    const id<MTLTexture> images[] = {previous, midpoint, current};
    const uint64_t ready = (uint64_t)(CACurrentMediaTime() * NSEC_PER_SEC);
    garnet_fx_presents presents;
    assert(garnet_fx_schedule(ready + 4 * period, ready, period, true, &presents));
    assert(presents.interpolated);
    const uint64_t targets[] = {presents.interpolated - period, presents.interpolated, presents.real};
    CFTimeInterval presentedTimes[3] = {0, 0, 0};
    NSUInteger drawableIDs[3] = {0, 0, 0};
    CFTimeInterval *presentedPtr = presentedTimes;
    NSUInteger *idsPtr = drawableIDs;
    dispatch_group_t presentedGroup = dispatch_group_create();
    for (NSUInteger index = 0; index < 3; ++index) {
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            assert(drawable);
            id<MTLTexture> destination = drawable.texture;
            assert(destination && destination.device == device);
            id<MTLCommandBuffer> presentCmd = [queue commandBuffer];
            assert(presentCmd);
            id<MTLBlitCommandEncoder> copy = [presentCmd blitCommandEncoder];
            assert(copy);
            [copy copyFromTexture:images[index] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(output, output, 1) toTexture:destination destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [copy endEncoding];
            dispatch_group_enter(presentedGroup);
            [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
                presentedPtr[index] = presented.presentedTime;
                idsPtr[index] = presented.drawableID;
                dispatch_group_leave(presentedGroup);
            }];
            [presentCmd presentDrawable:drawable atTime:(CFTimeInterval)targets[index] / NSEC_PER_SEC];
            [presentCmd commit];
        }
        fx_pump_appkit(0.0);
    }
    const CFTimeInterval timeout = CACurrentMediaTime() + 5;
    while (dispatch_group_wait(presentedGroup, DISPATCH_TIME_NOW) != 0 && CACurrentMediaTime() < timeout)
        fx_pump_appkit(0.005);
    assert(dispatch_group_wait(presentedGroup, DISPATCH_TIME_NOW) == 0);
    CFTimeInterval previousTime = 0;
    for (NSUInteger index = 0; index < 3; ++index) {
        const CFTimeInterval actual = presentedTimes[index];
        const CFTimeInterval target = (CFTimeInterval)targets[index] / NSEC_PER_SEC;
        printf("MetalFX drawable %lu target %.6f presented %.6f\n", (unsigned long)drawableIDs[index], target, actual);
        assert(actual > previousTime && actual - target >= -0.001 && actual - target < 3.0 / refresh);
        previousTime = actual;
    }
    [window orderOut:nil];
}

static void fx_m4_commit(id<MTL4CommandQueue> queue, id<MTL4CommandBuffer> cmd, const char *label) API_AVAILABLE(macos(26.0)) {
    [cmd endCommandBuffer];
    if (label) {
        fprintf(stderr, "fx-split: submitting %s...\n", label);
        fflush(stderr);
    }
    MTL4CommitOptions *opts = [MTL4CommitOptions new];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSError *fbErr = nil;
    [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        fbErr = feedback.error;
        dispatch_semaphore_signal(done);
    }];
    id<MTL4CommandBuffer> batch[1] = {cmd};
    [queue commit:batch count:1 options:opts];
    assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0);
    if (fbErr) fprintf(stderr, "%s: %s\n", label ? label : "m4_commit", fbErr.localizedDescription.UTF8String);
    assert(!fbErr);
    if (label) {
        fprintf(stderr, "fx-split: %s completed OK\n", label);
        fflush(stderr);
    }
}

static void verify_metal4_fx(id<MTLDevice> device, BOOL split) API_AVAILABLE(macos(26.0)) {
    enum { input = 128, output = 256 };
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    assert(compiler && !error);
    id<MTL4Compiler> nilCompiler = nil;
    assert([MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device]);
    assert(![[MTLFXTemporalDenoisedScalerDescriptor new] newTemporalDenoisedScalerWithDevice:device compiler:compiler]);

    MTLFXTemporalDenoisedScalerDescriptor *denoisedDesc = [MTLFXTemporalDenoisedScalerDescriptor new];
    denoisedDesc.inputWidth = denoisedDesc.inputHeight = input;
    denoisedDesc.outputWidth = denoisedDesc.outputHeight = output;
    denoisedDesc.colorTextureFormat = denoisedDesc.outputTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.depthTextureFormat = MTLPixelFormatR32Float;
    denoisedDesc.motionTextureFormat = MTLPixelFormatRG16Float;
    denoisedDesc.diffuseAlbedoTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.specularAlbedoTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.normalTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.roughnessTextureFormat = MTLPixelFormatR8Unorm;
    denoisedDesc.denoiseStrengthMaskTextureEnabled = YES;
    denoisedDesc.denoiseStrengthMaskTextureFormat = MTLPixelFormatR8Unorm;
    assert(![denoisedDesc newTemporalDenoisedScalerWithDevice:device compiler:nilCompiler]);
    id<MTL4FXTemporalDenoisedScaler> m4Denoised = [denoisedDesc newTemporalDenoisedScalerWithDevice:device compiler:compiler];
    assert(m4Denoised && [m4Denoised conformsToProtocol:@protocol(MTL4FXTemporalDenoisedScaler)] &&
           m4Denoised.outputWidth == output && m4Denoised.outputHeight == output);
    denoisedDesc.outputTextureFormat = MTLPixelFormatR8Uint;
    assert(![denoisedDesc newTemporalDenoisedScalerWithDevice:device compiler:compiler]);

    MTLFXTemporalScalerDescriptor *temporal = [MTLFXTemporalScalerDescriptor new];
    temporal.inputWidth = temporal.inputHeight = input;
    temporal.outputWidth = temporal.outputHeight = output;
    temporal.colorTextureFormat = temporal.outputTextureFormat = MTLPixelFormatRGBA16Float;
    temporal.depthTextureFormat = MTLPixelFormatR32Float;
    temporal.motionTextureFormat = MTLPixelFormatRG16Float;
    temporal.inputContentPropertiesEnabled = YES;
    temporal.inputContentMinScale = 0.5f;
    temporal.inputContentMaxScale = 1.0f;
    assert([MTLFXTemporalScalerDescriptor supportsMetal4FX:device]);
    assert(![temporal newTemporalScalerWithDevice:device compiler:nilCompiler]);
    id<MTL4FXTemporalScaler> scaler = [temporal newTemporalScalerWithDevice:device compiler:compiler];
    assert(scaler && [scaler conformsToProtocol:@protocol(MTL4FXTemporalScaler)] && scaler.outputWidth == output);
    temporal.outputTextureFormat = MTLPixelFormatR8Uint;
    assert(![temporal newTemporalScalerWithDevice:device compiler:compiler]);

    MTLFXFrameInterpolatorDescriptor *interpolation = [MTLFXFrameInterpolatorDescriptor new];
    interpolation.inputWidth = interpolation.inputHeight = input;
    interpolation.outputWidth = interpolation.outputHeight = output;
    interpolation.colorTextureFormat = interpolation.outputTextureFormat = MTLPixelFormatRGBA16Float;
    interpolation.depthTextureFormat = MTLPixelFormatR32Float;
    interpolation.motionTextureFormat = MTLPixelFormatRG16Float;
    interpolation.scaler = scaler;
    assert([MTLFXFrameInterpolatorDescriptor supportsMetal4FX:device]);
    assert(![interpolation newFrameInterpolatorWithDevice:device compiler:nilCompiler]);
    id<MTL4FXFrameInterpolator> interpolator = [interpolation newFrameInterpolatorWithDevice:device compiler:compiler];
    assert(interpolator && [interpolator conformsToProtocol:@protocol(MTL4FXFrameInterpolator)] && interpolator.outputHeight == output);
    interpolation.depthTextureFormat = MTLPixelFormatR8Uint;
    assert(![interpolation newFrameInterpolatorWithDevice:device compiler:compiler]);

    const MTLTextureUsage srcUsage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> inColor = fx_texture(device, MTLPixelFormatRGBA16Float, input, srcUsage);
    id<MTLTexture> depth = fx_texture(device, MTLPixelFormatR32Float, input, srcUsage);
    id<MTLTexture> motion = fx_texture(device, MTLPixelFormatRG16Float, input, srcUsage);
    id<MTLTexture> upscaled = fx_texture(device, MTLPixelFormatRGBA16Float, output, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> denoisedOut = fx_texture(device, MTLPixelFormatRGBA16Float, output, MTLTextureUsageShaderWrite);
    id<MTLTexture> normalTex = fx_texture(device, MTLPixelFormatRGBA16Float, input, srcUsage);
    id<MTLTexture> denoiseMask = fx_texture(device, MTLPixelFormatR8Unorm, input, srcUsage);
    id<MTLTexture> prevColor = fx_texture(device, MTLPixelFormatRGBA16Float, output, srcUsage);
    id<MTLTexture> interpOut = fx_texture(device, MTLPixelFormatRGBA16Float, output, MTLTextureUsageShaderWrite);

    id<MTLCommandQueue> initQueue = [device newCommandQueue];
    id<MTLCommandBuffer> initCmd = [initQueue commandBuffer];
    fx_clear(initCmd, inColor, 0.3, 0.5, 0.7);
    fx_clear(initCmd, depth, 0.5, 0, 0);
    fx_clear(initCmd, motion, 0, 0, 0);
    fx_clear(initCmd, normalTex, 0, 0, 1);
    fx_clear(initCmd, denoiseMask, 0, 0, 0);
    fx_clear(initCmd, prevColor, 0.3, 0.5, 0.7);
    fx_finish(initCmd);

    m4Denoised.colorTexture = inColor;
    m4Denoised.depthTexture = depth;
    m4Denoised.motionTexture = motion;
    m4Denoised.normalTexture = normalTex;
    m4Denoised.denoiseStrengthMaskTexture = denoiseMask;
    m4Denoised.outputTexture = denoisedOut;
    m4Denoised.shouldResetHistory = YES;

    scaler.colorTexture = inColor;
    scaler.depthTexture = depth;
    scaler.motionTexture = motion;
    scaler.outputTexture = upscaled;
    scaler.inputContentWidth = input;
    scaler.inputContentHeight = input;
    scaler.reset = YES;

    interpolator.colorTexture = upscaled;
    interpolator.prevColorTexture = prevColor;
    interpolator.depthTexture = depth;
    interpolator.motionTexture = motion;
    interpolator.outputTexture = interpOut;
    interpolator.nearPlane = 0.1f;
    interpolator.farPlane = 500.0f;
    interpolator.fieldOfView = 60.0f;
    interpolator.aspectRatio = 1.0f;
    interpolator.shouldResetHistory = YES;

    id<MTL4CommandQueue> m4Queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> m4Cmd = [device newCommandBuffer];
    assert(m4Queue && allocator && m4Cmd);
    if (split) {
        [m4Cmd beginCommandBufferWithAllocator:allocator];
        [m4Denoised encodeToCommandBuffer:m4Cmd];
        fx_m4_commit(m4Queue, m4Cmd, "m4Denoised");
        fx_expect_flat(device, initQueue, denoisedOut, "denoised_scaler", 0.3f, 0.5f, 0.7f);

        [allocator reset];
        [m4Cmd beginCommandBufferWithAllocator:allocator];
        [scaler encodeToCommandBuffer:m4Cmd];
        fx_m4_commit(m4Queue, m4Cmd, "temporal_scaler");
        fx_expect_flat(device, initQueue, upscaled, "temporal_scaler", 0.3f, 0.5f, 0.7f);

        [allocator reset];
        [m4Cmd beginCommandBufferWithAllocator:allocator];
        [interpolator encodeToCommandBuffer:m4Cmd];
        fx_m4_commit(m4Queue, m4Cmd, "frame_interpolator");
        fx_expect_flat(device, initQueue, interpOut, "frame_interpolator", 0.3f, 0.5f, 0.7f);
    } else {
        [m4Cmd beginCommandBufferWithAllocator:allocator];
        [m4Denoised encodeToCommandBuffer:m4Cmd];
        [scaler encodeToCommandBuffer:m4Cmd];
        [interpolator encodeToCommandBuffer:m4Cmd];
        fx_m4_commit(m4Queue, m4Cmd, NULL);
        fx_expect_flat(device, initQueue, denoisedOut, "denoised_scaler", 0.3f, 0.5f, 0.7f);
        fx_expect_flat(device, initQueue, upscaled, "temporal_scaler", 0.3f, 0.5f, 0.7f);
        fx_expect_flat(device, initQueue, interpOut, "frame_interpolator", 0.3f, 0.5f, 0.7f);
    }

    /* Reuse the same Metal 4 scaler on a second MTL4CommandQueue without history reset. */
    id<MTL4CommandQueue> m4Queue2 = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> alloc2 = [device newCommandAllocator];
    id<MTL4CommandBuffer> m4Cmd2 = [device newCommandBuffer];
    assert(m4Queue2 && alloc2 && m4Cmd2);
    scaler.reset = NO;
    [m4Cmd2 beginCommandBufferWithAllocator:alloc2];
    [scaler encodeToCommandBuffer:m4Cmd2];
    fx_m4_commit(m4Queue2, m4Cmd2, split ? "temporal_scaler_queue2" : NULL);
    fx_expect_flat(device, initQueue, upscaled, "temporal_scaler_queue2", 0.3f, 0.5f, 0.7f);
}

static void verify_factories(id<MTLDevice> device, BOOL metal4, BOOL split) API_AVAILABLE(macos(26.0)) {
    assert([device supportsFamily:MTLGPUFamilyMetal4] == metal4);
    for (NSInteger family = 1001; family <= 1010; ++family)
        assert(![device supportsFamily:(MTLGPUFamily)family]);
    assert([MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device]);
    assert(![[MTLFXTemporalDenoisedScalerDescriptor new] newTemporalDenoisedScalerWithDevice:device]);
    if (!metal4) assert(![MTLFXTemporalDenoisedScalerDescriptor supportsMetal4FX:device]);
    MTLFXTemporalDenoisedScalerDescriptor *denoisedDesc = [MTLFXTemporalDenoisedScalerDescriptor new];
    denoisedDesc.inputWidth = denoisedDesc.inputHeight = 128;
    denoisedDesc.outputWidth = denoisedDesc.outputHeight = 256;
    denoisedDesc.colorTextureFormat = denoisedDesc.outputTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.depthTextureFormat = MTLPixelFormatDepth32Float;
    denoisedDesc.motionTextureFormat = MTLPixelFormatRG16Float;
    denoisedDesc.diffuseAlbedoTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.specularAlbedoTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.normalTextureFormat = MTLPixelFormatRGBA16Float;
    denoisedDesc.roughnessTextureFormat = MTLPixelFormatR8Unorm;
    denoisedDesc.denoiseStrengthMaskTextureEnabled = YES;
    denoisedDesc.denoiseStrengthMaskTextureFormat = MTLPixelFormatR8Unorm;
    id<MTLFXTemporalDenoisedScaler> denoised = [denoisedDesc newTemporalDenoisedScalerWithDevice:device];
    assert(denoised && [denoised conformsToProtocol:@protocol(MTLFXTemporalDenoisedScaler)] && denoised.outputWidth == 256);
    assert(denoised.colorTextureUsage == MTLTextureUsageShaderRead &&
           denoised.normalTextureUsage == MTLTextureUsageShaderRead &&
           denoised.denoiseStrengthMaskTextureUsage == MTLTextureUsageShaderRead &&
           denoised.outputTextureUsage == MTLTextureUsageShaderWrite);
    denoisedDesc.normalTextureFormat = MTLPixelFormatR8Uint;
    assert(![denoisedDesc newTemporalDenoisedScalerWithDevice:device]);

    MTLFXTemporalScalerDescriptor *temporal = [MTLFXTemporalScalerDescriptor new];
    temporal.inputWidth = temporal.inputHeight = 128;
    temporal.outputWidth = temporal.outputHeight = 256;
    temporal.colorTextureFormat = temporal.outputTextureFormat = MTLPixelFormatRGBA16Float;
    temporal.depthTextureFormat = MTLPixelFormatDepth32Float;
    temporal.motionTextureFormat = MTLPixelFormatRG16Float;
    assert([MTLFXTemporalScalerDescriptor supportsDevice:device]);
    if (!metal4) assert(![MTLFXTemporalScalerDescriptor supportsMetal4FX:device]);
    id<MTLFXTemporalScaler> scaler = [temporal newTemporalScalerWithDevice:device];
    assert([scaler conformsToProtocol:@protocol(MTLFXTemporalScaler)] && scaler.outputWidth == 256);
    assert(scaler.colorTextureUsage == MTLTextureUsageShaderRead && scaler.outputTextureUsage == MTLTextureUsageShaderWrite);
    temporal.outputTextureFormat = MTLPixelFormatR8Uint;
    assert(![temporal newTemporalScalerWithDevice:device]);

    MTLFXFrameInterpolatorDescriptor *interpolation = [MTLFXFrameInterpolatorDescriptor new];
    interpolation.inputWidth = interpolation.inputHeight = 128;
    interpolation.outputWidth = interpolation.outputHeight = 256;
    interpolation.colorTextureFormat = interpolation.outputTextureFormat = MTLPixelFormatRGBA16Float;
    interpolation.depthTextureFormat = MTLPixelFormatDepth32Float;
    interpolation.motionTextureFormat = MTLPixelFormatRG16Float;
    interpolation.uiTextureFormat = MTLPixelFormatRGBA16Float;
    assert([MTLFXFrameInterpolatorDescriptor supportsDevice:device]);
    if (!metal4) assert(![MTLFXFrameInterpolatorDescriptor supportsMetal4FX:device]);
    id<MTLFXFrameInterpolator> interpolator = [interpolation newFrameInterpolatorWithDevice:device];
    assert([interpolator conformsToProtocol:@protocol(MTLFXFrameInterpolator)] && interpolator.outputHeight == 256);
    interpolator.uiTextureComposited = YES;
    assert(interpolator.isUITextureComposited && interpolator.uiTextureUsage == MTLTextureUsageShaderRead);
    interpolation.depthTextureFormat = MTLPixelFormatR8Uint;
    assert(![interpolation newFrameInterpolatorWithDevice:device]);

    if (metal4) verify_metal4_fx(device, split);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        BOOL present = NO, metal4 = NO, split = NO;
        const char *splitEnv = getenv("GARNET_FX_SPLIT");
        if (splitEnv && splitEnv[0] == '1') split = YES;
        if (argc < 3 || argc > 6 || (strcmp(argv[2], "auto") && strcmp(argv[2], "fsr3") && strcmp(argv[2], "fsr4"))) {
            fputs("Usage: test-metalfx-factory GARNET_BUNDLE auto|fsr3|fsr4 [--present] [--metal4] [--split]\n", stderr);
            return 2;
        }
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--present")) present = YES;
            else if (!strcmp(argv[i], "--metal4")) metal4 = YES;
            else if (!strcmp(argv[i], "--split")) split = YES;
            else {
                fputs("Usage: test-metalfx-factory GARNET_BUNDLE auto|fsr3|fsr4 [--present] [--metal4] [--split]\n", stderr);
                return 2;
            }
        }
        if (@available(macOS 26.0, *)) {
            if (!strcmp(argv[2], "auto")) unsetenv("GARNET_METALFX_BACKEND");
            else setenv("GARNET_METALFX_BACKEND", argv[2], 1);
            if (metal4) unsetenv("GARNET_METAL4");
            else setenv("GARNET_METAL4", "0", 1);
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            if (![bundle loadAndReturnError:&error]) {
                fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
                return 1;
            }
            id<MTLDevice> device = [[[bundle classNamed:@"GarnetDevice"] alloc] init];
            assert(device);
            verify_factories(device, metal4, split);
            if (present) verify_presentation(device);
            puts("MetalFX public factory contract passed");
            return 0;
        }
        fputs("The MetalFX factory fixture requires macOS 26\n", stderr);
        return 2;
    }
}
