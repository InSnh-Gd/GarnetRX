// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMAppService privileged XPC LaunchDaemon (org.garnet.ctl-helper).
// Verifies peer code signatures from the XPC message audit token and enforces
// the root-owned allowlist before forwarding validated writes to type-0
// GarnetUserClient. Kernel SKU bounds and anti-brick guards remain authoritative.

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Security/Security.h>
#import <dispatch/dispatch.h>
#import <sys/stat.h>
#import <time.h>
#import <xpc/xpc.h>

#include "garnet_ctl_pure.h"

static garnet_ctl::RateLimiter gRateLimiter {};

static uint64_t now_monotonic_ns(void) {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static size_t load_allowlist(garnet_ctl::AllowlistEntry *out, size_t cap) {
    struct stat st {};
    if (lstat(garnet_ctl::kAllowlistPath, &st) != 0) return 0u;
    if (!garnet_ctl::allowlist_file_mode_safe(
            S_ISREG(st.st_mode), S_ISLNK(st.st_mode),
            static_cast<uint32_t>(st.st_uid), static_cast<uint32_t>(st.st_mode & 07777u))) {
        return 0u;
    }
    FILE *f = fopen(garnet_ctl::kAllowlistPath, "r");
    if (!f) return 0u;
    size_t count = 0u;
    char line[256];
    while (count < cap && fgets(line, sizeof(line), f) != nullptr) {
        if (garnet_ctl::parse_allowlist_line(line, strlen(line), &out[count])) {
            ++count;
        }
    }
    fclose(f);
    return count;
}

static bool verify_xpc_peer(xpc_object_t msg, bool requireBuiltInOnly) {
    SecCodeRef code = nullptr;
    if (SecCodeCreateWithXPCMessage(msg, kSecCSDefaultFlags, &code) != errSecSuccess || !code) {
        return false;
    }
    const bool sigOk = (SecCodeCheckValidity(code, kSecCSDefaultFlags, nullptr) == errSecSuccess);
    CFDictionaryRef info = nullptr;
    bool authorized = false;
    if (sigOk && SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) == errSecSuccess && info) {
        NSString *ident = (__bridge NSString *)CFDictionaryGetValue(info, kSecCodeInfoIdentifier);
        NSString *team  = (__bridge NSString *)CFDictionaryGetValue(info, kSecCodeInfoTeamIdentifier);
        const char *idStr   = ident ? ident.UTF8String : "";
        const char *teamStr = team ? team.UTF8String : "";
        if (requireBuiltInOnly) {
            authorized = garnet_ctl::peer_authorized(idStr, teamStr, true, nullptr, 0u);
        } else {
            garnet_ctl::AllowlistEntry entries[64] {};
            const size_t n = load_allowlist(entries, 64u);
            authorized = garnet_ctl::peer_authorized(idStr, teamStr, true, entries, n);
        }
        CFRelease(info);
    }
    CFRelease(code);
    return authorized;
}

static io_connect_t open_root_garnet(uint32_t gpuIndex) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("GarnetDriver"), &it) != KERN_SUCCESS) {
        return IO_OBJECT_NULL;
    }
    io_service_t svc = IO_OBJECT_NULL;
    uint32_t idx = 0u;
    io_service_t cur = IO_OBJECT_NULL;
    while ((cur = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        if (idx == gpuIndex) { svc = cur; break; }
        IOObjectRelease(cur);
        ++idx;
    }
    IOObjectRelease(it);
    if (svc == IO_OBJECT_NULL) return IO_OBJECT_NULL;

    io_connect_t conn = IO_OBJECT_NULL;
    const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &conn);
    IOObjectRelease(svc);
    return (kr == KERN_SUCCESS) ? conn : IO_OBJECT_NULL;
}

static void send_status_reply(xpc_object_t msg, garnet_ctl_status_t st) {
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    xpc_dictionary_set_int64(reply, "status", static_cast<int64_t>(st));
    xpc_connection_send_message(xpc_dictionary_get_remote_connection(msg), reply);
    xpc_release(reply);
}

