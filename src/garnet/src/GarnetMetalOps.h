/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Versioned, append-only accelerator operations table shared between
 * Garnet.kext (hardware owner) and GarnetAccel.kext (IOAccelerator shell).
 * Byte-identical copies live in src/garnet/src/GarnetMetalOps.h and
 * src/garnet-accel/src/GarnetMetalOps.h.
 *
 * Discovery: GarnetAccel queries the sibling GarnetDriver on the same
 * IOPCIDevice via callPlatformFunction(GARNET_METAL_FN_SYMBOL, false, &ops,
 * 0, 0, 0), receiving a pointer to a static const struct GarnetMetalOps table.
 */
#ifndef GARNET_METAL_OPS_H
#define GARNET_METAL_OPS_H

#include <stdint.h>

/* ---- Lookup symbols, ABI version, magic, and capability flags ---- */
#define GARNET_METAL_FN_SYMBOL       "garnet.metal.ops"
#define GARNET_METAL_DRIVER_CATEGORY "GarnetDriver"
#define GARNET_METAL_LINK_PROPERTY   "Garnet,AccelLink"
#define GARNET_METAL_ABI             8u
#define GARNET_METAL_UC_GARNETN      0x47524E54u /* 'GRNT' */
#define GARNET_METAL_ABI_MIN         1u
#define GARNET_METAL_OPS_MAGIC       0x4F4E5247u /* 'GRNO' */

#define GARNET_METAL_F_SOFTWARE_ONLY (1u << 0)

#define GARNET_CAP_VHOOK             (1ull << 0)
#define GARNET_CAP_NATIVE_OPEN       (1ull << 1)
#define GARNET_CAP_PRE_REGISTER      (1ull << 2)
#define GARNET_CAP_TELEMETRY         (1ull << 3)
#define GARNET_CAP_TELEMETRY_V2      (1ull << 4)
#define GARNET_CAP_TELEMETRY_V3      (1ull << 5)
#define GARNET_CAP_IOACCEL_RES       (1ull << 6)
#define GARNET_CAP_ACCEL_LIFECYCLE   (1ull << 7)

/* ---- Telemetry v1 and v2 validity masks ---- */
#define GARNET_TELEM_TEMP            (1u << 0)
#define GARNET_TELEM_FAN             (1u << 1)

#define GARNET_TELEM2_DEVICE_UTIL    (1u << 0)
#define GARNET_TELEM2_GPU_ACTIVITY   (1u << 1)
#define GARNET_TELEM2_CORE_CLOCK     (1u << 2)
#define GARNET_TELEM2_MEM_CLOCK      (1u << 3)
#define GARNET_TELEM2_TEMP           (1u << 4)
#define GARNET_TELEM2_TOTAL_POWER    (1u << 5)
#define GARNET_TELEM2_FAN_RPM        (1u << 6)
#define GARNET_TELEM2_FAN_PCT        (1u << 7)
#define GARNET_TELEM2_VRAM_USED      (1u << 8)
#define GARNET_TELEM2_VRAM_FREE      (1u << 9)
#define GARNET_TELEM2_SYS_USED       (1u << 10)

/* ---- Submitter teardown flags (ABI 6) ---- */
#define GARNET_SUBMITTER_CLOSE_SESSION 0u
#define GARNET_SUBMITTER_CLOSE_RELEASE 1u

struct GarnetTelemetryV2 {
    uint32_t valid_mask;
    uint32_t device_util_pct;
    uint32_t gpu_activity_pct;
    uint32_t core_clock_mhz;
    uint32_t mem_clock_mhz;
    int32_t  temp_c;
    uint32_t total_power_w;
    uint32_t fan_rpm;
    uint32_t fan_pct;
    uint32_t reserved0;
    uint64_t vram_used_bytes;
    uint64_t vram_free_bytes;
    uint64_t sys_used_bytes;
};

