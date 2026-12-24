/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_color_map_pure.cpp - color attachment maps: bindings, masks and fetch layers.
 */
#include "native/gm_native_color_map_pure.h"

#include <cstdio>

using namespace gm::native;

static int g_failures = 0;

static void check(bool ok, const char *what) {
    if (ok) return;
    ++g_failures;
    std::printf("FAIL: %s\n", what);
}

int main() {
    uint32_t binding = 0u, conflict = 99u;

    for (uint32_t i = 0u; i < kColorSlots; ++i)
        check(color_map_get(kColorMapIdentity, i) == i, "identity map");

    const uint32_t swapped = color_map_with(color_map_with(kColorMapIdentity, 0u, 1u), 1u, 0u);
    check(color_map_get(swapped, 0u) == 1u && color_map_get(swapped, 1u) == 0u &&
              color_map_get(swapped, 2u) == 2u, "swapped map");

    /* A pipeline that does not inherit binds the pass as it is. */
    check(color_map_binding(swapped, 0u, 0x3u, binding, conflict) && binding == kColorMapIdentity,
          "identity pipeline ignores the map");
    check(color_map_binding(kColorMapIdentity, 0x1u, 0x3u, binding, conflict) && binding == kColorMapIdentity,
          "identity map");

    check(color_map_binding(swapped, 0x3u, 0x3u, binding, conflict) &&
              color_map_get(binding, 0u) == 1u && color_map_get(binding, 1u) == 0u &&
              color_binding_mask(binding, 0x3u) == 0x3u, "swap binds both");

    /* Logical 0 to attachment 2: the unused logical 2 keeps its identity entry without a conflict. */
    const uint32_t move = color_map_with(kColorMapIdentity, 0u, 2u);
    check(color_map_binding(move, 0x1u, 0x5u, binding, conflict) && color_map_get(binding, 0u) == 2u &&
              color_binding_mask(binding, 0x5u) == 0x1u, "only declared slots bind");

    check(!color_map_binding(move, 0x5u, 0x5u, binding, conflict) && conflict == 2u,
          "two declared outputs on one attachment");

    /* A named attachment the pass lacks leaves the slot unbound. */
    check(color_map_binding(move, 0x1u, 0x1u, binding, conflict) &&
              color_map_get(binding, 0u) == kColorSlotUnbound && color_binding_mask(binding, 0x1u) == 0u,
          "missing attachment");

    check(color_binding_mask(kColorMapIdentity, 0xA5u) == 0xA5u, "identity mask");

    check(color_fetch_layers(1u, 0u, 0u) == 1u, "one layer");
    check(color_fetch_layers(6u, 2u, 0u) == 4u, "layers past the slice");
    check(color_fetch_layers(6u, 2u, 3u) == 1u, "amplification offset");
    check(color_fetch_layers(6u, 2u, 4u) == 0u && color_fetch_layers(2u, 2u, 0u) == 0u, "outside the texture");

    if (g_failures == 0) std::printf("native color map tests passed\n");
    return g_failures == 0 ? 0 : 1;
}