static void handle_message(xpc_object_t msg) {
    if (xpc_dictionary_get_uint64(msg, "abi_major") != GARNET_CTL_ABI_MAJOR) {
        send_status_reply(msg, GARNET_CTL_ERR_ABI_MISMATCH);
        return;
    }
    const uint64_t opRaw = xpc_dictionary_get_uint64(msg, "op");
    if (!garnet_ctl::xpc_op_valid(static_cast<uint32_t>(opRaw))) {
        send_status_reply(msg, GARNET_CTL_ERR_INVALID_ARG);
        return;
    }
    const auto op = static_cast<garnet_ctl::XpcOp>(opRaw);
    const bool builtInOnly = (op == garnet_ctl::XpcOp::AllowlistUpdate);
    if (!verify_xpc_peer(msg, builtInOnly)) {
        send_status_reply(msg, GARNET_CTL_ERR_NOT_PRIVILEGED);
        return;
    }
    if (!gRateLimiter.allow(now_monotonic_ns())) {
        send_status_reply(msg, GARNET_CTL_ERR_RATE_LIMITED);
        return;
    }

    const uint32_t gpuIndex = static_cast<uint32_t>(xpc_dictionary_get_uint64(msg, "gpu_index"));
    if (op == garnet_ctl::XpcOp::OdV2Set) {
        size_t len = 0u;
        const void *buf = xpc_dictionary_get_data(msg, "payload", &len);
        if (!buf || len != sizeof(garnet_ctl_od_v2_request_t)) {
            send_status_reply(msg, GARNET_CTL_ERR_INVALID_ARG);
            return;
        }
        garnet_ctl_od_v2_request_t req {};
        memcpy(&req, buf, sizeof(req));
        RDNA4OdRequestV2 wire {};
        const garnet_ctl_status_t enc = garnet_ctl::encode_od_v2_wire(&req, &wire);
        if (enc != GARNET_CTL_OK) {
            send_status_reply(msg, enc);
            return;
        }
        io_connect_t conn = open_root_garnet(gpuIndex);
        if (conn == IO_OBJECT_NULL) {
            send_status_reply(msg, GARNET_CTL_ERR_NOT_FOUND);
            return;
        }
        RDNA4OdStateV2 outSt {};
        size_t outSz = sizeof(outSt);
        const kern_return_t kr = IOConnectCallStructMethod(
            conn, kGarnetUcOdV2Set, &wire, sizeof(wire), &outSt, &outSz);
        IOServiceClose(conn);
        send_status_reply(msg, (kr == KERN_SUCCESS) ? GARNET_CTL_OK
                               : (kr == kIOReturnNotPermitted ? GARNET_CTL_ERR_ROLLBACK_LOCKED : GARNET_CTL_ERR_IO));
        return;
    }

    if (op == garnet_ctl::XpcOp::HdrRefWhiteSet) {
        size_t len = 0u;
        const void *buf = xpc_dictionary_get_data(msg, "payload", &len);
        if (!buf || len != sizeof(garnet_ctl_hdr_request_t)) {
            send_status_reply(msg, GARNET_CTL_ERR_INVALID_ARG);
            return;
        }
        garnet_ctl_hdr_request_t req {};
        memcpy(&req, buf, sizeof(req));
        if (req.struct_size < sizeof(req)) {
            send_status_reply(msg, GARNET_CTL_ERR_ABI_MISMATCH);
            return;
        }
        RDNA4HdrRefWhiteRequest wire {};
        wire.version        = RDNA4_HDR_REFWHITE_ABI_VERSION;
        wire.display_index  = req.display_index;
        wire.ref_white_nits = req.ref_white_nits;
        wire.flags          = req.flags;
        io_connect_t conn = open_root_garnet(gpuIndex);
        if (conn == IO_OBJECT_NULL) {
            send_status_reply(msg, GARNET_CTL_ERR_NOT_FOUND);
            return;
        }
        RDNA4HdrRefWhiteState outSt {};
        size_t outSz = sizeof(outSt);
        const kern_return_t kr = IOConnectCallStructMethod(
            conn, kGarnetUcHdrRefWhiteSet, &wire, sizeof(wire), &outSt, &outSz);
        IOServiceClose(conn);
        send_status_reply(msg, (kr == KERN_SUCCESS) ? GARNET_CTL_OK : GARNET_CTL_ERR_IO);
        return;
    }

    send_status_reply(msg, GARNET_CTL_ERR_UNSUPPORTED);
}

int main(void) {
    dispatch_queue_t q = dispatch_queue_create("org.garnet.ctl-helper.queue", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create_mach_service(
        GARNET_CTL_MACH_SERVICE, q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) return 1;

    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_target_queue(peer, q);
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
                handle_message(event);
            }
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
    return 0;
}