/* ---- Telemetry v3 validity masks and extended sensor snapshot (ABI 7) ---- */
#define GARNET_TELEM3_HOTSPOT_TEMP      (1u << 0)
#define GARNET_TELEM3_VRAM_TEMP         (1u << 1)
#define GARNET_TELEM3_VR_TEMP           (1u << 2)
#define GARNET_TELEM3_SOCKET_POWER      (1u << 3)
#define GARNET_TELEM3_VCN_ACTIVITY      (1u << 4)
#define GARNET_TELEM3_UCLK_ACTIVITY     (1u << 5)
#define GARNET_TELEM3_FCLK              (1u << 6)
#define GARNET_TELEM3_SOCCLK            (1u << 7)
#define GARNET_TELEM3_DCLK              (1u << 8)
#define GARNET_TELEM3_VCLK              (1u << 9)
#define GARNET_TELEM3_PCIE_LINK         (1u << 10)
#define GARNET_TELEM3_VRAM_LARGEST_FREE (1u << 11)
#define GARNET_TELEM3_GFX_VOLTAGE       (1u << 12)
#define GARNET_TELEM3_GFX_CURRENT       (1u << 13)

struct GarnetTelemetryV3 {
    uint32_t valid_mask;
    int32_t  hotspot_temp_c;
    int32_t  vram_temp_c;
    int32_t  vr_temp_c;
    uint32_t socket_power_w;
    uint32_t vcn_activity_pct;
    uint32_t uclk_activity_pct;
    uint32_t fclk_mhz;
    uint32_t socclk_mhz;
    uint32_t dclk_mhz;
    uint32_t vclk_mhz;
    uint32_t pcie_gen;
    uint32_t pcie_width;
    uint32_t gfx_voltage_mv;
    uint64_t vram_largest_free_bytes;
    uint64_t slab_free_bytes;
    uint32_t gfx_current_ma;
    uint32_t reserved1;
};

/* ---- Driver allocation accounting, purgeable, restart & VRR types (ABI 8) ---- */
#define GARNET_RESTART_RING_GFX      0u
#define GARNET_RESTART_RING_KCQ      1u
#define GARNET_RESTART_RING_LATCH    2u

#define GARNET_PURGE_NONVOLATILE     0u
#define GARNET_PURGE_VOLATILE        1u
#define GARNET_PURGE_EMPTY           2u
#define GARNET_PURGE_KEEP_CURRENT    3u

#define GARNET_LIFECYCLE_WILL_SLEEP    1u
#define GARNET_LIFECYCLE_DID_WAKE      2u
#define GARNET_LIFECYCLE_MODE_WILL_CHG 3u
#define GARNET_LIFECYCLE_MODE_DID_CHG  4u

#define GARNET_VRR_STAMP_VERSION       1u
#define GARNET_VRR_FLAG_SUPPORTED      (1u << 0)
#define GARNET_VRR_FLAG_OS_ENABLED     (1u << 1)
#define GARNET_VRR_FLAG_ACTIVE         (1u << 2)
#define GARNET_VRR_FLAG_VBL_ARMED      (1u << 3)

typedef void (*GarnetGpuRestartCallback)(void *cb_ctx, uint32_t ring_kind,
                                         uint32_t guilty_pid, const char *reason);

struct GarnetAllocEntry {
    int32_t  pid;
    uint32_t bo_count;
    uint64_t vram_bytes;
    uint64_t gtt_bytes;
    uint64_t shared_bytes;
};

struct GarnetAllocSummary {
    uint64_t driver_vram_bytes;
    uint64_t driver_gtt_bytes;
    uint64_t total_vram_bytes;
    uint64_t total_gtt_bytes;
    uint32_t pid_count;
    uint32_t overflow_count;
};

struct GarnetVrrStampSnapshot {
    uint32_t version;
    uint32_t active_otg;
    uint32_t flags;
    uint32_t min_hz;
    uint32_t max_hz;
    uint32_t nominal_hz;
    uint32_t vbl_period_us;
    uint32_t reserved0;
    uint64_t vbl_count;
    uint64_t last_vbl_ns;
    uint64_t mode_generation;
};

/* ---- Accelerator factory mask, hook classes, MM ops, and trace IDs ---- */
#define GARNET_FACT_SYSMEMORY  (1u << 0)
#define GARNET_FACT_MEMORYMAP  (1u << 1)
#define GARNET_FACT_VIDMEMORY  (1u << 2)
#define GARNET_FACT_RESOURCE   (1u << 3)
#define GARNET_FACT_CTX2D      (1u << 4)
#define GARNET_FACT_SHAREDUC   (1u << 5)
#define GARNET_FACT_CMDQUEUE   (1u << 6)
#define GARNET_FACT_ALL        0x7fu

