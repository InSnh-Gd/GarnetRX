/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_hazard.h - Per-command-buffer GFX12 resource hazard tracker for
 * Garnet's native compute and blit PM4 encoders.
 *
 * Tracks per-BO read, write, and CP indirect-argument accesses using O(1)
 * generation counters so independent dispatches emit zero barriers, shader
 * RAW/WAW/WAR conflicts emit GFX12 L0-only barriers (GLV_INV | GLK_INV =
 * 0x180, keeping unified coherent GL2 resident), CP indirect dispatch
 * hazards emit GL2 writeback + L0 invalidate (0x18180, no GL2_INV), and
 * IB-end or cross-queue boundaries emit a full device rinse (0x1C1C1).
 *
 * Default-ON with GARNET_HAZARD_TRACK=0 triage kill-switch restoring
 * conservative per-dispatch L0 barriers.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_HAZARD_H
#define GARNET_METAL_NATIVE_GM_NATIVE_HAZARD_H

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GM_NATIVE_HAZARD_TABLE_CAP 128u

/* Resource access flags for native per-CB hazard tracking. */
#define GM_NATIVE_HAZARD_ACCESS_READ       (1u << 0)
#define GM_NATIVE_HAZARD_ACCESS_WRITE      (1u << 1)
#define GM_NATIVE_HAZARD_ACCESS_INDIRECT   (1u << 2) /* CP indirect fetch at system scope */
#define GM_NATIVE_HAZARD_ACCESS_UNTRACKED  (1u << 3) /* MTLHazardTrackingModeUntracked */

typedef enum gm_native_hazard_action {
    GM_NATIVE_HAZARD_NONE        = 0, /* No conflict; elide barrier completely */
    GM_NATIVE_HAZARD_L0_COHERENT = 1, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM 0x00180 (GLV_INV|GLK_INV) */
    GM_NATIVE_HAZARD_INDIRECT    = 2, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM 0x18180 (GL2_WB|GLV|GLK) */
    GM_NATIVE_HAZARD_DEVICE      = 3, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM 0x1C1C1 (full device rinse) */
} gm_native_hazard_action_t;

typedef struct gm_native_bo_access {
    uint64_t bo_id;   /* Unique BO identifier (GPU VA base or KMS handle) */
    uint64_t offset;  /* Byte offset within BO (0 when tracking full BO) */
    uint64_t size;    /* Byte length within BO (0 means whole BO [0, UINT64_MAX]) */
    uint32_t flags;   /* Bitmask of GM_NATIVE_HAZARD_ACCESS_* */
} gm_native_bo_access_t;

typedef struct gm_native_hazard_op {
    const gm_native_bo_access_t *accesses;
    uint32_t                     count;
    bool                         wild_read;               /* Arbitrary BDA / argbuf read */
    bool                         wild_write;              /* Arbitrary BDA / argbuf write */
    bool                         is_indirect_dispatch;    /* CP reads indirect args */
    bool                         requires_device_barrier; /* External / cross-queue handoff */
} gm_native_hazard_op_t;

typedef struct gm_native_hazard_entry {
    uint64_t bo_id;
    uint64_t offset;
    uint64_t size;
    uint64_t read_gen;
    uint64_t write_gen;
    uint64_t indirect_write_gen;
} gm_native_hazard_entry_t;

typedef struct gm_native_hazard_tracker {
    uint64_t gen;                    /* Shader L0 barrier epoch (starts at 1) */
    uint64_t indirect_gen;           /* CP system-scope GL2 writeback epoch (starts at 1) */
    bool     enabled;                /* Default true; false when GARNET_HAZARD_TRACK=0 */
    bool     has_dispatched;         /* At least one op recorded since last barrier */
    bool     indirect_saturated;     /* Conservative indirect barrier forced until cleared */

    uint64_t any_read_gen;
    uint64_t any_write_gen;
    uint64_t indirect_any_write_gen;
    uint64_t wild_read_gen;
    uint64_t wild_write_gen;

    gm_native_hazard_entry_t entries[GM_NATIVE_HAZARD_TABLE_CAP];
    uint32_t                 entry_count;

    /* Telemetry counters */
    uint64_t ops_checked;
    uint64_t barriers_elided;
    uint64_t l0_barriers;
    uint64_t indirect_barriers;
    uint64_t device_barriers;
} gm_native_hazard_tracker_t;

