/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_fx.h - Internal (hidden-visibility) MetalFX objects of the
 * native backend: temporal scaler, frame interpolator and temporal denoised
 * scaler, each for Metal 3 and Metal 4 command buffers. The work is recorded by
 * gm_native_objc_fx_backend.*.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_shell.h"

NS_ASSUME_NONNULL_BEGIN

/* Diagnostics shared by all effects. */
@protocol GarnetNativeFXDiagnostics <NSObject>
- (NSUInteger)gmLoadedBundleEntries;
/* Bundle entry of the last recorded kernel. */
- (NSString *)gmPlannedEntryName;
/* Kernels recorded since the effect was created. */
- (uint32_t)gmDispatchedPassCount;
@end

@interface GarnetDevice (GarnetNativeFX)
- (BOOL)gmFXAvailable;
- (BOOL)supportsMetalFXTemporalScaler;
- (BOOL)supportsMetalFXFrameInterpolator;
- (BOOL)supportsMetalFXTemporalDenoisedScaler;
/* Return nil and log the reason when the descriptor cannot be served. */
- (nullable id)newTemporalScalerWithDescriptor:(id)descriptor NS_RETURNS_RETAINED;
- (nullable id)newFrameInterpolatorWithDescriptor:(id)descriptor NS_RETURNS_RETAINED;
- (nullable id)newTemporalDenoisedScalerWithDescriptor:(id)descriptor NS_RETURNS_RETAINED;
- (nullable id)gmNewMetal4TemporalScalerWithDescriptor:(id)descriptor NS_RETURNS_RETAINED;
- (nullable id)gmNewMetal4FrameInterpolatorWithDescriptor:(id)descriptor NS_RETURNS_RETAINED;
- (nullable id)gmNewMetal4TemporalDenoisedScalerWithDescriptor:(id)descriptor NS_RETURNS_RETAINED;
@end

/* Makes the MetalFX descriptor factories return the objects above for a GarnetDevice, unless
 * the user's MetalFX settings select another implementation. Safe to call repeatedly. */
__attribute__((visibility("hidden"))) void gm_native_fx_install_hooks(void);

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_H */
