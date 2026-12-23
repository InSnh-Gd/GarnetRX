/* SPDX-License-Identifier: MIT */
/*
 * gm_dispatch_split.h - Split a direct compute dispatch whose threadgroup count exceeds
 * VkPhysicalDeviceLimits::maxComputeWorkGroupCount on any axis (RADV: {2^32-1, 65535, 65535}).
 *
 * Metal has no such per-axis limit, so an unsplit Y/Z count above 65535 is out-of-spec for
 * vkCmdDispatch. Each piece is one in-limit dispatch whose first threadgroup is passed to the
 * kernel in DispatchRegion.region[0].xyz (metal2vulkan adds that base to WorkgroupId whatever
 * MultiRegion says), so no VK_PIPELINE_CREATE_DISPATCH_BASE_BIT pipeline variant is needed.
 * region[1].xyz must carry the whole Metal grid in threads on every piece.
 *
 * Pure C (no ObjC/Vulkan calls) so the partition is covered by offline ASan+UBSan tests.
 */
#ifndef GM_DISPATCH_SPLIT_H
#define GM_DISPATCH_SPLIT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A partition above this many vkCmdDispatch calls is refused (the command buffer fails) instead
 * of growing the IB without bound: 4096 pieces already cover > 2.6e8 threadgroups on one axis. */
#define GM_DISPATCH_SPLIT_MAX_PIECES 4096u

typedef struct gm_dispatch_piece {
    uint32_t base[3];  /* first threadgroup of the piece in the Metal grid */
    uint32_t count[3]; /* threadgroups to dispatch, each axis within the device limit */
} gm_dispatch_piece_t;

/* On unless GARNET_DISPATCH_SPLIT=0. */
static inline bool gm_dispatch_split_env_enabled(const char *env_val) {
    return env_val == NULL || strcmp(env_val, "0") != 0;
}

/* On unless GARNET_INDIRECT_FOLD=0. */
static inline bool gm_indirect_fold_env_enabled(const char *env_val) {
    return env_val == NULL || strcmp(env_val, "0") != 0;
}

/* A zero limit means "not reported" and never splits that axis. */
static inline bool gm_dispatch_needs_split(const uint32_t groups[3], const uint32_t limit[3]) {
    for (uint32_t d = 0u; d < 3u; ++d) {
        if (limit[d] != 0u && groups[d] > limit[d]) return true;
    }
    return false;
}

static inline uint32_t gm_dispatch_axis_pieces(uint32_t groups, uint32_t limit) {
    if (groups == 0u) return 0u;
    return limit == 0u ? 1u : 1u + (groups - 1u) / limit;
}

/* Number of pieces, or 0 when the grid is empty or needs more than GM_DISPATCH_SPLIT_MAX_PIECES. */
static inline uint32_t gm_dispatch_piece_count(const uint32_t groups[3], const uint32_t limit[3]) {
    uint64_t n = 1ull;
    for (uint32_t d = 0u; d < 3u; ++d) {
        n *= gm_dispatch_axis_pieces(groups[d], limit[d]);
        if (n == 0ull || n > GM_DISPATCH_SPLIT_MAX_PIECES) return 0u;
    }
    return (uint32_t)n;
}

/* Piece `index` in X-fastest order; piece 0 always starts at threadgroup (0, 0, 0). */
static inline bool gm_dispatch_piece_at(const uint32_t groups[3], const uint32_t limit[3],
                                        uint32_t index, gm_dispatch_piece_t *out) {
    if (!out || index >= gm_dispatch_piece_count(groups, limit)) return false;
    uint32_t rest = index;
    for (uint32_t d = 0u; d < 3u; ++d) {
        const uint32_t n = gm_dispatch_axis_pieces(groups[d], limit[d]);
        const uint32_t at = rest % n;
        rest /= n;
        out->base[d] = at * limit[d];
        const uint32_t left = groups[d] - out->base[d];
        out->count[d] = (limit[d] != 0u && left > limit[d]) ? limit[d] : left;
    }
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* GM_DISPATCH_SPLIT_H */