static inline bool gm_native_hazard_str_eq_nocase(const char *a, const char *b) {
    if (!a || !b)
        return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* Parse GARNET_HAZARD_TRACK: default true; "0"/"false"/"off"/"no" disable tracking. */
static inline bool gm_native_hazard_env_enabled(const char *env_override) {
    const char *val = env_override ? env_override : getenv("GARNET_HAZARD_TRACK");
    if (!val || val[0] == '\0')
        return true;
    if (strcmp(val, "0") == 0 ||
        gm_native_hazard_str_eq_nocase(val, "false") ||
        gm_native_hazard_str_eq_nocase(val, "off") ||
        gm_native_hazard_str_eq_nocase(val, "no")) {
        return false;
    }
    return true;
}

/* Half-open byte-range overlap check with overflow saturation; size == 0 means full BO. */
static inline bool gm_native_hazard_ranges_overlap(uint64_t off_a, uint64_t size_a,
                                                   uint64_t off_b, uint64_t size_b) {
    if (size_a == 0ull || size_b == 0ull)
        return true;
    const uint64_t end_a = (size_a > UINT64_MAX - off_a) ? UINT64_MAX : (off_a + size_a);
    const uint64_t end_b = (size_b > UINT64_MAX - off_b) ? UINT64_MAX : (off_b + size_b);
    return (off_a < end_b) && (off_b < end_a);
}

static inline void gm_native_hazard_init(gm_native_hazard_tracker_t *t, bool enabled) {
    if (!t)
        return;
    memset(t, 0, sizeof(*t));
    t->gen = 1ull;
    t->indirect_gen = 1ull;
    t->enabled = enabled;
}

static inline void gm_native_hazard_reset(gm_native_hazard_tracker_t *t) {
    if (!t)
        return;
    const bool enabled = t->enabled;
    gm_native_hazard_init(t, enabled);
}

static inline void gm_native_hazard_compact_stale(gm_native_hazard_tracker_t *t) {
    uint32_t dst = 0u;
    for (uint32_t i = 0u; i < t->entry_count; ++i) {
        const gm_native_hazard_entry_t *e = &t->entries[i];
        const bool live = (e->read_gen == t->gen) ||
                          (e->write_gen == t->gen) ||
                          (e->indirect_write_gen == t->indirect_gen);
        if (live) {
            if (dst != i)
                t->entries[dst] = *e;
            ++dst;
        }
    }
    t->entry_count = dst;
}

/* Advance generation counters on barrier emission.
 * L0 barriers advance only `gen`, keeping `indirect_gen` live because L0
 * invalidation does not write back dirty GL2 lines for CP system-scope fetch. */
static inline void gm_native_hazard_on_barrier(gm_native_hazard_tracker_t *t,
                                               gm_native_hazard_action_t action) {
    if (!t || action == GM_NATIVE_HAZARD_NONE)
        return;
    if (action == GM_NATIVE_HAZARD_L0_COHERENT) {
        t->gen++;
        t->has_dispatched = false;
        t->l0_barriers++;
    } else {
        t->gen++;
        t->indirect_gen++;
        t->indirect_saturated = false;
        t->has_dispatched = false;
        t->entry_count = 0u;
        if (action == GM_NATIVE_HAZARD_INDIRECT)
            t->indirect_barriers++;
        else
            t->device_barriers++;
    }
}

static inline gm_native_hazard_action_t gm_native_hazard_check(const gm_native_hazard_tracker_t *t,
                                                               const gm_native_hazard_op_t *op) {
    if (!t || !op)
        return GM_NATIVE_HAZARD_NONE;

    if (op->requires_device_barrier)
        return GM_NATIVE_HAZARD_DEVICE;

    /* Triage kill-switch GARNET_HAZARD_TRACK=0: conservative barrier between all ops. */
    if (!t->enabled) {
        if (op->is_indirect_dispatch) {
            if (t->has_dispatched || t->indirect_any_write_gen == t->indirect_gen ||
                t->indirect_saturated) {
                return GM_NATIVE_HAZARD_INDIRECT;
            }
            return GM_NATIVE_HAZARD_NONE;
        }
        return t->has_dispatched ? GM_NATIVE_HAZARD_L0_COHERENT : GM_NATIVE_HAZARD_NONE;
    }

    /* 1. Check CP indirect-argument hazard (requires GL2_WB | GLV_INV | GLK_INV = 0x18180). */
    bool has_explicit_indirect = false;
    bool need_indirect_barrier = false;
    for (uint32_t i = 0u; i < op->count; ++i) {
        const gm_native_bo_access_t *a = &op->accesses[i];
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_UNTRACKED) != 0u)
            continue;
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_INDIRECT) == 0u)
            continue;
        has_explicit_indirect = true;
        if (t->indirect_saturated) {
            need_indirect_barrier = true;
            break;
        }
        if (a->bo_id == 0ull) {
            if (t->indirect_any_write_gen == t->indirect_gen) {
                need_indirect_barrier = true;
                break;
            }
            continue;
        }
        for (uint32_t j = 0u; j < t->entry_count; ++j) {
            const gm_native_hazard_entry_t *e = &t->entries[j];
            if (e->indirect_write_gen != t->indirect_gen)
                continue;
            if (e->bo_id == a->bo_id &&
                gm_native_hazard_ranges_overlap(e->offset, e->size, a->offset, a->size)) {
                need_indirect_barrier = true;
                break;
            }
        }
        if (need_indirect_barrier)
            break;
    }
    if (op->is_indirect_dispatch && !has_explicit_indirect) {
        if (t->indirect_saturated || t->indirect_any_write_gen == t->indirect_gen)
            need_indirect_barrier = true;
    }
    if (need_indirect_barrier)
        return GM_NATIVE_HAZARD_INDIRECT;

    /* 2. Check shader-to-shader RAW / WAW / WAR hazards in current L0 generation. */
    bool op_has_tracked_read = op->wild_read;
    bool op_has_tracked_write = op->wild_write;
    for (uint32_t i = 0u; i < op->count; ++i) {
        const gm_native_bo_access_t *a = &op->accesses[i];
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_UNTRACKED) != 0u)
            continue;
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_READ) != 0u)
            op_has_tracked_read = true;
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_WRITE) != 0u)
            op_has_tracked_write = true;
    }

    if (t->wild_write_gen == t->gen && (op_has_tracked_read || op_has_tracked_write))
        return GM_NATIVE_HAZARD_L0_COHERENT;
    if (op->wild_write && (t->any_read_gen == t->gen || t->any_write_gen == t->gen))
        return GM_NATIVE_HAZARD_L0_COHERENT;
    if (op->wild_read && t->any_write_gen == t->gen)
        return GM_NATIVE_HAZARD_L0_COHERENT;
    if (t->wild_read_gen == t->gen && op_has_tracked_write)
        return GM_NATIVE_HAZARD_L0_COHERENT;

    for (uint32_t i = 0u; i < op->count; ++i) {
        const gm_native_bo_access_t *a = &op->accesses[i];
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_UNTRACKED) != 0u)
            continue;
        const bool want_read = (a->flags & GM_NATIVE_HAZARD_ACCESS_READ) != 0u;
        const bool want_write = (a->flags & GM_NATIVE_HAZARD_ACCESS_WRITE) != 0u;
        if (!want_read && !want_write)
            continue;
        if (a->bo_id == 0ull) {
            /* Untyped BO handle fails closed conservatively. */
            if ((want_read && t->any_write_gen == t->gen) ||
                (want_write && (t->any_read_gen == t->gen || t->any_write_gen == t->gen))) {
                return GM_NATIVE_HAZARD_L0_COHERENT;
            }
            continue;
        }
        for (uint32_t j = 0u; j < t->entry_count; ++j) {
            const gm_native_hazard_entry_t *e = &t->entries[j];
            if (e->bo_id != a->bo_id)
                continue;
            const bool prev_read = (e->read_gen == t->gen);
            const bool prev_write = (e->write_gen == t->gen);
            if (!prev_read && !prev_write)
                continue;
            if (!gm_native_hazard_ranges_overlap(e->offset, e->size, a->offset, a->size))
                continue;
            /* RAW (write->read), WAW (write->write), WAR (read->write); RAR is hazard-free. */
            if ((want_read && prev_write) || (want_write && (prev_write || prev_read)))
                return GM_NATIVE_HAZARD_L0_COHERENT;
        }
    }

    return GM_NATIVE_HAZARD_NONE;
}

