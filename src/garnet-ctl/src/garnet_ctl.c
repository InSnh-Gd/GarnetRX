/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * libgarnetctl: C client library for unprivileged 'GRTM' telemetry reads and
 * SMAppService XPC privileged control writes.
 */

#include "../include/GarnetControlABI.h"
#include "../../garnet/src/GarnetUserClientABI.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <xpc/xpc.h>
#endif

struct garnet_ctl_handle {
    uint32_t gpu_index;
#ifdef __APPLE__
    io_connect_t ro_conn;
    xpc_connection_t xpc_conn;
#endif
};

void garnet_ctl_abi_version(uint32_t *out_major, uint32_t *out_minor) {
    if (out_major) *out_major = GARNET_CTL_ABI_MAJOR;
    if (out_minor) *out_minor = GARNET_CTL_ABI_MINOR;
}

garnet_ctl_status_t garnet_ctl_open(uint32_t gpu_index, garnet_ctl_t **out_handle) {
    if (!out_handle) return GARNET_CTL_ERR_INVALID_ARG;
    *out_handle = NULL;
#ifndef __APPLE__
    (void)gpu_index;
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    io_iterator_t it = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceGetMatchingServices(
        kIOMainPortDefault, IOServiceMatching("GarnetDriver"), &it);
    if (kr != KERN_SUCCESS) return GARNET_CTL_ERR_NOT_FOUND;

    io_service_t svc = IO_OBJECT_NULL;
    uint32_t idx = 0u;
    io_service_t cur = IO_OBJECT_NULL;
    while ((cur = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        if (idx == gpu_index) {
            svc = cur;
            break;
        }
        IOObjectRelease(cur);
        ++idx;
    }
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) return GARNET_CTL_ERR_NOT_FOUND;

    io_connect_t conn = IO_OBJECT_NULL;
    kr = IOServiceOpen(svc, mach_task_self(), RDNA4_UC_TYPE_TELEMETRY, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        return GARNET_CTL_ERR_IO;
    }

    garnet_ctl_t *h = (garnet_ctl_t *)calloc(1u, sizeof(*h));
    if (!h) {
        IOServiceClose(conn);
        return GARNET_CTL_ERR_IO;
    }
    h->gpu_index = gpu_index;
    h->ro_conn = conn;
    *out_handle = h;
    return GARNET_CTL_OK;
#endif
}

void garnet_ctl_close(garnet_ctl_t *handle) {
    if (!handle) return;
#ifdef __APPLE__
    if (handle->xpc_conn) {
        xpc_connection_cancel(handle->xpc_conn);
        xpc_release(handle->xpc_conn);
        handle->xpc_conn = NULL;
    }
    if (handle->ro_conn != IO_OBJECT_NULL) {
        IOServiceClose(handle->ro_conn);
        handle->ro_conn = IO_OBJECT_NULL;
    }
#endif
    free(handle);
}

garnet_ctl_status_t garnet_ctl_read_telemetry(garnet_ctl_t *handle, garnet_ctl_telemetry_t *out) {
    if (!handle || !out) return GARNET_CTL_ERR_INVALID_ARG;
    if (out->struct_size < sizeof(*out)) return GARNET_CTL_ERR_ABI_MISMATCH;
#ifndef __APPLE__
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    struct RDNA4Metrics m;
    memset(&m, 0, sizeof(m));
    size_t outSize = sizeof(m);
    kern_return_t kr = IOConnectCallStructMethod(
        handle->ro_conn, kGarnetUcGetTelemetry, NULL, 0u, &m, &outSize);
    if (kr != KERN_SUCCESS || outSize < sizeof(m)) return GARNET_CTL_ERR_IO;

    const uint32_t sz = out->struct_size;
    memset(out, 0, sz);
    out->struct_size      = sz;
    out->gfxclk_mhz       = m.gfxclk_mhz;
    out->socclk_mhz       = m.socclk_mhz;
    out->uclk_mhz         = m.uclk_mhz;
    out->fclk_mhz         = m.fclk_mhz;
    out->temp_edge_c      = m.temp_edge_c;
    out->temp_hotspot_c   = m.temp_hotspot_c;
    out->temp_mem_c       = m.temp_mem_c;
    out->socket_power_w   = m.socket_power_w;
    out->board_power_w    = m.board_power_w;
    out->gfx_activity_pct = m.gfx_activity_pct;
    out->mem_activity_pct = m.mem_activity_pct;
    out->fan_rpm          = m.fan_rpm;
    out->fan_pwm_pct      = m.fan_pwm_pct;
    out->pcie_gen         = m.pcie_gen;
    out->pcie_width       = m.pcie_width;
    out->values_plausible = m.values_plausible;
    return GARNET_CTL_OK;
#endif
}