#define GARNET_VC_EVENTMACHINE 1u
#define GARNET_VC_SHAREDUC     2u
#define GARNET_VC_CMDQUEUE     3u
#define GARNET_VC_VIDMEMORY    4u
#define GARNET_VC_RESOURCE     5u
#define GARNET_VC_CTX2D        6u
#define GARNET_VC_DISPLAYPIPE  7u

#define GARNET_MM_COMMIT       0u
#define GARNET_MM_RELEASE      1u
#define GARNET_MM_UPDATE       2u
#define GARNET_MM_FREE         3u

#define GARNET_TR_PROBE_OK     1u
#define GARNET_TR_DEVICE_OPEN  2u
#define GARNET_TR_DEVICE_CLOSE 3u
#define GARNET_TR_POPULATE     4u
#define GARNET_TR_STAMP        5u
#define GARNET_TR_EM_INIT      6u
#define GARNET_TR_TASK         7u
#define GARNET_TR_FACTORY      8u
#define GARNET_TR_DISPLAY      9u
#define GARNET_TR_STARTED      10u
#define GARNET_TR_MM           11u
#define GARNET_TR_STUB         12u
#define GARNET_TR_DISPPIPE     13u
#define GARNET_TR_DM_START     14u
#define GARNET_TR_NATIVE_OPEN  15u
#define GARNET_TR_PRE_REGISTER 16u

#define GARNET_DISP_F_ON       (1u << 0)

/* ---- Append-only accelerator operations table (ABI 1..8) ---- */
struct GarnetMetalOps {
    uint32_t magic;
    uint32_t abi;
    uint32_t size;
    uint32_t kext_build;
    uint32_t flags;
    uint32_t reserved0;
    /* Required ABI 1 lifecycle and stamp callbacks */
    void *(*device_open)(void *accel, void *provider);
    void  (*device_close)(void *ctx);
    int   (*populate_config)(uint8_t *cfg, uint32_t bytes);
    void *(*stamp_memory)(void *ctx, uint32_t *n);
    volatile uint32_t *(*stamp_va)(void *ctx);
    int   (*task_window)(void *ctx, uint32_t kind, uint64_t *size, uint64_t *reserve);
    /* Optional ABI 1 hooks */
    uint32_t (*factory_mask)(void *ctx);
    int   (*mm_hook)(void *ctx, uint32_t op, void *obj);
    void  (*trace)(uint32_t event, uint64_t a, uint64_t b);
    int   (*vhook)(void *ctx, uint32_t cls, uint32_t slot, void *self,
                   const uint64_t *args, uint32_t nargs, uint64_t *ret);
    uint64_t caps;
    uint64_t reserved1;
    /* ABI 2: display pipe dispatch */
    uint32_t disp_flags;
    uint32_t reserved2;
    int   (*disp_hook)(void *ctx, uint32_t cls, uint32_t slot, void *self,
                       const uint64_t *args, uint32_t nargs, uint64_t *ret);
    void *(*pci_device)(void *ctx);
    /* ABI 3: sandboxed 'GRNT' user-client bridge */
    int32_t (*native_open)(void *ctx, void *accel, void *task,
                           void *security_id, uint32_t type, void **handler);
    /* ABI 4: pre-registration hardware gate */
    int32_t (*pre_register)(void *ctx, void *accel);
    /* ABI 5: lockless rate-limited thermal telemetry */
    int32_t (*get_telemetry)(void *ctx, int32_t *temp_c, uint32_t *fan_rpm, uint32_t *valid_mask);
    /* ABI 6: full telemetry snapshot and IOAccelSubmitter2 delegation */
    int32_t (*get_telemetry_v2)(void *ctx, struct GarnetTelemetryV2 *out);
    int32_t (*get_client_gpu_time)(void *ctx, void *token,
                                   uint64_t *last_submitted_abs_time,
                                   uint64_t *accumulated_gpu_time_ns);
    int32_t (*submitter_open)(void *ctx, void *accel, void *task, void *security_id,
                              uint32_t type, void *user_client, void **token_out);
    void    (*submitter_close)(void *ctx, void *token, uint32_t flags);
    int32_t (*submitter_external_method)(void *ctx, void *token, uint32_t selector,
                                         void *args, void *dispatch, void *target, void *reference);
    int32_t (*submitter_client_memory)(void *ctx, void *token, uint32_t type,
                                       uint32_t *options, void **memory_out);
    /* ABI 7: extended SMU sensor telemetry and largest contiguous VRAM free block */
    int32_t (*get_telemetry_v3)(void *ctx, struct GarnetTelemetryV3 *out);
    /* ABI 8: GPU restart reporting, allocation accounting, purgeable, triage/VRR, lifecycle */
    void    (*set_gpu_restart_callback)(void *ctx, GarnetGpuRestartCallback cb, void *cb_ctx);
    int32_t (*describe_allocations)(void *ctx, struct GarnetAllocEntry *entries,
                                    uint32_t max_entries, uint32_t *out_count,
                                    struct GarnetAllocSummary *out_summary);
    int32_t (*set_resource_purgeable)(void *ctx, void *res_self, uint32_t requested_state,
                                      uint32_t *out_old_state);
    int32_t (*get_display_triage)(void *ctx, void *pipe, char *out_text,
                                  uint32_t out_cap, uint32_t *out_len);
    int32_t (*get_vrr_stamp_info)(void *ctx, void *pipe, struct GarnetVrrStampSnapshot *out_info);
    void    (*notify_lifecycle)(void *ctx, uint32_t event, uint64_t arg0, uint64_t arg1);
    int32_t (*submit_swap_copy)(void *ctx, void *accel, void *event, void *src_res, void *dst_res);
};

