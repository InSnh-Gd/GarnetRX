/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_fx_hooks.mm - Routes the MetalFX descriptor factories of a
 * GarnetDevice to the native effects. Other devices keep Apple's implementation.
 */
#import "gm_native_objc_fx.h"
#import "gm_native_objc_mtl4.h"

#include "gm_native_fx_pure.h"
#include "../../garnet-fx/garnet_fx_config_pure.h"

#import <objc/runtime.h>

#include <dlfcn.h>

namespace {

constexpr MTLGPUFamily kFamilyMetal4 = static_cast<MTLGPUFamily>(5002);

using SupportsFn = BOOL (*)(id, SEL, id);
using MaxScaleFn = float (*)(id, SEL, id);
/* The attribute is not accepted in an alias declaration. */
typedef id (*FactoryFn)(id, SEL, id) NS_RETURNS_RETAINED;
typedef id (*Metal4FactoryFn)(id, SEL, id, id) NS_RETURNS_RETAINED;

enum Kind { kTemporal, kInterpolation, kDenoised, kKindCount };

struct Originals {
    SupportsFn supports = nullptr;
    FactoryFn factory = nullptr;
    SupportsFn metal4_supports = nullptr;
    Metal4FactoryFn metal4_factory = nullptr;
};
Originals g_original[kKindCount];
MaxScaleFn g_temporal_max_scale_original = nullptr;

GarnetDevice *own_device(id device) {
    return [device isKindOfClass:GarnetDevice.class] ? device : nil;
}

template <Kind kind>
BOOL available(GarnetDevice *device) {
    if (kind == kTemporal) return [device supportsMetalFXTemporalScaler];
    if (kind == kInterpolation) return [device supportsMetalFXFrameInterpolator];
    return [device supportsMetalFXTemporalDenoisedScaler];
}

template <Kind kind>
BOOL supports_hook(id descriptor, SEL selector, id device) {
    GarnetDevice *own = own_device(device);
    return own ? available<kind>(own) : g_original[kind].supports(descriptor, selector, device);
}

float temporal_max_scale_hook(id descriptor, SEL selector, id device) {
    if (own_device(device)) return gm::native::fx::kSupportedInputContentMaxScale;
    return g_temporal_max_scale_original(descriptor, selector, device);
}

template <Kind kind>
BOOL metal4_supports_hook(id descriptor, SEL selector, id device) {
    GarnetDevice *own = own_device(device);
    if (!own) return g_original[kind].metal4_supports(descriptor, selector, device);
    return [own supportsFamily:kFamilyMetal4] && available<kind>(own);
}

template <Kind kind>
NS_RETURNS_RETAINED id factory_hook(id descriptor, SEL selector, id device) {
    GarnetDevice *own = own_device(device);
    if (!own) return g_original[kind].factory(descriptor, selector, device);
    if (kind == kTemporal) return [own newTemporalScalerWithDescriptor:descriptor];
    if (kind == kInterpolation) return [own newFrameInterpolatorWithDescriptor:descriptor];
    return [own newTemporalDenoisedScalerWithDescriptor:descriptor];
}

template <Kind kind>
NS_RETURNS_RETAINED id metal4_factory_hook(id descriptor, SEL selector, id device, id compiler) {
    GarnetDevice *own = own_device(device);
    if (!own) return g_original[kind].metal4_factory(descriptor, selector, device, compiler);
    if (![own supportsFamily:kFamilyMetal4] || ![compiler isKindOfClass:GarnetNativeMTL4Compiler.class] ||
        static_cast<GarnetNativeMTL4Compiler *>(compiler).device != own) {
        NSLog(@"Garnet MetalFX: the Metal 4 factories need a compiler of the same Metal 4 device");
        return nil;
    }
    if (kind == kTemporal) return [own gmNewMetal4TemporalScalerWithDescriptor:descriptor];
    if (kind == kInterpolation) return [own gmNewMetal4FrameInterpolatorWithDescriptor:descriptor];
    return [own gmNewMetal4TemporalDenoisedScalerWithDescriptor:descriptor];
}

template <typename Supports, typename Factory>
void replace(Class descriptor, const char *supports_name, const char *factory_name, Supports supports_hook_fn,
             Factory factory_hook_fn, Supports &supports_original, Factory &factory_original) {
    Method supports = class_getClassMethod(descriptor, sel_registerName(supports_name));
    Method factory = class_getInstanceMethod(descriptor, sel_registerName(factory_name));
    if (!supports || !factory) return; /* not in this macOS version */
    supports_original = reinterpret_cast<Supports>(method_getImplementation(supports));
    factory_original = reinterpret_cast<Factory>(method_getImplementation(factory));
    class_replaceMethod(object_getClass(descriptor), method_getName(supports),
                        reinterpret_cast<IMP>(supports_hook_fn), method_getTypeEncoding(supports));
    class_replaceMethod(descriptor, method_getName(factory), reinterpret_cast<IMP>(factory_hook_fn),
                        method_getTypeEncoding(factory));
}

template <Kind kind>
void hook(const char *class_name, const char *factory, const char *metal4_factory) {
    Class descriptor = objc_lookUpClass(class_name);
    if (!descriptor) return;
    Originals &original = g_original[kind];
    replace<SupportsFn, FactoryFn>(descriptor, "supportsDevice:", factory, supports_hook<kind>, factory_hook<kind>,
                                   original.supports, original.factory);
    replace<SupportsFn, Metal4FactoryFn>(descriptor, "supportsMetal4FX:", metal4_factory, metal4_supports_hook<kind>,
                                         metal4_factory_hook<kind>, original.metal4_supports,
                                         original.metal4_factory);
}

} // namespace