garnet_ctl_status_t garnet_ctl_read_vram_stats(garnet_ctl_t *handle, garnet_ctl_vram_stats_t *out) {
    if (!handle || !out) return GARNET_CTL_ERR_INVALID_ARG;
    if (out->struct_size < sizeof(*out)) return GARNET_CTL_ERR_ABI_MISMATCH;
#ifndef __APPLE__
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    uint64_t scalars[RDNA4_VRAM_STATS_SCALARS] = {0};
    uint32_t cnt = RDNA4_VRAM_STATS_SCALARS;
    kern_return_t kr = IOConnectCallScalarMethod(
        handle->ro_conn, kGarnetUcGetVramStats, NULL, 0u, scalars, &cnt);
    if (kr != KERN_SUCCESS || cnt < RDNA4_VRAM_STATS_SCALARS) return GARNET_CTL_ERR_IO;
    const uint32_t sz = out->struct_size;
    memset(out, 0, sz);
    out->struct_size = sz;
    /* Used covers driver reservations too, so that used + free is always the total. */
    out->total_bytes = scalars[0];
    const uint64_t raw_free = (scalars[5] > UINT64_MAX - scalars[3])
        ? UINT64_MAX
        : (scalars[3] + scalars[5]);
    out->free_bytes  = raw_free > out->total_bytes ? out->total_bytes : raw_free;
    out->used_bytes  = out->total_bytes - out->free_bytes;
    return GARNET_CTL_OK;
#endif
}

garnet_ctl_status_t garnet_ctl_read_od_v2(garnet_ctl_t *handle, garnet_ctl_od_v2_state_t *out) {
    if (!handle || !out) return GARNET_CTL_ERR_INVALID_ARG;
    if (out->struct_size < sizeof(*out)) return GARNET_CTL_ERR_ABI_MISMATCH;
#ifndef __APPLE__
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    struct RDNA4OdStateV2 st;
    memset(&st, 0, sizeof(st));
    size_t outSize = sizeof(st);
    kern_return_t kr = IOConnectCallStructMethod(
        handle->ro_conn, kGarnetUcOdV2Get, NULL, 0u, &st, &outSize);
    if (kr != KERN_SUCCESS || outSize < sizeof(st)) return GARNET_CTL_ERR_IO;

    const uint32_t sz = out->struct_size;
    memset(out, 0, sz);
    out->struct_size            = sz;
    out->caps_mask              = st.base.caps_mask | st.v2_caps;
    out->v2_flags_active        = st.v2_flags_active;
    out->fan_mode               = st.base.fan_mode;
    out->fan_rpm                = st.base.fan_rpm;
    out->fan_pwm_pct            = st.base.fan_pwm_pct;
    out->ppt_offset_pct         = st.base.ppt_offset_pct;
    out->ppt_min_pct            = st.base.ppt_min_pct;
    out->ppt_max_pct            = st.base.ppt_max_pct;
    for (uint32_t i = 0u; i < GARNET_CTL_VF_ZONES; ++i) out->vf_offset_mv[i] = st.vf_offset_mv[i];
    out->vf_offset_min_mv       = st.vf_offset_min_mv;
    out->vf_offset_max_mv       = st.vf_offset_max_mv;
    out->gfxclk_foffset_mhz     = st.gfxclk_foffset_mhz;
    out->gfxclk_foffset_min_mhz = st.gfxclk_foffset_min_mhz;
    out->gfxclk_foffset_max_mhz = st.gfxclk_foffset_max_mhz;
    out->soft_min_mhz           = st.soft_min_mhz;
    out->soft_max_mhz           = st.soft_max_mhz;
    out->dpm_min_mhz            = st.dpm_min_mhz;
    out->dpm_max_mhz            = st.dpm_max_mhz;
    out->busy_boost_enabled     = st.busy_boost_enabled;
    out->busy_boost_active      = st.busy_boost_active;
    out->zero_rpm_enable        = st.base.zero_rpm_enable;
    out->zero_rpm_stop_temp_c   = st.base.zero_rpm_stop_temp_c;
    out->rollback_state         = st.rollback_state;
    out->rollback_reason        = st.rollback_reason;
    out->unclean_boot_count     = st.unclean_boot_count;
    out->kill_switch            = st.kill_switch;
    return GARNET_CTL_OK;
#endif
}

#ifdef __APPLE__
static xpc_connection_t ensure_xpc(garnet_ctl_t *h) {
    if (h->xpc_conn) return h->xpc_conn;
    xpc_connection_t c = xpc_connection_create_mach_service(
        GARNET_CTL_MACH_SERVICE, NULL, XPC_CONNECTION_MACH_SERVICE_PRIVILEGED);
    if (!c) return NULL;
    xpc_connection_set_event_handler(c, ^(xpc_object_t ev) { (void)ev; });
    xpc_connection_resume(c);
    h->xpc_conn = c;
    return c;
}
#endif