static inline void gm_native_hazard_record(gm_native_hazard_tracker_t *t,
                                           const gm_native_hazard_op_t *op) {
    if (!t || !op)
        return;

    t->has_dispatched = true;
    if (op->wild_read) {
        t->wild_read_gen = t->gen;
        t->any_read_gen = t->gen;
    }
    if (op->wild_write) {
        t->wild_write_gen = t->gen;
        t->any_write_gen = t->gen;
        t->indirect_any_write_gen = t->indirect_gen;
        t->indirect_saturated = true;
    }

    for (uint32_t i = 0u; i < op->count; ++i) {
        const gm_native_bo_access_t *a = &op->accesses[i];
        if ((a->flags & GM_NATIVE_HAZARD_ACCESS_UNTRACKED) != 0u)
            continue;
        const bool is_read = (a->flags & GM_NATIVE_HAZARD_ACCESS_READ) != 0u;
        const bool is_write = (a->flags & GM_NATIVE_HAZARD_ACCESS_WRITE) != 0u;
        if (!is_read && !is_write)
            continue;

        if (is_read)
            t->any_read_gen = t->gen;
        if (is_write) {
            t->any_write_gen = t->gen;
            t->indirect_any_write_gen = t->indirect_gen;
        }

        if (a->bo_id == 0ull) {
            if (is_read)
                t->wild_read_gen = t->gen;
            if (is_write) {
                t->wild_write_gen = t->gen;
                t->indirect_saturated = true;
            }
            continue;
        }

        /* Merge into an exact matching entry if present. */
        gm_native_hazard_entry_t *slot = NULL;
        for (uint32_t j = 0u; j < t->entry_count; ++j) {
            gm_native_hazard_entry_t *e = &t->entries[j];
            if (e->bo_id == a->bo_id && e->offset == a->offset && e->size == a->size) {
                slot = e;
                break;
            }
        }
        if (!slot) {
            if (t->entry_count >= GM_NATIVE_HAZARD_TABLE_CAP)
                gm_native_hazard_compact_stale(t);
            if (t->entry_count < GM_NATIVE_HAZARD_TABLE_CAP) {
                slot = &t->entries[t->entry_count++];
                memset(slot, 0, sizeof(*slot));
                slot->bo_id = a->bo_id;
                slot->offset = a->offset;
                slot->size = a->size;
            } else {
                /* Table saturated: fail closed conservatively so no hazard is ever missed. */
                if (is_read)
                    t->wild_read_gen = t->gen;
                if (is_write) {
                    t->wild_write_gen = t->gen;
                    t->indirect_saturated = true;
                }
                continue;
            }
        }
        if (is_read)
            slot->read_gen = t->gen;
        if (is_write) {
            slot->write_gen = t->gen;
            slot->indirect_write_gen = t->indirect_gen;
        }
    }
}

/* Combined check -> barrier-epoch advance -> record step with telemetry accounting. */
static inline gm_native_hazard_action_t gm_native_hazard_evaluate_and_record(
    gm_native_hazard_tracker_t *t,
    const gm_native_hazard_op_t *op) {
    if (!t || !op)
        return GM_NATIVE_HAZARD_NONE;
    t->ops_checked++;
    const gm_native_hazard_action_t action = gm_native_hazard_check(t, op);
    if (action == GM_NATIVE_HAZARD_NONE) {
        if (t->has_dispatched)
            t->barriers_elided++;
    } else {
        gm_native_hazard_on_barrier(t, action);
    }
    gm_native_hazard_record(t, op);
    return action;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_HAZARD_H */
