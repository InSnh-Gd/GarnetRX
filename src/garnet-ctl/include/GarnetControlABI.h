/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * GarnetControlABI.h: Versioned C ABI for libgarnetctl.
 * Unprivileged read APIs use the 'GRTM' read-only telemetry IOUserClient.
 * Privileged write APIs route through the SMAppService XPC helper daemon
 * (org.garnet.ctl-helper) after code-signature and allowlist verification.
 */

#ifndef GARNET_CONTROL_ABI_H
#define GARNET_CONTROL_ABI_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_CTL_ABI_MAJOR 1u
#define GARNET_CTL_ABI_MINOR 0u
#define GARNET_CTL_VF_ZONES  6u
#define GARNET_CTL_FAN_PTS   5u

#define GARNET_CTL_MACH_SERVICE "org.garnet.ctl-helper"
#define GARNET_CTL_PLIST_NAME   "org.garnet.ctl-helper.plist"

typedef enum garnet_ctl_status {
    GARNET_CTL_OK                  = 0,
    GARNET_CTL_ERR_INVALID_ARG     = -1,
    GARNET_CTL_ERR_ABI_MISMATCH    = -2,
    GARNET_CTL_ERR_NOT_FOUND       = -3,
    GARNET_CTL_ERR_NOT_PRIVILEGED  = -4,
    GARNET_CTL_ERR_UNSUPPORTED     = -5,
    GARNET_CTL_ERR_XPC_UNAVAILABLE = -6,
    GARNET_CTL_ERR_IO              = -7,
    GARNET_CTL_ERR_RATE_LIMITED    = -8,
    GARNET_CTL_ERR_ROLLBACK_LOCKED = -9,
} garnet_ctl_status_t;

typedef struct garnet_ctl_handle garnet_ctl_t;

typedef struct garnet_ctl_telemetry {
    uint32_t struct_size; /* caller sets to sizeof(garnet_ctl_telemetry_t) */
    uint32_t gfxclk_mhz;
    uint32_t socclk_mhz;
    uint32_t uclk_mhz;
    uint32_t fclk_mhz;
    uint32_t temp_edge_c;
    uint32_t temp_hotspot_c;
    uint32_t temp_mem_c;
    uint32_t socket_power_w;
    uint32_t board_power_w;
    uint32_t gfx_activity_pct;
    uint32_t mem_activity_pct;
    uint32_t fan_rpm;
    uint32_t fan_pwm_pct;
    uint32_t pcie_gen;
    uint32_t pcie_width;
    uint32_t values_plausible;
    uint32_t reserved;
} garnet_ctl_telemetry_t;

typedef struct garnet_ctl_vram_stats {
    uint32_t struct_size;
    uint32_t reserved;
    uint64_t total_bytes;
    uint64_t used_bytes;
    uint64_t free_bytes;
} garnet_ctl_vram_stats_t;

typedef struct garnet_ctl_od_v2_state {
    uint32_t struct_size;
    uint32_t caps_mask;
    uint32_t v2_flags_active;
    uint32_t fan_mode;
    uint32_t fan_rpm;
    uint32_t fan_pwm_pct;
    int16_t  ppt_offset_pct;
    int16_t  ppt_min_pct;
    int16_t  ppt_max_pct;
    int16_t  vf_offset_mv[GARNET_CTL_VF_ZONES];
    int16_t  vf_offset_min_mv;
    int16_t  vf_offset_max_mv;
    int16_t  gfxclk_foffset_mhz;
    int16_t  gfxclk_foffset_min_mhz;
    int16_t  gfxclk_foffset_max_mhz;
    uint16_t soft_min_mhz;
    uint16_t soft_max_mhz;
    uint16_t dpm_min_mhz;
    uint16_t dpm_max_mhz;
    uint8_t  busy_boost_enabled;
    uint8_t  busy_boost_active;
    uint8_t  zero_rpm_enable;
    uint8_t  zero_rpm_stop_temp_c;
    uint32_t rollback_state;
    uint32_t rollback_reason;
    uint32_t unclean_boot_count;
    uint32_t kill_switch;
} garnet_ctl_od_v2_state_t;

typedef struct garnet_ctl_od_v2_request {
    uint32_t struct_size;
    uint32_t op;            /* RDNA4_OD_OP_* */
    uint32_t v1_flags;      /* RDNA4_OD_FLAG_* */
    uint32_t v2_flags;      /* RDNA4_OD_V2_FLAG_* */
    uint8_t  curve_temp_c[GARNET_CTL_FAN_PTS];
    uint8_t  curve_pwm_pct[GARNET_CTL_FAN_PTS];
    uint8_t  zero_rpm_enable;
    uint8_t  zero_rpm_stop_temp_c;
    uint8_t  zero_rpm_hysteresis_c;
    uint8_t  busy_boost;
    int16_t  ppt_offset_pct;
    int16_t  vf_offset_mv[GARNET_CTL_VF_ZONES];
    int16_t  gfxclk_foffset_mhz;
    uint16_t soft_min_mhz;
    uint16_t soft_max_mhz;
    uint16_t reserved;
} garnet_ctl_od_v2_request_t;

typedef struct garnet_ctl_hdr_request {
    uint32_t struct_size;
    uint32_t display_index;
    uint32_t ref_white_nits;
    uint32_t flags;
} garnet_ctl_hdr_request_t;

void garnet_ctl_abi_version(uint32_t *out_major, uint32_t *out_minor);

garnet_ctl_status_t garnet_ctl_open(uint32_t gpu_index, garnet_ctl_t **out_handle);
void                garnet_ctl_close(garnet_ctl_t *handle);

/* Unprivileged read-only queries (via 'GRTM' UserClient). */
garnet_ctl_status_t garnet_ctl_read_telemetry(garnet_ctl_t *handle, garnet_ctl_telemetry_t *out);
garnet_ctl_status_t garnet_ctl_read_vram_stats(garnet_ctl_t *handle, garnet_ctl_vram_stats_t *out);
garnet_ctl_status_t garnet_ctl_read_od_v2(garnet_ctl_t *handle, garnet_ctl_od_v2_state_t *out);

/* Privileged control writes (via SMAppService XPC helper daemon). */
garnet_ctl_status_t garnet_ctl_set_od_v2(garnet_ctl_t *handle,
                                         const garnet_ctl_od_v2_request_t *req,
                                         garnet_ctl_od_v2_state_t *out_state);
garnet_ctl_status_t garnet_ctl_reset_od_stock(garnet_ctl_t *handle,
                                              garnet_ctl_od_v2_state_t *out_state);
garnet_ctl_status_t garnet_ctl_ack_od_rollback(garnet_ctl_t *handle,
                                               garnet_ctl_od_v2_state_t *out_state);
garnet_ctl_status_t garnet_ctl_set_hdr_refwhite(garnet_ctl_t *handle,
                                                const garnet_ctl_hdr_request_t *req);
garnet_ctl_status_t garnet_ctl_apply_profile(garnet_ctl_t *handle, const char *profile_name);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_CONTROL_ABI_H */