garnet_ctl_status_t garnet_ctl_set_od_v2(garnet_ctl_t *handle,
                                         const garnet_ctl_od_v2_request_t *req,
                                         garnet_ctl_od_v2_state_t *out_state) {
    if (!handle || !req) return GARNET_CTL_ERR_INVALID_ARG;
    if (req->struct_size < sizeof(*req)) return GARNET_CTL_ERR_ABI_MISMATCH;
#ifndef __APPLE__
    (void)out_state;
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    xpc_connection_t c = ensure_xpc(handle);
    if (!c) return GARNET_CTL_ERR_XPC_UNAVAILABLE;

    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", 1u);
    xpc_dictionary_set_uint64(msg, "abi_major", GARNET_CTL_ABI_MAJOR);
    xpc_dictionary_set_uint64(msg, "gpu_index", handle->gpu_index);
    xpc_dictionary_set_data(msg, "payload", req, sizeof(*req));

    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(c, msg);
    xpc_release(msg);
    if (!reply || xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        if (reply) xpc_release(reply);
        return GARNET_CTL_ERR_XPC_UNAVAILABLE;
    }
    const int64_t rc = xpc_dictionary_get_int64(reply, "status");
    xpc_release(reply);
    if (rc == GARNET_CTL_OK && out_state) {
        (void)garnet_ctl_read_od_v2(handle, out_state);
    }
    return (garnet_ctl_status_t)rc;
#endif
}

garnet_ctl_status_t garnet_ctl_reset_od_stock(garnet_ctl_t *handle,
                                              garnet_ctl_od_v2_state_t *out_state) {
    garnet_ctl_od_v2_request_t req;
    memset(&req, 0, sizeof(req));
    req.struct_size = sizeof(req);
    req.op = RDNA4_OD_OP_RESET_STOCK;
    return garnet_ctl_set_od_v2(handle, &req, out_state);
}

garnet_ctl_status_t garnet_ctl_ack_od_rollback(garnet_ctl_t *handle,
                                               garnet_ctl_od_v2_state_t *out_state) {
    garnet_ctl_od_v2_request_t req;
    memset(&req, 0, sizeof(req));
    req.struct_size = sizeof(req);
    req.op = RDNA4_OD_OP_SET_V2;
    req.v2_flags = RDNA4_OD_V2_FLAG_ACK_ROLLBACK;
    return garnet_ctl_set_od_v2(handle, &req, out_state);
}

garnet_ctl_status_t garnet_ctl_set_hdr_refwhite(garnet_ctl_t *handle,
                                                const garnet_ctl_hdr_request_t *req) {
    if (!handle || !req) return GARNET_CTL_ERR_INVALID_ARG;
    if (req->struct_size < sizeof(*req)) return GARNET_CTL_ERR_ABI_MISMATCH;
#ifndef __APPLE__
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    xpc_connection_t c = ensure_xpc(handle);
    if (!c) return GARNET_CTL_ERR_XPC_UNAVAILABLE;

    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", 3u);
    xpc_dictionary_set_uint64(msg, "abi_major", GARNET_CTL_ABI_MAJOR);
    xpc_dictionary_set_uint64(msg, "gpu_index", handle->gpu_index);
    xpc_dictionary_set_data(msg, "payload", req, sizeof(*req));

    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(c, msg);
    xpc_release(msg);
    if (!reply || xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        if (reply) xpc_release(reply);
        return GARNET_CTL_ERR_XPC_UNAVAILABLE;
    }
    const int64_t rc = xpc_dictionary_get_int64(reply, "status");
    xpc_release(reply);
    return (garnet_ctl_status_t)rc;
#endif
}

garnet_ctl_status_t garnet_ctl_apply_profile(garnet_ctl_t *handle, const char *profile_name) {
    if (!handle || !profile_name || profile_name[0] == '\0') return GARNET_CTL_ERR_INVALID_ARG;
#ifndef __APPLE__
    return GARNET_CTL_ERR_UNSUPPORTED;
#else
    xpc_connection_t c = ensure_xpc(handle);
    if (!c) return GARNET_CTL_ERR_XPC_UNAVAILABLE;

    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(msg, "op", 4u);
    xpc_dictionary_set_uint64(msg, "abi_major", GARNET_CTL_ABI_MAJOR);
    xpc_dictionary_set_uint64(msg, "gpu_index", handle->gpu_index);
    xpc_dictionary_set_string(msg, "profile", profile_name);

    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(c, msg);
    xpc_release(msg);
    if (!reply || xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        if (reply) xpc_release(reply);
        return GARNET_CTL_ERR_XPC_UNAVAILABLE;
    }
    const int64_t rc = xpc_dictionary_get_int64(reply, "status");
    xpc_release(reply);
    return (garnet_ctl_status_t)rc;
#endif
}