void gm_native_fx_install_hooks(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *bundle_id = NSBundle.mainBundle.bundleIdentifier.UTF8String ?: "";
        const garnet_fx_resolved_config_t config = garnet_fx_config_load_for_process(
            gm::native::mtl::is_current_process_window_server(), bundle_id, getprogname() ?: "");
        const bool scalers = config.upscaler == GARNET_FX_UPSCALER_AUTO || config.upscaler == GARNET_FX_UPSCALER_FSR3;
        const bool interpolation = config.framegen != GARNET_FX_FRAMEGEN_OFF;
        if (!scalers && !interpolation) return;
        if (config.framegen == GARNET_FX_FRAMEGEN_PLUGIN || config.framegen == GARNET_FX_FRAMEGEN_MLFG ||
            (interpolation && config.plugin_id[0]) || config.legacy_fsr4_requested)
            NSLog(@"Garnet MetalFX: external and machine-learning providers need the Vulkan backend; "
                  @"the native backend uses FSR 3.1 instead");
        if (!dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LOCAL | RTLD_NOW)) {
            NSLog(@"Garnet MetalFX: cannot load MetalFX.framework: %s", dlerror() ?: "unknown error");
            return;
        }
        if (scalers) {
            hook<kTemporal>("MTLFXTemporalScalerDescriptor", "newTemporalScalerWithDevice:",
                            "newTemporalScalerWithDevice:compiler:");
            if (Class temporal = objc_lookUpClass("MTLFXTemporalScalerDescriptor")) {
                if (Method max_scale = class_getClassMethod(
                        temporal, sel_registerName("supportedInputContentMaxScaleForDevice:"))) {
                    g_temporal_max_scale_original =
                        reinterpret_cast<MaxScaleFn>(method_getImplementation(max_scale));
                    class_replaceMethod(object_getClass(temporal), method_getName(max_scale),
                                        reinterpret_cast<IMP>(temporal_max_scale_hook),
                                        method_getTypeEncoding(max_scale));
                }
            }
            hook<kDenoised>("MTLFXTemporalDenoisedScalerDescriptor", "newTemporalDenoisedScalerWithDevice:",
                            "newTemporalDenoisedScalerWithDevice:compiler:");
        }
        if (interpolation)
            hook<kInterpolation>("MTLFXFrameInterpolatorDescriptor", "newFrameInterpolatorWithDevice:",
                                 "newFrameInterpolatorWithDevice:compiler:");
    });
}
