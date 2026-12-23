/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_fx_backend.h - FSR 3.1 effects recorded with native Metal
 * objects. The FidelityFX SDK host code plans each frame; the kernels come from
 * the serialized-NIR bundle, so neither Vulkan nor SPIR-V is involved.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_BACKEND_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_BACKEND_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_texture.h"

#include "gm_native_fx_pure.h"

#include <memory>
#include <string>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::fx {

/* Textures of one frame. Optional inputs may be nil. */
struct FrameTextures {
    GarnetNativeTexture *_Nullable color = nil;
    GarnetNativeTexture *_Nullable depth = nil;
    GarnetNativeTexture *_Nullable motion = nil;
    GarnetNativeTexture *_Nullable output = nil;
    GarnetNativeTexture *_Nullable previous = nil;
    GarnetNativeTexture *_Nullable ui = nil;
    GarnetNativeTexture *_Nullable reactive = nil;
    GarnetNativeTexture *_Nullable exposure = nil;
    GarnetNativeTexture *_Nullable diffuse = nil;
    GarnetNativeTexture *_Nullable specular = nil;
    GarnetNativeTexture *_Nullable normal = nil;
    GarnetNativeTexture *_Nullable roughness = nil;
    GarnetNativeTexture *_Nullable hit_distance = nil;
    GarnetNativeTexture *_Nullable denoise_mask = nil;
    GarnetNativeTexture *_Nullable overlay = nil;
};

struct EncodeStats {
    uint32_t passes = 0u;
    std::string last_entry;
};

class Effect {
public:
    virtual ~Effect() = default;
    /* Inputs were validated against the descriptor. On failure nothing more may be recorded
     * with this effect, because its history no longer matches what the GPU will run. */
    virtual bool encode(GarnetNativeCommandBuffer *command, const FrameTextures &textures,
                        const FrameParams &params, id _Nullable fence, id history_fence, bool wait_history,
                        EncodeStats &stats, std::string &error) = 0;
};

/* True when this build and this device can create FSR 3.1 effects. */
bool effects_available(GarnetDevice *device, std::string &error);

size_t bundle_entry_count(GarnetDevice *device);

std::unique_ptr<Effect> create_effect(GarnetDevice *device, const EffectDesc &desc, bool reversed_depth,
                                      std::string &error);

} // namespace gm::native::fx

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_FX_BACKEND_H */