#define GARNET_METAL_OPS_MIN 120u
#define GARNET_METAL_OPS_V2  144u
#define GARNET_METAL_OPS_V3  152u
#define GARNET_METAL_OPS_V4  160u
#define GARNET_METAL_OPS_V5  168u
#define GARNET_METAL_OPS_V6  216u
#define GARNET_METAL_OPS_V7  224u
#define GARNET_METAL_OPS_V8  280u

#ifdef __cplusplus
#define GARNET_METAL_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GARNET_METAL_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

GARNET_METAL_STATIC_ASSERT(sizeof(struct GarnetTelemetryV2) == 64u, "GarnetTelemetryV2 size");
GARNET_METAL_STATIC_ASSERT(sizeof(struct GarnetTelemetryV3) == 80u, "GarnetTelemetryV3 size");
GARNET_METAL_STATIC_ASSERT(sizeof(struct GarnetAllocEntry) == 32u, "GarnetAllocEntry size");
GARNET_METAL_STATIC_ASSERT(sizeof(struct GarnetAllocSummary) == 40u, "GarnetAllocSummary size");
GARNET_METAL_STATIC_ASSERT(sizeof(struct GarnetVrrStampSnapshot) == 56u, "GarnetVrrStampSnapshot size");
GARNET_METAL_STATIC_ASSERT(sizeof(struct GarnetMetalOps) == GARNET_METAL_OPS_V8, "GarnetMetalOps ABI 8 size");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, disp_flags) == GARNET_METAL_OPS_MIN, "ABI 2 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, native_open) == GARNET_METAL_OPS_V2, "ABI 3 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, pre_register) == GARNET_METAL_OPS_V3, "ABI 4 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, get_telemetry) == GARNET_METAL_OPS_V4, "ABI 5 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, get_telemetry_v2) == GARNET_METAL_OPS_V5, "ABI 6 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, get_client_gpu_time) == 176u, "get_client_gpu_time offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, submitter_open) == 184u, "submitter_open offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, submitter_close) == 192u, "submitter_close offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, submitter_external_method) == 200u, "submitter_external_method offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, submitter_client_memory) == 208u, "submitter_client_memory offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, get_telemetry_v3) == GARNET_METAL_OPS_V6, "ABI 7 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, set_gpu_restart_callback) == GARNET_METAL_OPS_V7, "ABI 8 offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, describe_allocations) == 232u, "describe_allocations offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, set_resource_purgeable) == 240u, "set_resource_purgeable offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, get_display_triage) == 248u, "get_display_triage offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, get_vrr_stamp_info) == 256u, "get_vrr_stamp_info offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, notify_lifecycle) == 264u, "notify_lifecycle offset");
GARNET_METAL_STATIC_ASSERT(__builtin_offsetof(struct GarnetMetalOps, submit_swap_copy) == 272u, "submit_swap_copy offset");

#endif /* GARNET_METAL_OPS_H */
