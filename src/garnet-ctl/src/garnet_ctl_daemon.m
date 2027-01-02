// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMAppService privileged XPC LaunchDaemon (org.garnet.ctl-helper).
// Verifies peer code signatures from the XPC message audit token and enforces
// root-CA / install-path trust plus the root-owned allowlist before forwarding
// validated writes to type-0 GarnetUserClient.

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Security/Security.h>
#import <dispatch/dispatch.h>
#import <fcntl.h>
#import <sys/stat.h>
#import <time.h>
#import <unistd.h>
#import <xpc/xpc.h>

#include "garnet_ctl_pure.h"

static garnet_ctl::RateLimiter gRateLimiter {};

static uint64_t now_monotonic_ns(void) {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static bool read_root_owned_config_file(const char *path, char *outBuf, size_t cap, size_t *outLen) {
    if (!path || !outBuf || cap < 2u || !outLen) return false;
    *outLen = 0u;
    struct stat lst {};
    if (lstat(path, &lst) != 0) return false;
    if (!garnet_ctl::allowlist_file_mode_safe(
            S_ISREG(lst.st_mode), S_ISLNK(lst.st_mode),
            static_cast<uint32_t>(lst.st_uid), static_cast<uint32_t>(lst.st_mode & 07777u))) {
        return false;
    }
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat fst {};
    if (fstat(fd, &fst) != 0 ||
        fst.st_dev != lst.st_dev || fst.st_ino != lst.st_ino ||
        !garnet_ctl::allowlist_file_mode_safe(
            S_ISREG(fst.st_mode), false,
            static_cast<uint32_t>(fst.st_uid), static_cast<uint32_t>(fst.st_mode & 07777u)) ||
        fst.st_size < 0 || static_cast<size_t>(fst.st_size) >= cap) {
        close(fd);
        return false;
    }
    size_t total = 0u;
    const size_t want = static_cast<size_t>(fst.st_size);
    while (total < want) {
        const ssize_t n = read(fd, outBuf + total, want - total);
        if (n <= 0) {
            close(fd);
            return false;
        }
        total += static_cast<size_t>(n);
    }
    close(fd);
    outBuf[total] = '\0';
    *outLen = total;
    return true;
}

static size_t load_allowlist(garnet_ctl::AllowlistEntry *out, size_t cap) {
    char buf[16384];
    size_t len = 0u;
    if (!read_root_owned_config_file(garnet_ctl::kAllowlistPath, buf, sizeof(buf), &len)) {
        return 0u;
    }
    size_t count = 0u;
    size_t pos = 0u;
    while (count < cap && pos < len) {
        size_t start = pos;
        while (pos < len && buf[pos] != '\n') ++pos;
        if (pos < len && buf[pos] == '\n') ++pos;
        if (garnet_ctl::parse_allowlist_line(buf + start, pos - start, &out[count])) {
            ++count;
        }
    }
    return count;
}

static void extract_code_trust(CFDictionaryRef info,
                               bool *outIsAdhoc,
                               NSData **outRootDer,
                               NSString **outResolvedPath) {
    if (outIsAdhoc) *outIsAdhoc = false;
    if (outRootDer) *outRootDer = nil;
    if (outResolvedPath) *outResolvedPath = nil;
    if (!info) return;

    NSNumber *flagsNum = (__bridge NSNumber *)CFDictionaryGetValue(info, kSecCodeInfoFlags);
    if (outIsAdhoc && flagsNum) {
        *outIsAdhoc = ((flagsNum.unsignedIntValue & kSecCodeSignatureAdhoc) != 0u);
    }
    NSArray *certs = (__bridge NSArray *)CFDictionaryGetValue(info, kSecCodeInfoCertificates);
    if (outRootDer && certs.count > 0) {
        SecCertificateRef rootCert = (__bridge SecCertificateRef)certs.lastObject;
        if (rootCert) {
            CFDataRef der = SecCertificateCopyData(rootCert);
            if (der) {
                *outRootDer = CFBridgingRelease(der);
            }
        }
    }
    NSURL *execURL = (__bridge NSURL *)CFDictionaryGetValue(info, kSecCodeInfoMainExecutable);
    if (outResolvedPath && execURL.path.length > 0) {
        *outResolvedPath = [execURL.path stringByResolvingSymlinksInPath];
    }
}

static bool verify_builtin_peer_trust(CFDictionaryRef peerInfo) {
    bool peerAdhoc = false;
    NSData *peerRootDer = nil;
    NSString *peerPath = nil;
    extract_code_trust(peerInfo, &peerAdhoc, &peerRootDer, &peerPath);
    const bool trustedPath =
        (peerPath != nil) &&
        ([peerPath hasPrefix:@"/Applications/Garnet.app/"] ||
         [peerPath hasPrefix:@"/Library/Application Support/Garnet/native/"]);

    SecCodeRef selfCode = nullptr;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &selfCode) != errSecSuccess || !selfCode) {
        return false;
    }
    CFDictionaryRef selfInfo = nullptr;
    bool daemonAdhoc = true;
    NSData *daemonRootDer = nil;
    if (SecCodeCopySigningInformation(selfCode, kSecCSSigningInformation, &selfInfo) == errSecSuccess && selfInfo) {
        extract_code_trust(selfInfo, &daemonAdhoc, &daemonRootDer, nullptr);
        CFRelease(selfInfo);
    }
    CFRelease(selfCode);

    const bool daemonHasRootCert = (!daemonAdhoc && daemonRootDer.length > 0);
    return garnet_ctl::builtin_peer_trust_matches(
        daemonHasRootCert,
        static_cast<const uint8_t *>(daemonRootDer.bytes), daemonRootDer.length,
        peerAdhoc,
        static_cast<const uint8_t *>(peerRootDer.bytes), peerRootDer.length,
        trustedPath);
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
        const bool builtinTrustOk = garnet_ctl::is_builtin_signing_id(idStr)
            ? verify_builtin_peer_trust(info)
            : false;
        if (requireBuiltInOnly) {
            authorized = garnet_ctl::peer_authorized(idStr, teamStr, true, nullptr, 0u, builtinTrustOk);
        } else {
            garnet_ctl::AllowlistEntry entries[64] {};
            const size_t n = load_allowlist(entries, 64u);
            authorized = garnet_ctl::peer_authorized(idStr, teamStr, true, entries, n, builtinTrustOk);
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

static garnet_ctl_status_t submit_od_v2_wire(uint32_t gpuIndex, const RDNA4OdRequestV2 *wire) {
    io_connect_t conn = open_root_garnet(gpuIndex);
    if (conn == IO_OBJECT_NULL) {
        return GARNET_CTL_ERR_NOT_FOUND;
    }
    RDNA4OdStateV2 outSt {};
    size_t outSz = sizeof(outSt);
    const kern_return_t kr = IOConnectCallStructMethod(
        conn, kGarnetUcOdV2Set, wire, sizeof(*wire), &outSt, &outSz);
    IOServiceClose(conn);
    if (kr == KERN_SUCCESS) return GARNET_CTL_OK;
    return (kr == kIOReturnNotPermitted) ? GARNET_CTL_ERR_ROLLBACK_LOCKED : GARNET_CTL_ERR_IO;
}

static void send_status_reply(xpc_object_t msg, garnet_ctl_status_t st) {
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    xpc_dictionary_set_int64(reply, "status", static_cast<int64_t>(st));
    xpc_connection_send_message(xpc_dictionary_get_remote_connection(msg), reply);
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
        send_status_reply(msg, submit_od_v2_wire(gpuIndex, &wire));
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

    if (op == garnet_ctl::XpcOp::ApplyProfile) {
        const char *profileName = xpc_dictionary_get_string(msg, "profile");
        if (!garnet_ctl::validate_profile_name(profileName)) {
            send_status_reply(msg, GARNET_CTL_ERR_INVALID_ARG);
            return;
        }
        char confBuf[32768];
        size_t confLen = 0u;
        const bool hasConf = read_root_owned_config_file(
            garnet_ctl::kSmuProfilesPath, confBuf, sizeof(confBuf), &confLen);
        RDNA4OdRequestV2 wire {};
        const garnet_ctl_status_t st = garnet_ctl::resolve_named_smu_profile(
            profileName, hasConf ? confBuf : nullptr, hasConf ? confLen : 0u, &wire);
        if (st != GARNET_CTL_OK) {
            send_status_reply(msg, st);
            return;
        }
        send_status_reply(msg, submit_od_v2_wire(gpuIndex, &wire));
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
