/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_color_map_pure.h - logical to physical color attachment maps.
 *
 * A pipeline that inherits the encoder's map declares, exports and blends its colors by logical
 * index; the pass attachments stay physical. A color slot of the hardware is a logical index, so
 * a draw binds to slot L the attachment the map names for L. Both maps and bindings pack one
 * nibble per index.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COLOR_MAP_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COLOR_MAP_PURE_H

#include <cstdint>

namespace gm::native {

constexpr uint32_t kColorSlots = 8u;
constexpr uint32_t kColorMapIdentity = 0x76543210u;
constexpr uint32_t kColorSlotUnbound = 0xFu;

constexpr uint32_t color_map_get(uint32_t map, uint32_t index) { return (map >> (index * 4u)) & 0xFu; }

constexpr uint32_t color_map_with(uint32_t map, uint32_t index, uint32_t value) {
    return (map & ~(0xFu << (index * 4u))) | ((value & 0xFu) << (index * 4u));
}

/* The attachment of each color slot for one draw. declared holds the logical attachments of an
 * inheriting pipeline, 0 for a pipeline that does not inherit: those bind as declared by the pass.
 * False when two declared slots name one attachment; conflict receives the second. */
inline bool color_map_binding(uint32_t map, uint32_t declared, uint32_t passEnabled,
                              uint32_t &binding, uint32_t &conflict) {
    binding = kColorMapIdentity;
    if (declared == 0u || map == kColorMapIdentity) return true;
    uint32_t used = 0u;
    for (uint32_t slot = 0u; slot < kColorSlots; ++slot) {
        uint32_t attachment = kColorSlotUnbound;
        if ((declared >> slot) & 1u) {
            const uint32_t target = color_map_get(map, slot);
            if (target < kColorSlots && ((passEnabled >> target) & 1u)) {
                if ((used >> target) & 1u) {
                    conflict = slot;
                    return false;
                }
                used |= 1u << target;
                attachment = target;
            }
        }
        binding = color_map_with(binding, slot, attachment);
    }
    return true;
}

/* The color slots that have an attachment under a binding. */
constexpr uint32_t color_binding_mask(uint32_t binding, uint32_t passEnabled) {
    uint32_t mask = 0u;
    for (uint32_t slot = 0u; slot < kColorSlots; ++slot) {
        const uint32_t attachment = color_map_get(binding, slot);
        if (attachment < kColorSlots && ((passEnabled >> attachment) & 1u)) mask |= 1u << slot;
    }
    return mask;
}

/* The layers a fragment function can fetch from an attachment of total layers, starting layerOff
 * past the pass's slice. 0 when that start is outside the texture. */
constexpr uint32_t color_fetch_layers(uint32_t total, uint32_t slice, uint32_t layerOff) {
    return slice < total && layerOff < total - slice ? total - slice - layerOff : 0u;
}

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COLOR_MAP_PURE_H */
