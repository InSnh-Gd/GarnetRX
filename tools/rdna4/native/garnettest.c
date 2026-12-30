/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */
/*
 * garnettest.c - Root diagnostic CLI for GarnetDriver on macOS x86_64.
 *
 * Interfaces with GarnetDriver's diagnostic IOUserClient using the canonical
 * headers in src/garnet/src/. Build via tools/rdna4/build-native-tools.sh.
 */

#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>

#include "GarnetAppKey.h"
#include "GarnetUserClientABI.h"
#include "amd/garnet_vcn_control_pure.h"
#include "amd/sdma_dcc.h"
#include "dcn/dispread.h"

#define GARNET_DRIVER_CLASS       "GarnetDriver"
#define GARNET_SCALAR_OUT_MAX     16u
#define GARNET_TELEMETRY_PMFW_BIT 1ull

#define GARNET_ACT_VRAM_POOL   50u
#define GARNET_ACT_BAR_INFO    51u
#define GARNET_ACT_SDMA_DCC    62u
#define GARNET_ACT_DCN_STATE   74u
#define GARNET_ACT_PIPE_STAT   82u
#define GARNET_ACT_APP_ALLOW   100u
#define GARNET_ACT_G1_HANG     104u
#define GARNET_ACT_G2_STAT     106u
#define GARNET_ACT_VRAM_STAT   108u
#define GARNET_ACT_BAR_TEST    109u
#define GARNET_ACT_APP_DENY    110u
#define GARNET_ACT_KILLSWITCH  115u
#define GARNET_ACT_DMA_STAT    117u
#define GARNET_ACT_DMA_BENCH   118u

/* 80-byte SMU telemetry snapshot layout returned by kGarnetUcGetTelemetry. */
struct garnet_smu_metrics {
    uint32_t clk_gfx;
    uint32_t clk_soc;
    uint32_t clk_mem;
    uint32_t clk_fclk;
    uint32_t temp_edge;
    uint32_t temp_junction;
    uint32_t temp_vram;
    uint32_t pwr_socket;
    uint32_t pwr_board;
    uint32_t busy_gfx;
    uint32_t busy_mem;
    uint32_t fan_speed_rpm;
    uint32_t fan_duty_pct;
    uint32_t link_gen;
    uint32_t link_lanes;
    uint32_t seq_counter;
    uint32_t driver_if_ver;
    uint32_t layout_ok;
    uint32_t range_ok;
    uint32_t pad0;
};

_Static_assert(sizeof(struct garnet_smu_metrics) == 80u, "garnet_smu_metrics must be 80 bytes");

static io_connect_t g_uc_conn = IO_OBJECT_NULL;
static volatile sig_atomic_t g_stop_requested = 0;

static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static const char *arg_at(int argc, char **argv, int index) {
    return (index >= 0 && index < argc) ? argv[index] : NULL;
}

static uint64_t read_monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const uint64_t sec_part = (uint64_t)now.tv_sec * 1000000000ull;
    return sec_part + (uint64_t)now.tv_nsec;
}

static uint64_t read_raw_monotonic_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    const uint64_t sec_us = (uint64_t)now.tv_sec * 1000000ull;
    return sec_us + (uint64_t)(now.tv_nsec / 1000l);
}

static bool parse_u64_strict(const char *text, uint64_t *out_val) {
    if (!text || text[0] == '\0' || text[0] == '-') {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(text, &end, 0);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    if (out_val) {
        *out_val = (uint64_t)parsed;
    }
    return true;
}

static bool parse_bool_token(const char *text, uint64_t *out_val) {
    if (!text || !out_val) {
        return false;
    }
    if (strcmp(text, "0") == 0 || strcmp(text, "off") == 0) {
        *out_val = 0ull;
        return true;
    }
    if (strcmp(text, "1") == 0 || strcmp(text, "on") == 0) {
        *out_val = 1ull;
        return true;
    }
    return false;
}

static int connect_driver(void) {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(GARNET_DRIVER_CLASS));
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr,
                "garnettest: service %s not present in IORegistry (is Garnet.kext loaded?)\n",
                GARNET_DRIVER_CLASS);
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &g_uc_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "garnettest: IOServiceOpen failed (0x%x)%s\n",
                (unsigned)kr,
                kr == kIOReturnNotPermitted ? " (administrator privileges required)" : "");
        g_uc_conn = IO_OBJECT_NULL;
        return -1;
    }
    return 0;
}

static int connect_driver_readonly_or_root(void) {
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching(GARNET_DRIVER_CLASS));
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr,
                "garnettest: service %s not present in IORegistry (is Garnet.kext loaded?)\n",
                GARNET_DRIVER_CLASS);
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), RDNA4_UC_TYPE_TELEMETRY, &g_uc_conn);
    if (kr != KERN_SUCCESS) {
        kr = IOServiceOpen(svc, mach_task_self(), 0u, &g_uc_conn);
    }
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "garnettest: IOServiceOpen failed (0x%x)%s\n",
                (unsigned)kr,
                kr == kIOReturnNotPermitted ? " (administrator privileges required)" : "");
        g_uc_conn = IO_OBJECT_NULL;
        return -1;
    }
    return 0;
}

static void disconnect_driver(void) {
    if (g_uc_conn != IO_OBJECT_NULL) {
        IOServiceClose(g_uc_conn);
        g_uc_conn = IO_OBJECT_NULL;
    }
}

static int invoke_accel_action(uint32_t action, uint64_t arg,
                               uint64_t out[GARNET_SCALAR_OUT_MAX],
                               uint32_t *out_count_io,
                               kern_return_t *kr_out) {
    uint64_t in_args[2] = { (uint64_t)action, arg };
    uint32_t count = (out_count_io && *out_count_io > 0u && *out_count_io <= GARNET_SCALAR_OUT_MAX)
                         ? *out_count_io
                         : GARNET_SCALAR_OUT_MAX;
    memset(out, 0, sizeof(uint64_t) * GARNET_SCALAR_OUT_MAX);
    kern_return_t kr = IOConnectCallScalarMethod(
        g_uc_conn, kGarnetUcAccelExperiment, in_args, 2u, out, &count);
    if (out_count_io) {
        *out_count_io = count;
    }
    if (kr_out) {
        *kr_out = kr;
    }
    if (kr != KERN_SUCCESS) {
        return -1;
    }
    return 0;
}

static const char *bringup_stage_label(uint64_t stage) {
    switch (stage) {
    case 0:  return "None";
    case 1:  return "IPDiscovery";
    case 2:  return "IHInit";
    case 3:  return "GMCInit";
    case 4:  return "PSPInit";
    case 5:  return "PSPLoadSOS";
    case 6:  return "PSPRingCreate";
    case 7:  return "TMRSetup";
    case 8:  return "PSPFwLoad";
    case 9:  return "SMUInit";
    case 10: return "IMUInit";
    case 11: return "RLCInit";
    case 12: return "CPInit";
    case 13: return "MESInit";
    case 14: return "GFXInit";
    case 15: return "SDMAInit";
    case 16: return "PM4Test";
    case 17: return "ComputeDispatch";
    default: return "Unknown";
    }
}

/* ---- Core diagnostic commands ------------------------------------------- */

static int run_info(void) {
    uint64_t out[6] = { 0 };
    uint32_t cnt = 6u;
    kern_return_t kr = IOConnectCallScalarMethod(
        g_uc_conn, kGarnetUcGetInfo, NULL, 0u, out, &cnt);
    if (kr != KERN_SUCCESS || cnt < 6u) {
        fprintf(stderr, "garnettest: info failed (kr=0x%x, count=%u)\n",
                (unsigned)kr, cnt);
        return 1;
    }
    printf("ABI version        : %" PRIu64 "\n", out[0]);
    printf("Kext build         : %" PRIu64 "\n", out[1]);
    printf("Stage reached      : %" PRIu64 " (%s)\n", out[4], bringup_stage_label(out[4]));
    printf("VRAM size          : %" PRIu64 " MiB (0x%" PRIx64 " bytes)\n",
           out[2] >> 20, out[2]);
    printf("BAR0 CPU aperture  : %" PRIu64 " MiB (0x%" PRIx64 " bytes)\n",
           out[3] >> 20, out[3]);
    printf("Device hung latch  : %s\n", out[5] ? "YES" : "no");
    return 0;
}

static int run_counters(void) {
    struct RDNA4ComputeTelemetry ct;
    memset(&ct, 0, sizeof(ct));
    size_t out_sz = sizeof(ct);
    kern_return_t kr = IOConnectCallStructMethod(
        g_uc_conn, kGarnetUcGetComputeTelemetry, NULL, 0u, &ct, &out_sz);
    if (kr != KERN_SUCCESS || out_sz < sizeof(ct)) {
        fprintf(stderr, "garnettest: counters failed (kr=0x%x, bytes=%zu)\n",
                (unsigned)kr, out_sz);
        return 1;
    }
    printf("ABI / KCQ mapped   : %u / %s\n", ct.abi_version, (ct.flags & 1u) ? "yes" : "no");
    printf("KCQ submits        : %" PRIu64 " (emitted %" PRIu64 ", retired %" PRIu64 ")\n",
           ct.kcq_submits, ct.kcq_emitted, ct.kcq_retired);
    printf("KCQ waits/timeouts : %" PRIu64 " / %" PRIu64 " (recoveries %" PRIu64 ", failed %" PRIu64 ")\n",
           ct.kcq_waits, ct.kcq_timeouts, ct.kcq_recoveries, ct.kcq_recovery_fails);
    printf("GFX submits        : %" PRIu64 " (emitted %" PRIu64 ", retired %" PRIu64 ")\n",
           ct.gfx_submits, ct.gfx_emitted, ct.gfx_retired);
    printf("VCN submits        : %" PRIu64 "\n", ct.vcn_submits);
    return 0;
}

static int run_reg(const char *addr_arg) {
    uint64_t addr = 0;
    if (!parse_u64_strict(addr_arg, &addr)) {
        fprintf(stderr, "usage: garnettest reg <dword_addr>\n");
        return 2;
    }
    uint64_t val = 0;
    uint32_t cnt = 1u;
    kern_return_t kr = IOConnectCallScalarMethod(
        g_uc_conn, kGarnetUcReadReg, &addr, 1u, &val, &cnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "garnettest: ReadReg(0x%" PRIx64 ") failed (0x%x)\n",
                addr, (unsigned)kr);
        return 1;
    }
    printf("reg[0x%" PRIx64 "] = 0x%08" PRIx64 "\n", addr, val & 0xFFFFFFFFull);
    return 0;
}

static int emit_reg_sample(uint64_t addr, const char *label) {
    const uint64_t stamp_us = read_raw_monotonic_us();
    uint64_t val = 0;
    uint32_t cnt = 1u;
    kern_return_t kr = IOConnectCallScalarMethod(
        g_uc_conn, kGarnetUcReadReg, &addr, 1u, &val, &cnt);
    const char *tag = (label && label[0] != '\0') ? label : "-";
    if (kr != KERN_SUCCESS) {
        printf("REG 0x%08" PRIx64 " ERR 0x%x %" PRIu64 " %s\n",
               addr, (unsigned)kr, stamp_us, tag);
        return -1;
    }
    printf("REG 0x%08" PRIx64 " 0x%08" PRIx64 " %" PRIu64 " %s\n",
           addr, val & 0xFFFFFFFFull, stamp_us, tag);
    return 0;
}

static int run_regs(int argc, char **argv) {
    unsigned long rows = 0;
    unsigned long errs = 0;

    if (argc > 2) {
        for (int i = 2; i < argc; ++i) {
            const char *spec = argv[i];
            const char *colon = strchr(spec, ':');
            char addr_buf[64];
            const char *label = "-";
            if (colon) {
                size_t alen = (size_t)(colon - spec);
                if (alen == 0u || alen >= sizeof(addr_buf)) {
                    fprintf(stderr, "garnettest regs: invalid spec '%s'\n", spec);
                    errs++;
                    continue;
                }
                memcpy(addr_buf, spec, alen);
                addr_buf[alen] = '\0';
                label = colon + 1;
            } else {
                snprintf(addr_buf, sizeof(addr_buf), "%s", spec);
            }
            uint64_t addr = 0;
            if (!parse_u64_strict(addr_buf, &addr)) {
                fprintf(stderr, "garnettest regs: invalid address '%s'\n", addr_buf);
                errs++;
                continue;
            }
            if (emit_reg_sample(addr, label) != 0) {
                errs++;
            }
            rows++;
        }
    } else {
        char line[512];
        while (fgets(line, (int)sizeof(line), stdin) != NULL) {
            char *p = line;
            while (*p == ' ' || *p == '\t') {
                ++p;
            }
            if (*p == '\0' || *p == '#' || *p == '\n' || *p == '\r') {
                continue;
            }
            char *end = NULL;
            errno = 0;
            unsigned long long parsed = strtoull(p, &end, 0);
            if (errno != 0 || end == p) {
                continue;
            }
            while (*end == ' ' || *end == '\t' || *end == ':') {
                ++end;
            }
            size_t len = strlen(end);
            while (len > 0u && (end[len - 1u] == '\n' || end[len - 1u] == '\r' ||
                                end[len - 1u] == ' ' || end[len - 1u] == '\t')) {
                end[--len] = '\0';
            }
            if (emit_reg_sample((uint64_t)parsed, end) != 0) {
                errs++;
            }
            rows++;
        }
    }

    const int status = (errs == 0ul) ? 0 : 1;
    fprintf(stdout, "REGS-DONE rows %lu errors %lu\n", rows, errs);
    fflush(stdout);
    return status;
}

static int run_vramread(const char *off_arg, const char *count_arg) {
    uint64_t offset = 0;
    uint64_t dwords = 16ull;
    if (!parse_u64_strict(off_arg, &offset) || (offset & 3ull) != 0ull) {
        fprintf(stderr, "usage: garnettest vramread <4B-aligned-offset> [dwords 1..1024]\n");
        return 2;
    }
    if (count_arg && (!parse_u64_strict(count_arg, &dwords) || dwords == 0ull || dwords > 1024ull)) {
        fprintf(stderr, "garnettest vramread: dwords must be 1..1024\n");
        return 2;
    }
    uint32_t buf[1024];
    memset(buf, 0, sizeof(buf));
    size_t sz = (size_t)dwords * sizeof(uint32_t);
    kern_return_t kr = IOConnectCallMethod(
        g_uc_conn, kGarnetUcReadVRAM, &offset, 1u, NULL, 0u, NULL, NULL, buf, &sz);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "garnettest: ReadVRAM(0x%" PRIx64 ", %" PRIu64 " dw) failed (0x%x)\n",
                offset, dwords, (unsigned)kr);
        return 1;
    }
    const size_t got_dw = sz / sizeof(uint32_t);
    for (size_t i = 0; i < got_dw; i += 4u) {
        printf("0x%09" PRIx64 ":", offset + (uint64_t)i * 4ull);
        for (size_t j = 0; j < 4u && (i + j) < got_dw; ++j) {
            printf(" %08x", buf[i + j]);
        }
        printf("\n");
    }
    return 0;
}

static int run_log(void) {
    char chunk[RDNA4_LOG_CHUNK_MAX];
    uint64_t offset = 0;
    uint64_t total_dropped = 0;

    while (offset < RDNA4_LOG_BYTES) {
        uint64_t in[2] = { 0ull, offset };
        uint64_t out[3] = { 0, 0, 0 };
        uint32_t out_cnt = 3u;
        size_t chunk_sz = sizeof(chunk);
        kern_return_t kr = IOConnectCallMethod(
            g_uc_conn, kGarnetUcGetLog, in, 2u, NULL, 0u, out, &out_cnt, chunk, &chunk_sz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "garnettest: GetLog failed (0x%x)\n", (unsigned)kr);
            return 1;
        }
        const uint64_t got = (out_cnt >= 1u) ? out[0] : (uint64_t)chunk_sz;
        const uint64_t total = (out_cnt >= 2u) ? out[1] : 0ull;
        if (out_cnt >= 3u) {
            total_dropped = out[2];
        }
        const size_t to_write = (got <= chunk_sz) ? (size_t)got : chunk_sz;
        if (to_write == 0u) {
            break;
        }
        (void)fwrite(chunk, 1u, to_write, stdout);
        offset += (uint64_t)to_write;
        if (total > 0ull && offset >= total) {
            break;
        }
        if (to_write < sizeof(chunk)) {
            break;
        }
    }
    fflush(stdout);
    if (total_dropped > 0ull) {
        fprintf(stderr, "garnettest: note: driver log ring dropped %" PRIu64 " byte(s)\n",
                total_dropped);
    }
    return 0;
}

static int run_logstream(const char *path, int interval_ms, int max_secs, const char *stop_path) {
    if (!path || path[0] == '\0') {
        fprintf(stderr, "usage: garnettest logstream <file> [interval_ms] [max_s] [stopfile]\n");
        return 2;
    }
    if (interval_ms < 20) {
        interval_ms = 20;
    }
    if (max_secs < 0) {
        max_secs = 0;
    }
    const int open_flags = O_WRONLY | O_CREAT | O_APPEND;
    const mode_t open_mode = 0644;
    int fd = open(path, open_flags, open_mode);
    if (fd < 0) {
        fprintf(stderr, "garnettest logstream: cannot open %s: %s\n", path, strerror(errno));
        return 1;
    }

    g_stop_requested = 0;
    signal(SIGINT, handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);

    const uint64_t t_start = read_monotonic_ns();
    const uint64_t t_end = (max_secs > 0) ? (t_start + (uint64_t)max_secs * 1000000000ull) : 0ull;
    uint64_t total_written = 0;
    uint64_t last_dropped = 0;
    char chunk[RDNA4_LOG_CHUNK_MAX];

    while (!g_stop_requested) {
        if (stop_path && access(stop_path, F_OK) == 0) {
            break;
        }
        if (t_end != 0ull && read_monotonic_ns() >= t_end) {
            break;
        }
        for (;;) {
            uint64_t in[2] = { 1ull, 0ull };
            uint64_t out[3] = { 0, 0, 0 };
            uint32_t out_cnt = 3u;
            size_t chunk_sz = sizeof(chunk);
            kern_return_t kr = IOConnectCallMethod(
                g_uc_conn, kGarnetUcGetLog, in, 2u, NULL, 0u, out, &out_cnt, chunk, &chunk_sz);
            if (kr != KERN_SUCCESS) {
                fprintf(stderr, "garnettest logstream: GetLog(consume) failed (0x%x)\n",
                        (unsigned)kr);
                close(fd);
                return 1;
            }
            const size_t got = (out_cnt >= 1u && out[0] <= chunk_sz) ? (size_t)out[0] : chunk_sz;
            if (out_cnt >= 3u) {
                last_dropped = out[2];
            }
            if (got == 0u) {
                break;
            }
            size_t written = 0;
            while (written < got) {
                ssize_t w = write(fd, chunk + written, got - written);
                if (w <= 0) {
                    perror("write");
                    close(fd);
                    return 1;
                }
                written += (size_t)w;
            }
            total_written += (uint64_t)written;
            if (got < sizeof(chunk)) {
                break;
            }
        }
#ifdef F_FULLFSYNC
        (void)fcntl(fd, F_FULLFSYNC);
#else
        (void)fsync(fd);
#endif
        struct timespec req;
        req.tv_sec = interval_ms / 1000;
        req.tv_nsec = (long)(interval_ms % 1000) * 1000000l;
        nanosleep(&req, NULL);
    }

    close(fd);
    printf("logstream: wrote %" PRIu64 " bytes to %s (ring dropped %" PRIu64 ")\n",
           total_written, path, last_dropped);
    return 0;
}

static void print_smu_snapshot(const struct garnet_smu_metrics *s) {
    if (s->layout_ok == 0u) {
        const char *verdict = (s->range_ok != 0u) ? "passed" : "FAILED";
        fprintf(stdout,
                "!! SMU driver-interface version 0x%x is outside verified layout\n"
                "!! metrics UNVERIFIED (range check: %s)\n",
                s->driver_if_ver, verdict);
    }
    fprintf(stdout, "clocks  gfx %4" PRIu32 " MHz  soc %4" PRIu32 " MHz  mem %4" PRIu32 " MHz  fclk %4" PRIu32 " MHz\n",
            s->clk_gfx, s->clk_soc, s->clk_mem, s->clk_fclk);
    fprintf(stdout, "temps   edge %3" PRIu32 " C  hotspot %3" PRIu32 " C  mem %3" PRIu32 " C   fan %" PRIu32 " rpm (%" PRIu32 "%%)\n",
            s->temp_edge, s->temp_junction, s->temp_vram, s->fan_speed_rpm, s->fan_duty_pct);
    fprintf(stdout, "power   socket %3" PRIu32 " W  board %3" PRIu32 " W   busy gfx %3" PRIu32 "%%  mem %3" PRIu32 "%%\n",
            s->pwr_socket, s->pwr_board, s->busy_gfx, s->busy_mem);
    fprintf(stdout, "link    PCIe gen %" PRIu32 " x%" PRIu32 "   (snapshot %" PRIu32 ")\n\n",
            s->link_gen, s->link_lanes, s->seq_counter);
    fflush(stdout);
}

static int run_metrics(int repeat) {
    const int count = (repeat > 0) ? repeat : 1;
    for (int i = 0; i < count; ++i) {
        struct garnet_smu_metrics snap;
        memset(&snap, 0, sizeof(snap));
        size_t sz = sizeof(snap);
        kern_return_t kr = IOConnectCallStructMethod(
            g_uc_conn, kGarnetUcGetTelemetry, NULL, 0u, &snap, &sz);
        if (kr != KERN_SUCCESS || sz < sizeof(snap)) {
            fprintf(stderr, "garnettest: metrics failed (kr=0x%x, bytes=%zu)\n",
                    (unsigned)kr, sz);
            return 1;
        }
        print_smu_snapshot(&snap);
        if (i + 1 < count) {
            sleep(1u);
        }
    }
    return 0;
}

static bool parse_compute_profile_mode(const char *arg, uint64_t *mode_out, const char **name_out) {
    if (!arg) {
        return false;
    }
    if (strcmp(arg, "auto") == 0 || strcmp(arg, "0") == 0) {
        if (mode_out) *mode_out = 0ull;
        if (name_out) *name_out = "auto";
        return true;
    }
    if (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0) {
        if (mode_out) *mode_out = 1ull;
        if (name_out) *name_out = "on";
        return true;
    }
    if (strcmp(arg, "off") == 0 || strcmp(arg, "2") == 0) {
        if (mode_out) *mode_out = 2ull;
        if (name_out) *name_out = "off";
        return true;
    }
    return false;
}

static int run_compute_profile(const char *arg) {
    uint64_t mode = 0;
    const char *label = NULL;
    if (!parse_compute_profile_mode(arg, &mode, &label)) {
        fprintf(stderr, "usage: garnettest compute-profile auto|on|off\n");
        return 2;
    }
    uint64_t applied = 0;
    uint32_t out_cnt = 1u;
    kern_return_t kr = IOConnectCallScalarMethod(
        g_uc_conn, kRDNA4SelComputeProfile, &mode, 1u, &applied, &out_cnt);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "compute-profile -> %s failed (kr=0x%x, mask=0x%02" PRIx64 ")\n",
                label, (unsigned)kr, applied);
        return 1;
    }
    printf("compute-profile -> %s: ok (mask=0x%02" PRIx64 ")\n", label, applied);
    return 0;
}

struct telemetry_opts {
    unsigned hz;
    unsigned pmfw_hz;
    unsigned secs;
    const char *out_path;
};

static bool parse_telemetry_opts(int argc, char **argv, struct telemetry_opts *opts) {
    opts->hz = 50u;
    opts->pmfw_hz = 4u;
    opts->secs = 10u;
    opts->out_path = NULL;

    for (int i = 2; i < argc; ++i) {
        uint64_t v = 0;
        if (strcmp(argv[i], "--hz") == 0 && i + 1 < argc) {
            if (!parse_u64_strict(argv[++i], &v) || v < 1ull || v > 1000ull) return false;
            opts->hz = (unsigned)v;
        } else if (strcmp(argv[i], "--pmfw-hz") == 0 && i + 1 < argc) {
            if (!parse_u64_strict(argv[++i], &v) || v > 1000ull) return false;
            opts->pmfw_hz = (unsigned)v;
        } else if (strcmp(argv[i], "--secs") == 0 && i + 1 < argc) {
            if (!parse_u64_strict(argv[++i], &v) || v > 86400ull) return false;
            opts->secs = (unsigned)v;
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            opts->out_path = argv[++i];
        } else {
            return false;
        }
    }
    return opts->pmfw_hz <= opts->hz;
}

static int run_telemetry(const struct telemetry_opts *opts) {
    FILE *fp = stdout;
    if (opts->out_path && strcmp(opts->out_path, "-") != 0) {
        fp = fopen(opts->out_path, "w");
        if (!fp) {
            perror(opts->out_path);
            return 1;
        }
    }

    g_stop_requested = 0;
    signal(SIGINT, handle_stop_signal);
    signal(SIGTERM, handle_stop_signal);

    fprintf(fp,
            "sample_ns,pmfw,abi_version,kcq_mapped,kcq_submits,kcq_emitted,kcq_retired,"
            "kcq_waits,kcq_timeouts,kcq_recoveries,kcq_recovery_fails,"
            "gfx_submits,gfx_emitted,gfx_retired,vcn_submits\n");

    const uint64_t step_ns = 1000000000ull / (uint64_t)opts->hz;
    const uint64_t pmfw_step_ns = opts->pmfw_hz ? (1000000000ull / (uint64_t)opts->pmfw_hz) : 0ull;
    const uint64_t t0 = read_monotonic_ns();
    const uint64_t t_end = opts->secs ? (t0 + (uint64_t)opts->secs * 1000000000ull) : 0ull;
    uint64_t next_tick = t0;
    uint64_t next_pmfw = t0;
    uint64_t samples = 0;
    int rc = 0;

    while (!g_stop_requested) {
        const uint64_t now = read_monotonic_ns();
        if (t_end != 0ull && now >= t_end) {
            break;
        }
        uint64_t flags = 0ull;
        if (pmfw_step_ns != 0ull && now >= next_pmfw) {
            flags = GARNET_TELEMETRY_PMFW_BIT;
            while (next_pmfw <= now) {
                next_pmfw += pmfw_step_ns;
            }
        }
        struct RDNA4ComputeTelemetry ct;
        memset(&ct, 0, sizeof(ct));
        size_t sz = sizeof(ct);
        kern_return_t kr = IOConnectCallMethod(
            g_uc_conn, kGarnetUcGetComputeTelemetry, &flags, 1u, NULL, 0u, NULL, NULL, &ct, &sz);
        if (kr != KERN_SUCCESS || sz < sizeof(ct)) {
            fprintf(stderr, "garnettest telemetry: call failed (kr=0x%x, bytes=%zu)\n",
                    (unsigned)kr, sz);
            rc = 1;
            break;
        }
        fprintf(fp,
                "%" PRIu64 ",%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
                "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
                "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                now,
                (flags & GARNET_TELEMETRY_PMFW_BIT) ? 1u : 0u,
                ct.abi_version,
                ct.flags & 1u,
                ct.kcq_submits, ct.kcq_emitted, ct.kcq_retired,
                ct.kcq_waits, ct.kcq_timeouts, ct.kcq_recoveries, ct.kcq_recovery_fails,
                ct.gfx_submits, ct.gfx_emitted, ct.gfx_retired, ct.vcn_submits);
        samples++;

        next_tick += step_ns;
        const uint64_t after = read_monotonic_ns();
        if (t_end != 0ull && after >= t_end) {
            break;
        }
        if (next_tick > after) {
            uint64_t wait_ns = next_tick - after;
            if (t_end != 0ull && after + wait_ns > t_end) {
                wait_ns = t_end - after;
            }
            struct timespec req;
            req.tv_sec = (time_t)(wait_ns / 1000000000ull);
            req.tv_nsec = (long)(wait_ns % 1000000000ull);
            nanosleep(&req, NULL);
        } else {
            next_tick = after;
        }
    }

    fflush(fp);
    if (fp != stdout) {
        fclose(fp);
        printf("telemetry: wrote %" PRIu64 " sample(s) to %s\n", samples, opts->out_path);
    }
    return rc;
}

/* ---- AccelExperiment subcommands ---------------------------------------- */

static int accel_vramstat(const char *extra) {
    if (extra) {
        fprintf(stderr, "usage: garnettest accel vramstat\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 12u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_VRAM_STAT, 0ull, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel vramstat: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    if (out[0] != 0ull) {
        printf("accel vramstat: unavailable (status=%" PRIu64 ")\n", out[0]);
        return 1;
    }
    const uint64_t vis_total = out[1];
    const uint64_t vis_free = out[2];
    const uint64_t hi_total = out[3];
    const uint64_t hi_free = out[4];
    const uint64_t bar0_limit = out[5];
    const uint64_t bar0_size = out[6];
    const uint64_t bar0_phys = out[7];
    const uint64_t rebar = out[11];
    const bool full_mode = (bar0_size > (256ull << 20)) && (bar0_limit >= bar0_size || bar0_limit > (256ull << 20));

    printf("accel vramstat: BAR0 phys 0x%" PRIx64 ", size %" PRIu64 " MiB, limit %" PRIu64 " MiB, fullMode=%s\n",
           bar0_phys, bar0_size >> 20, bar0_limit >> 20, full_mode ? "ON" : "OFF");
    if (rebar & 1ull) {
        const uint32_t mask = (uint32_t)(rebar >> 32);
        const uint64_t cur_mb = (rebar >> 8) & 0xFFFFFFull;
        printf("  ReBAR BAR0  : current %" PRIu64 " MiB, supported mask 0x%x\n", cur_mb, mask);
    } else {
        printf("  ReBAR BAR0  : capability unavailable\n");
    }
    printf("  visible pool: %" PRIu64 " MiB total (%" PRIu64 " bytes), %" PRIu64 " MiB free (%" PRIu64 " bytes)\n",
           vis_total >> 20, vis_total, vis_free >> 20, vis_free);
    if (hi_total > 0ull) {
        printf("  high pool   : %" PRIu64 " MiB total (%" PRIu64 " bytes), %" PRIu64 " MiB free (%" PRIu64 " bytes)\n",
               hi_total >> 20, hi_total, hi_free >> 20, hi_free);
    } else {
        printf("  high pool   : inactive\n");
    }
    return 0;
}

static int accel_vrampool(void) {
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 4u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_VRAM_POOL, 0ull, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel vrampool: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel vrampool: real %" PRIu64 " MiB, visible %" PRIu64 " MiB, visFree %" PRIu64 " MiB, hiFree %" PRIu64 " MiB\n",
           out[0] >> 20, out[1] >> 20, out[2] >> 20, out[3] >> 20);
    return 0;
}

static int accel_barinfo(void) {
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 4u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_BAR_INFO, 0ull, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel barinfo: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel barinfo: phys 0x%" PRIx64 ", size %" PRIu64 " MiB, limit %" PRIu64 " MiB, vram %" PRIu64 " MiB\n",
           out[0], out[1] >> 20, out[2] >> 20, out[3] >> 20);
    return 0;
}

static bool parse_bartest_mode(const char *arg, uint64_t *mode_out) {
    if (!arg) {
        if (mode_out) *mode_out = 0ull;
        return true;
    }
    if (strcmp(arg, "0") == 0) {
        if (mode_out) *mode_out = 0ull;
        return true;
    }
    if (strcmp(arg, "1") == 0) {
        if (mode_out) *mode_out = 1ull;
        return true;
    }
    return false;
}

static const char *bartest_code_desc(uint32_t st) {
    static const char *const kNames[] = {
        "ok",
        "invalid argument",
        "BAR0 unmapped",
        "full BAR mode inactive",
        "BAR0 limit mismatch",
        "target below visible pool",
        "target beyond VRAM/BAR0 limit",
        "target overlaps console framebuffer",
        "target offset overflow",
        "test region allocation failed",
        "SDMA0 queue unavailable",
        "SDMA copy or fence timeout",
        "CPU-write to GPU-read mismatch",
        "GPU-write to CPU-read mismatch",
        "guard word corrupted",
        "low-address canary corrupted",
        "no high-BAR test targets",
        "test buffers overlap"
    };
    const size_t n = sizeof(kNames) / sizeof(kNames[0]);
    return (st < (uint32_t)n) ? kNames[st] : "unknown";
}

static int accel_bartest(const char *arg) {
    uint64_t mode = 0;
    if (!parse_bartest_mode(arg, &mode)) {
        fprintf(stderr, "usage: garnettest accel bartest [0|1]\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 3u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_BAR_TEST, mode, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel bartest: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    const uint32_t status = (uint32_t)out[0];
    const uint64_t passed = out[1];
    const uint64_t total = out[2];
    printf("accel bartest: mode %" PRIu64 " -> status %u (%s), targets %" PRIu64 "/%" PRIu64 " passed\n",
           mode, status, bartest_code_desc(status), passed, total);
    return (status == 0u && total > 0ull && passed == total) ? 0 : 1;
}

static int accel_pipestat(void) {
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 12u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_PIPE_STAT, 0ull, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel pipestat: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel pipestat: display_latched=%s armed=%s",
           out[0] ? "on" : "off", out[1] ? "yes" : "no");
    if (cnt >= 12u) {
        printf(" flips=%" PRIu64 " sameBo=%" PRIu64 " heldBusy=%" PRIu64
               " txnWaits=%" PRIu64 " txnTo=%" PRIu64 " boRet=%" PRIu64 " boQuar=%" PRIu64
               " scanWWait=%" PRIu64 " scanWTo=%" PRIu64 " scanWHaz=%" PRIu64,
               out[2], out[3], out[4], out[5], out[6], out[7], out[8],
               out[9], out[10], out[11]);
    }
    printf("\n");
    return 0;
}

static int accel_dcnstate(const char *arg) {
    uint64_t req = 0;
    if (arg && (!parse_u64_strict(arg, &req) || req > 2ull)) {
        fprintf(stderr, "usage: garnettest accel dcnstate [0|1|2]\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 14u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_DCN_STATE, req, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dcnstate: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel dcnstate:");
    for (uint32_t i = 0; i < cnt && i < 8u; ++i) {
        printf(" [%u]=0x%" PRIx64, i, out[i]);
    }
    if (cnt > 13u) {
        const uint64_t w = out[13];
        printf(" hubp_uf(active=0x%x uf=0x%x clr=0x%x p0=%u p1=%u p2=%u p3=%u)",
               (unsigned)(w & 0xfu),
               (unsigned)((w >> 4) & 0xfu),
               (unsigned)((w >> 8) & 0xfu),
               (unsigned)((w >> 16) & 0x7u),
               (unsigned)((w >> 20) & 0x7u),
               (unsigned)((w >> 24) & 0x7u),
               (unsigned)((w >> 28) & 0x7u));
    }
    printf("\n");
    return 0;
}

static int accel_sdmadcc(const char *arg) {
    uint64_t op = 0;
    if (arg && (!parse_u64_strict(arg, &op) || op > 1ull)) {
        fprintf(stderr, "usage: garnettest accel sdmadcc [0|1]\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 4u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_SDMA_DCC, op, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel sdmadcc: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    const uint32_t before = (uint32_t)out[0];
    const uint32_t after = (uint32_t)out[1];
    printf("accel sdmadcc: sdma0 before=0x%08x (bypass=%u) after=0x%08x (bypass=%u)\n",
           before, rdna4_sdma_dcc_force_bypass(before),
           after, rdna4_sdma_dcc_force_bypass(after));
    if (cnt >= 4u && (out[2] != 0ull || out[3] != 0ull)) {
        const uint32_t before1 = (uint32_t)out[2];
        const uint32_t after1 = (uint32_t)out[3];
        printf("accel sdmadcc: sdma1 before=0x%08x (bypass=%u) after=0x%08x (bypass=%u)\n",
               before1, rdna4_sdma_dcc_force_bypass(before1),
               after1, rdna4_sdma_dcc_force_bypass(after1));
    }
    return 0;
}

static int accel_hang(bool trigger_mode, const char *arg) {
    uint64_t op = 0;
    if (trigger_mode) {
        if (arg) {
            if (!parse_u64_strict(arg, &op) || op > 2ull) {
                fprintf(stderr, "usage: garnettest accel hangtest [0|1|2]\n");
                return 2;
            }
        } else {
            op = 1ull;
        }
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 5u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_G1_HANG, op, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel %s: call failed (0x%x)\n",
                trigger_mode ? "hangtest" : "hangstat", (unsigned)kr);
        return 1;
    }
    printf("accel %s: hung=%s gfx_recover=%" PRIu64 "/%" PRIu64 " kcq_recover=%" PRIu64 "/%" PRIu64 "\n",
           trigger_mode ? "hangtest" : "hangstat",
           out[0] ? "YES" : "no", out[2], out[1], out[4], out[3]);
    return 0;
}

static int accel_sessstat(const char *arg) {
    uint64_t page = 0;
    if (arg && !parse_u64_strict(arg, &page)) {
        fprintf(stderr, "usage: garnettest accel sessstat [page]\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 8u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_G2_STAT, page, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel sessstat: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    if (page == 0ull) {
        printf("accel sessstat (page 0): HUNG: %u g2_ok=%" PRIu64 "/%" PRIu64
               " fail(reset=%" PRIu64 " map=%" PRIu64 " probe=%" PRIu64 ")"
               " kcq_ok=%" PRIu64 "/%" PRIu64 "\n",
               out[0] ? 1u : 0u, out[2], out[1], out[3], out[4], out[5], out[7], out[6]);
    } else if (page == 2ull) {
        printf("accel sessstat (page 2): resets that dropped jobs=%" PRIu64 " jobs=%" PRIu64
               " sessions=%" PRIu64 " unattributed=%" PRIu64 "\n", out[0], out[1], out[2], out[3]);
    } else if (page >= 0x100ull && page < 0x200ull) {
        printf("accel sessstat (slot %" PRIu64 "): session=%" PRIu64 " dropped jobs=%" PRIu64
               " last reset=%" PRIu64 "\n", page - 0x100ull, out[0], out[1], out[2]);
    } else {
        printf("accel sessstat (page %" PRIu64 "): HUNG: %" PRIu64 " gfx %" PRIu64 "/%" PRIu64
               " kcq %" PRIu64 "/%" PRIu64 " sessions=%" PRIu64
               " prt_maps=%" PRIu64 " busy_ns=%" PRIu64 "\n",
               page, out[7], out[1], out[0], out[3], out[2], out[4], out[5], out[6]);
    }
    return 0;
}

static bool validate_proc_name(const char *name, bool *trunc_warn_out) {
    if (!name || name[0] == '\0') {
        return false;
    }
    const size_t len = strlen(name);
    if (len > 255u) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20u || c == 0x7fu) {
            return false;
        }
    }
    if (trunc_warn_out) {
        *trunc_warn_out = (len > RDNA4A_COMM_MAX);
    }
    return true;
}

static bool parse_appdeny_cli(const char *op_str, const char *arg2, const char *arg3,
                              uint64_t *packed_out, bool *warn_out) {
    if (warn_out) {
        *warn_out = false;
    }
    if (!op_str) {
        return false;
    }
    if (strcmp(op_str, "clear") == 0) {
        if (arg2 || arg3) return false;
        if (packed_out) *packed_out = rdna4a_arg(RDNA4A_OP_CLEAR, 0ull);
        return true;
    }
    if (strcmp(op_str, "list") == 0) {
        if (arg3) return false;
        uint64_t pg = 0;
        if (arg2 && (!parse_u64_strict(arg2, &pg) || pg >= 8ull)) return false;
        if (packed_out) *packed_out = rdna4a_arg(RDNA4A_OP_LIST, pg);
        return true;
    }
    if (strcmp(op_str, "add") == 0 || strcmp(op_str, "remove") == 0) {
        if (arg3 || !validate_proc_name(arg2, warn_out)) return false;
        const uint32_t op = (strcmp(op_str, "add") == 0) ? RDNA4A_OP_ADD : RDNA4A_OP_REMOVE;
        if (packed_out) *packed_out = rdna4a_arg(op, rdna4a_comm_key(arg2));
        return true;
    }
    return false;
}

static int accel_appdeny(const char *op_str, const char *arg2, const char *arg3) {
    uint64_t packed = 0;
    bool trunc_warn = false;
    if (!parse_appdeny_cli(op_str, arg2, arg3, &packed, &trunc_warn)) {
        fprintf(stderr, "usage: garnettest accel appdeny add <name> | remove <name> | list [0..7] | clear\n");
        return 2;
    }
    if (trunc_warn) {
        fprintf(stderr, "accel appdeny: note: process key hashes first %u bytes of '%s'\n",
                RDNA4A_COMM_MAX, arg2);
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 13u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_APP_DENY, packed, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel appdeny: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel appdeny %s: status=%" PRIu64 " count=%" PRIu64 "/%" PRIu64 "\n",
           op_str, out[0], out[1], out[3]);
    if (strcmp(op_str, "list") == 0) {
        for (uint32_t i = 0; i < 8u; ++i) {
            if (out[4u + i] != 0ull) {
                printf("  slot[%u] = 0x%" PRIx64 "\n", i, out[4u + i]);
            }
        }
    }
    return (out[0] == 0ull || out[0] == 3ull || out[0] == 4ull) ? 0 : 1;
}

static int accel_appallow(const char *op_str, const char *arg2, const char *arg3) {
    if (!op_str || arg3) {
        fprintf(stderr, "usage: garnettest accel appallow add <name> | remove <name> | list [0..3] | strikes\n");
        return 2;
    }
    uint64_t packed = 0;
    if (strcmp(op_str, "strikes") == 0) {
        if (arg2) return 2;
        packed = rdna4a_arg(RDNA4A_OP_STRIKES, 0ull);
    } else if (strcmp(op_str, "list") == 0) {
        uint64_t pg = 0;
        if (arg2 && (!parse_u64_strict(arg2, &pg) || pg >= 4ull)) {
            fprintf(stderr, "accel appallow: page must be 0..3\n");
            return 2;
        }
        packed = rdna4a_arg(RDNA4A_OP_LIST, pg);
    } else if (strcmp(op_str, "add") == 0 || strcmp(op_str, "remove") == 0) {
        bool warn = false;
        if (!validate_proc_name(arg2, &warn)) {
            fprintf(stderr, "accel appallow: invalid process name\n");
            return 2;
        }
        const uint32_t op = (strcmp(op_str, "add") == 0) ? RDNA4A_OP_ADD : RDNA4A_OP_REMOVE;
        packed = rdna4a_arg(op, rdna4a_comm_key(arg2));
    } else {
        fprintf(stderr, "usage: garnettest accel appallow add <name> | remove <name> | list [0..3] | strikes\n");
        return 2;
    }

    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 13u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_APP_ALLOW, packed, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel appallow: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel appallow %s: status=%" PRIu64 " count=%" PRIu64 "/%" PRIu64 "\n",
           op_str, out[0], out[1], out[3]);
    if (strcmp(op_str, "list") == 0) {
        for (uint32_t i = 0; i < 8u; ++i) {
            if (out[4u + i] != 0ull) {
                printf("  slot[%u] = 0x%" PRIx64 "\n", i, out[4u + i]);
            }
        }
    } else if (strcmp(op_str, "strikes") == 0) {
        printf("  strike limit: %" PRIu64 "\n", out[12]);
        for (uint32_t i = 0; i < 4u; ++i) {
            if (out[4u + 2u * i] != 0ull) {
                printf("  key=0x%" PRIx64 " strikes=%" PRIu64 "\n",
                       out[4u + 2u * i], out[5u + 2u * i]);
            }
        }
    }
    return (out[0] == 0ull || out[0] == 3ull || out[0] == 4ull) ? 0 : 1;
}

static int accel_killswitch(const char *arg) {
    uint64_t mode = 2ull; /* status query */
    if (arg && strcmp(arg, "status") != 0) {
        if (!parse_bool_token(arg, &mode)) {
            fprintf(stderr, "usage: garnettest accel killswitch [on|off|1|0|status]\n");
            return 2;
        }
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 3u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(GARNET_ACT_KILLSWITCH, mode, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel killswitch: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    printf("accel killswitch: kill_switch=%s hung=%s apps_enabled=%s\n",
           out[0] ? "ON" : "off", out[1] ? "YES" : "no", out[2] ? "yes" : "no");
    return 0;
}

/* ---- Read-only DCN telemetry actions (91, 92, 93, 94, 99) --------------- */

static int accel_ddcread(const char *line_arg, const char *block_arg) {
    uint64_t line = 0, block = 0;
    if (!parse_u64_strict(line_arg, &line) || !parse_u64_strict(block_arg, &block) ||
        !rdna4dr_ddc_line_ok((uint32_t)line) || !rdna4dr_ddc_block_ok((uint32_t)block)) {
        fprintf(stderr, "usage: garnettest accel ddcread <line 2|3> <block 0..3>\n");
        return 2;
    }
    uint8_t edid[RDNA4DR_EDID_BLOCK];
    memset(edid, 0, sizeof(edid));
    uint64_t page0[GARNET_SCALAR_OUT_MAX];
    uint64_t page1[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt0 = 13u, cnt1 = 13u;
    kern_return_t kr = KERN_SUCCESS;

    if (invoke_accel_action(RDNA4DR_ACT_DDCREAD,
                            rdna4dr_ddc_arg((uint32_t)line, (uint32_t)block, 0u),
                            page0, &cnt0, &kr) != 0) {
        fprintf(stderr, "accel ddcread: kernel call failed (kr=0x%x)\n", (unsigned)kr);
        return 1;
    }
    const uint32_t st0 = (uint32_t)(page0[0] & 0xFFull);
    if (st0 != RDNA4DR_OK) {
        fprintf(stderr, "accel ddcread: status %u (%s)\n", st0, rdna4dr_status_name(st0));
        return 1;
    }
    (void)rdna4dr_ddc_extract(page0, 0u, edid);

    if (invoke_accel_action(RDNA4DR_ACT_DDCREAD,
                            rdna4dr_ddc_arg((uint32_t)line, (uint32_t)block, 1u),
                            page1, &cnt1, &kr) != 0) {
        fprintf(stderr, "accel ddcread: page 1 failed (kr=0x%x)\n", (unsigned)kr);
        return 1;
    }
    const uint32_t st1 = (uint32_t)(page1[0] & 0xFFull);
    if (st1 != RDNA4DR_OK) {
        fprintf(stderr, "accel ddcread: page 1 status %u (%s)\n", st1, rdna4dr_status_name(st1));
        return 1;
    }
    (void)rdna4dr_ddc_extract(page1, 1u, edid);

    const uint32_t csum = rdna4dr_edid_sum(edid);
    printf("accel ddcread: line %" PRIu64 " block %" PRIu64 " checksum=%s (mod256=%u)\n",
           line, block, csum == 0u ? "OK" : "BAD", csum);
    for (unsigned row = 0; row < RDNA4DR_EDID_BLOCK; row += 16u) {
        printf("  %02x:", row);
        for (unsigned c = 0; c < 16u; ++c) {
            printf(" %02x", edid[row + c]);
        }
        printf("\n");
    }
    return csum == 0u ? 0 : 3;
}

static int accel_scdcread(const char *line_arg, const char *off_arg, const char *len_arg) {
    uint64_t line = 0, off = 0, len = 1ull;
    if (!parse_u64_strict(line_arg, &line) || !parse_u64_strict(off_arg, &off) ||
        (len_arg && !parse_u64_strict(len_arg, &len)) ||
        !rdna4dr_ddc_line_ok((uint32_t)line) ||
        !rdna4dr_scdc_range_ok((uint32_t)off, (uint32_t)len)) {
        fprintf(stderr, "usage: garnettest accel scdcread <line 2|3> <off 0..0x5f> [len 1..16]\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 13u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(RDNA4DR_ACT_SCDCREAD,
                            rdna4dr_scdc_arg((uint32_t)line, (uint32_t)off, (uint32_t)len),
                            out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel scdcread: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    const uint32_t st = (uint32_t)(out[0] & 0xFFull);
    if (st != RDNA4DR_OK) {
        fprintf(stderr, "accel scdcread: status %u (%s)\n", st, rdna4dr_status_name(st));
        return 1;
    }
    uint8_t bytes[16];
    memset(bytes, 0, sizeof(bytes));
    rdna4dr_scdc_extract(out, bytes);
    printf("accel scdcread: line %" PRIu64 " off 0x%02" PRIx64 " len %" PRIu64 ":", line, off, len);
    for (uint32_t i = 0; i < (uint32_t)len; ++i) {
        printf(" %02x", bytes[i]);
    }
    printf("\n");
    for (uint32_t i = 0; i < (uint32_t)len; ++i) {
        const uint32_t reg = (uint32_t)off + i;
        if (reg == RDNA4DR_SCDC_TMDS_CONFIG) {
            printf("  TMDS_Config (0x20)   : 0x%02x (scrambling=%s, clock_ratio=%s)\n",
                   bytes[i],
                   rdna4dr_scdc_scrambling_enabled(bytes[i]) ? "ENABLED" : "off",
                   rdna4dr_scdc_ratio_by_40(bytes[i]) ? "1/40" : "1/10");
        } else if (reg == RDNA4DR_SCDC_STATUS_FLAGS) {
            printf("  Status_Flags_0 (0x40): 0x%02x (clk=%d ch0=%d ch1=%d ch2=%d locked=%s)\n",
                   bytes[i],
                   rdna4dr_scdc_clock_detected(bytes[i]),
                   rdna4dr_scdc_ch_locked(bytes[i], 0u),
                   rdna4dr_scdc_ch_locked(bytes[i], 1u),
                   rdna4dr_scdc_ch_locked(bytes[i], 2u),
                   rdna4dr_scdc_locked(bytes[i]) ? "YES" : "no");
        }
    }
    return 0;
}

static int accel_dmubring(const char *page_arg) {
    uint64_t page = 0;
    if (page_arg && (!parse_u64_strict(page_arg, &page) || !rdna4dr_dmub_arg_ok(page))) {
        fprintf(stderr, "usage: garnettest accel dmubring [0|1..25|0x80]\n");
        return 2;
    }
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 13u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(RDNA4DR_ACT_DMUBRING, page, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dmubring: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    const uint32_t st = (uint32_t)(out[0] & 0xFFull);
    if (st != RDNA4DR_OK) {
        fprintf(stderr, "accel dmubring: status %u (%s)\n", st, rdna4dr_status_name(st));
        return 1;
    }
    if (page == RDNA4DR_DMUB_PAGE_SCRATCH) {
        const uint32_t n = (uint32_t)((out[0] >> 8) & 0xFFull);
        printf("accel dmubring scratch (%u regs):\n", n);
        for (uint32_t i = 0; i < n && i < RDNA4DR_DMUB_SCRATCH_COUNT; ++i) {
            const uint32_t val = (uint32_t)(out[1u + i / 2u] >> (32u * (i & 1u)));
            printf("  SCRATCH%-2u = 0x%08x\n", i, val);
        }
        return 0;
    }
    if (page == 0ull) {
        const uint32_t flags = (uint32_t)((out[0] >> 24) & 0xFFull);
        const uint32_t ncmd = (uint32_t)(out[0] >> 32);
        const uint32_t base = (uint32_t)(out[3] & 0xFFFFFFFFull);
        const uint32_t rsz = (uint32_t)(out[3] >> 32);
        const uint32_t wptr = (uint32_t)(out[4] & 0xFFFFFFFFull);
        const uint32_t rptr = (uint32_t)(out[4] >> 32);
        printf("accel dmubring summary: enabled=%u reset=%u fw=%u mbox=%u bar0=%u sane=%u ncmd=%u\n",
               flags & 1u, (flags >> 1) & 1u, (flags >> 2) & 1u,
               (flags >> 3) & 1u, (flags >> 4) & 1u, (flags >> 5) & 1u, ncmd);
        printf("  inbox base=0x%08x size=0x%x wptr=0x%x rptr=0x%x ring_mc=0x%" PRIx64 "\n",
               base, rsz, wptr, rptr, out[6]);
        return 0;
    }
    const uint32_t hdr = (uint32_t)(out[1] & 0xFFFFFFFFull);
    const struct rdna4dr_dmub_hdr dh = rdna4dr_dmub_decode(hdr);
    printf("accel dmubring slot %" PRIu64 ": hdr=0x%08x type=%u (%s) sub=%u (%s) bytes=%u\n",
           page, hdr, dh.type, rdna4dr_dmub_type_name(dh.type),
           dh.sub_type, rdna4dr_dmub_subtype_name(dh.type, dh.sub_type), dh.payload_bytes);
    return 0;
}

static int dump_census_page(uint32_t pg) {
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 13u;
    kern_return_t kr = KERN_SUCCESS;
    if (invoke_accel_action(RDNA4DR_ACT_DISPCENSUS, (uint64_t)pg, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dispcensus %u: call failed (0x%x)\n", pg, (unsigned)kr);
        return 1;
    }
    const uint32_t st = (uint32_t)(out[0] & 0xFFull);
    if (st != RDNA4DR_OK) {
        fprintf(stderr, "accel dispcensus %u: status %u (%s)\n", pg, st, rdna4dr_status_name(st));
        return 1;
    }
    const uint32_t n = (uint32_t)((out[0] >> 16) & 0xFFull);
    printf("accel dispcensus page %u (%u regs):\n", pg, n);
    for (uint32_t i = 0; i < n; ++i) {
        const struct rdna4dr_reg *reg = rdna4dr_census_reg(pg, i);
        const uint32_t val = (uint32_t)(out[1u + i / 2u] >> (32u * (i & 1u)));
        if (reg) {
            printf("  %-48s (base %u, abs 0x%05x) = 0x%08x\n",
                   reg->name, reg->base_idx, rdna4dr_census_abs(reg->base_idx, reg->off), val);
        } else {
            printf("  [%2u] = 0x%08x\n", i, val);
        }
    }
    fflush(stdout);
    return 0;
}

static int accel_dispcensus(const char *arg) {
    if (!arg) {
        int rc = 0;
        for (uint32_t pg = 0; pg < RDNA4DR_CENSUS_PAGES && rc == 0; ++pg) {
            rc = dump_census_page(pg);
        }
        return rc;
    }
    if (strcmp(arg, "dpwatch") == 0) {
        return dump_census_page(RDNA4DR_CENSUS4_PAGE);
    }
    if (strcmp(arg, "plane") == 0) {
        int rc = 0;
        for (uint32_t pg = RDNA4DR_CENSUS4_PAGE; pg <= RDNA4DR_CENSUS6_PAGE && rc == 0; ++pg) {
            rc = dump_census_page(pg);
        }
        return rc;
    }
    if (strcmp(arg, "mona") == 0) {
        int rc = 0;
        for (uint32_t pg = RDNA4DR_CENSUS7_FIRST_PAGE; pg < RDNA4DR_CENSUS_ALL_PAGES && rc == 0; ++pg) {
            rc = dump_census_page(pg);
        }
        return rc;
    }
    uint64_t pg = 0;
    if (!parse_u64_strict(arg, &pg) || !rdna4dr_census_arg_ok(pg)) {
        fprintf(stderr, "usage: garnettest accel dispcensus [0..%u|dpwatch|plane|mona]\n",
                RDNA4DR_CENSUS_ALL_PAGES - 1u);
        return 2;
    }
    return dump_census_page((uint32_t)pg);
}

static int fetch_region4_words(uint32_t off, uint32_t dwords, uint32_t *dst, uint64_t *base_out) {
    const uint32_t pages = rdna4dr_r4_pages_for(dwords);
    for (uint32_t pg = 0; pg < pages; ++pg) {
        uint64_t out[GARNET_SCALAR_OUT_MAX];
        uint32_t cnt = 13u;
        kern_return_t kr = KERN_SUCCESS;
        if (invoke_accel_action(RDNA4DR_ACT_REGION4READ,
                                rdna4dr_r4_arg(off, dwords, pg),
                                out, &cnt, &kr) != 0) {
            fprintf(stderr, "accel region4read: call failed (kr=0x%x)\n", (unsigned)kr);
            return -1;
        }
        const uint32_t st = (uint32_t)(out[0] & 0xFFull);
        if (st != RDNA4DR_OK) {
            fprintf(stderr, "accel region4read: status %u (%s)\n", st, rdna4dr_status_name(st));
            return -1;
        }
        if (pg == 0u && base_out) {
            *base_out = out[1];
        }
        (void)rdna4dr_r4_extract(out, pg, dst);
    }
    return 0;
}

static void print_dword_rows(uint32_t base_off, const uint32_t *words, uint32_t count) {
    bool skipping = false;
    for (uint32_t i = 0; i < count; i += 4u) {
        bool all_zero = true;
        for (uint32_t j = 0; j < 4u && (i + j) < count; ++j) {
            if (words[i + j] != 0u) {
                all_zero = false;
                break;
            }
        }
        if (all_zero) {
            if (!skipping) {
                printf("  ...\n");
                skipping = true;
            }
            continue;
        }
        skipping = false;
        printf("  +0x%04x:", base_off + i * 4u);
        for (uint32_t j = 0; j < 4u && (i + j) < count; ++j) {
            printf(" %08x", words[i + j]);
        }
        printf("\n");
    }
}

static int accel_region4read(const char *off_arg, const char *dw_arg) {
    uint64_t off = 0, dw = 16ull;
    if (!parse_u64_strict(off_arg, &off) ||
        (dw_arg && !parse_u64_strict(dw_arg, &dw)) ||
        !rdna4dr_r4_range_ok(off, dw)) {
        fprintf(stderr, "usage: garnettest accel region4read <4B-offset 0..0xfffc> [dwords 1..64]\n");
        return 2;
    }
    uint32_t words[RDNA4DR_R4_MAX_DWORDS];
    memset(words, 0, sizeof(words));
    uint64_t base = 0;
    if (fetch_region4_words((uint32_t)off, (uint32_t)dw, words, &base) != 0) {
        return 1;
    }
    printf("accel region4read: base=0x%" PRIx64 " off=0x%04" PRIx64 " dwords=%" PRIu64 "\n",
           base, off, dw);
    print_dword_rows((uint32_t)off, words, (uint32_t)dw);
    return 0;
}

static int accel_region4dump(void) {
    static const struct {
        const char *label;
        uint32_t off;
        uint32_t dwords;
    } kSections[] = {
        { "VBIOS ring state", 0x3100u, 16u },
        { "Mode block",       0x4C00u, 128u },
        { "Display context0", 0x6000u, 128u },
        { "Display context1", 0x6800u, 128u },
        { "Display context2", 0x7000u, 128u },
        { "Display context3", 0x7800u, 128u },
    };
    uint64_t base = 0;
    for (size_t s = 0; s < sizeof(kSections) / sizeof(kSections[0]); ++s) {
        uint32_t buf[128];
        memset(buf, 0, sizeof(buf));
        uint32_t done = 0;
        while (done < kSections[s].dwords) {
            uint32_t step = kSections[s].dwords - done;
            if (step > RDNA4DR_R4_MAX_DWORDS) {
                step = RDNA4DR_R4_MAX_DWORDS;
            }
            if (fetch_region4_words(kSections[s].off + done * 4u, step, buf + done, &base) != 0) {
                return 1;
            }
            done += step;
        }
        printf("== %s (+0x%04x, base 0x%" PRIx64 ") ==\n",
               kSections[s].label, kSections[s].off, base);
        print_dword_rows(kSections[s].off, buf, kSections[s].dwords);
    }
    return 0;
}

/* ---- VCN5 runtime control (action 116) ---------------------------------- */

static void print_vcnctl_usage(void) {
    fprintf(stderr,
            "usage: garnettest accel vcnctl <subcmd>\n"
            "  status\n"
            "  prefix <0..3>\n"
            "  workload <0|1|off|on>\n"
            "  vt <0|1|off|on>\n"
            "  vtxpc <0|1|off|on>\n"
            "  probe [0|1|fence|prefix]\n"
            "  appsel [dump|reset]\n"
            "  vtdeny add <name> | remove <name> | clear | list [0..7] | sync [path]\n");
}

static void print_vcnctl_status(const uint64_t out[GARNET_SCALAR_OUT_MAX]) {
    static const char *const kPrefixLabels[4] = {
        "0 (39-dw@Eng17)",
        "1 (24-dw@Eng17)",
        "2 (24-dw@Eng0/1)",
        "3 (0-dw clean / 24-dw@Eng0/1)"
    };
    const uint64_t packed = out[0];
    const uint64_t pool = out[12];
    printf("  S_prefix                : %s\n", kPrefixLabels[packed & 3ull]);
    printf("  S_workload              : %" PRIu64 " (SMU video mask active: %" PRIu64 ")\n",
           (packed >> 2) & 1ull, (packed >> 5) & 1ull);
    printf("  S_vt_enable             : %" PRIu64 " (RDNA4N_INFO_VT_ENABLED)\n",
           (packed >> 3) & 1ull);
    printf("  S_vt_xpc_mmap           : %" PRIu64 " (VTDecoderXPCService mmap hook)\n",
           (packed >> 4) & 1ull);
    printf("  VT denylist entries     : %" PRIu64 " (hits: %" PRIu64 ")\n",
           (packed >> 8) & 0xFFull, out[11]);
    printf("  VCN probe mask / DPG    : 0x%" PRIx64 " / %" PRIu64 "\n",
           (packed >> 16) & 0xFFull, (packed >> 24) & 1ull);
    printf("  user emitted / retired  : %" PRIu64 " / %" PRIu64 "\n", out[1], out[2]);
    printf("  prefix full/trim/zero   : %" PRIu64 " / %" PRIu64 " / %" PRIu64 " (cntl repairs: %" PRIu64 ")\n",
           out[3], out[4], out[5], out[6]);
    printf("  SMU workload sets/errs  : %" PRIu64 " / %" PRIu64 "\n", out[7], out[8]);
    printf("  mmap hook allows/vtxpc  : %" PRIu64 " / %" PRIu64 "\n", out[9], out[10]);
    printf("  VMID pool r/b/f/u       : %" PRIu64 " / %" PRIu64 " / %" PRIu64 " / %" PRIu64 "\n",
           pool & 0xFFFFull, (pool >> 16) & 0xFFFFull,
           (pool >> 32) & 0xFFFFull, (pool >> 48) & 0xFFFFull);
}

static int accel_vcnctl(const char *sub, const char *arg2, const char *arg3) {
    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 13u;
    kern_return_t kr = KERN_SUCCESS;

    if (!sub || strcmp(sub, "status") == 0) {
        if (arg2) { print_vcnctl_usage(); return 2; }
        if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                garnet_vcnctl_pack(GARNET_VCNCTL_STATUS, 0ull),
                                out, &cnt, &kr) != 0) {
            fprintf(stderr, "accel vcnctl status: call failed (0x%x)\n", (unsigned)kr);
            return 1;
        }
        printf("accel vcnctl status:\n");
        print_vcnctl_status(out);
        return 0;
    }

    if (strcmp(sub, "prefix") == 0) {
        uint64_t mode = 0;
        if (!arg2 || arg3 || !parse_u64_strict(arg2, &mode) || mode > 3ull) {
            print_vcnctl_usage();
            return 2;
        }
        if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                garnet_vcnctl_pack(GARNET_VCNCTL_PREFIX, mode),
                                out, &cnt, &kr) != 0) {
            fprintf(stderr, "accel vcnctl prefix: call failed (0x%x)\n", (unsigned)kr);
            return 1;
        }
        printf("accel vcnctl prefix %" PRIu64 ":\n", mode);
        print_vcnctl_status(out);
        return 0;
    }

    if (strcmp(sub, "workload") == 0 || strcmp(sub, "vt") == 0 || strcmp(sub, "vtxpc") == 0) {
        uint64_t flag = 0;
        if (!arg2 || arg3 || !parse_bool_token(arg2, &flag)) {
            print_vcnctl_usage();
            return 2;
        }
        const uint32_t code = (strcmp(sub, "workload") == 0) ? GARNET_VCNCTL_WORKLOAD
                            : (strcmp(sub, "vt") == 0)       ? GARNET_VCNCTL_VT_ENABLE
                                                             : GARNET_VCNCTL_VT_XPC_MMAP;
        if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                garnet_vcnctl_pack(code, flag),
                                out, &cnt, &kr) != 0) {
            fprintf(stderr, "accel vcnctl %s: call failed (0x%x)\n", sub, (unsigned)kr);
            return 1;
        }
        printf("accel vcnctl %s %" PRIu64 ":\n", sub, flag);
        print_vcnctl_status(out);
        return 0;
    }

    if (strcmp(sub, "probe") == 0) {
        uint64_t mode = GARNET_VCN_PROBE_FENCE_ONLY;
        if (arg3) { print_vcnctl_usage(); return 2; }
        if (arg2) {
            if (strcmp(arg2, "0") == 0 || strcmp(arg2, "fence") == 0) {
                mode = GARNET_VCN_PROBE_FENCE_ONLY;
            } else if (strcmp(arg2, "1") == 0 || strcmp(arg2, "prefix") == 0) {
                mode = GARNET_VCN_PROBE_PREFIX_FENCE;
            } else {
                print_vcnctl_usage();
                return 2;
            }
        }
        cnt = 12u;
        if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                garnet_vcnctl_pack(GARNET_VCNCTL_VCN_PROBE, mode),
                                out, &cnt, &kr) != 0) {
            fprintf(stderr, "accel vcnctl probe: call failed (0x%x)\n", (unsigned)kr);
            return 1;
        }
        printf("accel vcnctl probe (%s, prefix=%" PRIu64 ", eng=%" PRIu64 "):\n",
               mode ? "prefix+fence" : "fence-only",
               (out[11] >> 8) & 0xFFull, (out[11] >> 16) & 0xFFull);
        printf("  result / completed      : 0x%" PRIx64 " / %" PRIu64 " of %u\n",
               out[0], out[1], GARNET_VCN_PROBE_ITERS);
        printf("  latency p50/p95/max us  : %" PRIu64 " / %" PRIu64 " / %" PRIu64 " (stalls >20ms: %" PRIu64 ")\n",
               out[2], out[3], out[4], out[5]);
        printf("  MMHUB ENG0  req/ack     : 0x%" PRIx64 " / 0x%" PRIx64 "\n",
               out[6] & 0xFFFFFFFFull, out[6] >> 32);
        printf("  MMHUB ENG1  req/ack     : 0x%" PRIx64 " / 0x%" PRIx64 "\n",
               out[7] & 0xFFFFFFFFull, out[7] >> 32);
        printf("  MMHUB ENG17 req/ack     : 0x%" PRIx64 " / 0x%" PRIx64 "\n",
               out[8] & 0xFFFFFFFFull, out[8] >> 32);
        printf("  MMHUB fault status/addr : 0x%" PRIx64 ":0x%" PRIx64 " / 0x%" PRIx64 ":0x%" PRIx64 "\n",
               out[9] & 0xFFFFFFFFull, out[9] >> 32,
               out[10] & 0xFFFFFFFFull, out[10] >> 32);
        return out[0] == 0ull ? 0 : 3;
    }

    if (strcmp(sub, "appsel") == 0) {
        uint64_t reset = 0;
        if (arg3) { print_vcnctl_usage(); return 2; }
        if (arg2) {
            if (strcmp(arg2, "0") == 0 || strcmp(arg2, "dump") == 0) {
                reset = 0ull;
            } else if (strcmp(arg2, "1") == 0 || strcmp(arg2, "reset") == 0) {
                reset = 1ull;
            } else {
                print_vcnctl_usage();
                return 2;
            }
        }
        cnt = 3u;
        if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                garnet_vcnctl_pack(GARNET_VCNCTL_APP_SEL_STATS, reset),
                                out, &cnt, &kr) != 0) {
            fprintf(stderr, "accel vcnctl appsel: call failed (0x%x)\n", (unsigned)kr);
            return 1;
        }
        printf("accel vcnctl appsel (%s): BOCREATE_APP=%" PRIu64 " IMPORT_APP=%" PRIu64 " BUFCOPY_APP=%" PRIu64 "\n",
               reset ? "reset" : "dump", out[0], out[1], out[2]);
        return 0;
    }

    if (strcmp(sub, "vtdeny") == 0) {
        if (!arg2) { print_vcnctl_usage(); return 2; }
        cnt = 12u;
        if (strcmp(arg2, "clear") == 0) {
            if (arg3) { print_vcnctl_usage(); return 2; }
            if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                    garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_CLEAR, 0ull),
                                    out, &cnt, &kr) != 0) {
                fprintf(stderr, "accel vcnctl vtdeny clear: call failed (0x%x)\n", (unsigned)kr);
                return 1;
            }
            printf("accel vcnctl vtdeny clear: entries=%" PRIu64 "/%" PRIu64 "\n", out[1], out[3]);
            return 0;
        }
        if (strcmp(arg2, "add") == 0 || strcmp(arg2, "remove") == 0) {
            if (!arg3 || arg3[0] == '\0') { print_vcnctl_usage(); return 2; }
            const uint64_t key = garnet_vt_proc_key(arg3);
            const uint32_t op = (strcmp(arg2, "add") == 0)
                                    ? GARNET_VCNCTL_VT_DENY_ADD
                                    : GARNET_VCNCTL_VT_DENY_REM;
            if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                    garnet_vcnctl_pack(op, key),
                                    out, &cnt, &kr) != 0) {
                fprintf(stderr, "accel vcnctl vtdeny %s: call failed (0x%x)\n", arg2, (unsigned)kr);
                return 1;
            }
            printf("accel vcnctl vtdeny %s \"%s\" (key=0x%" PRIx64 "): code=%" PRIu64 " entries=%" PRIu64 "/%" PRIu64 "\n",
                   arg2, arg3, key, out[0], out[1], out[3]);
            return (out[0] == 0ull || out[0] == 3ull || out[0] == 4ull) ? 0 : 3;
        }
        if (strcmp(arg2, "list") == 0) {
            uint64_t pg_lo = 0, pg_hi = GARNET_VT_DENY_PAGES - 1u;
            if (arg3) {
                if (!parse_u64_strict(arg3, &pg_lo) || pg_lo >= GARNET_VT_DENY_PAGES) {
                    print_vcnctl_usage();
                    return 2;
                }
                pg_hi = pg_lo;
            }
            for (uint64_t pg = pg_lo; pg <= pg_hi; ++pg) {
                if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                        garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_LIST, pg),
                                        out, &cnt, &kr) != 0) {
                    fprintf(stderr, "accel vcnctl vtdeny list: call failed (0x%x)\n", (unsigned)kr);
                    return 1;
                }
                if (pg == pg_lo) {
                    printf("accel vcnctl vtdeny list: entries=%" PRIu64 "/%" PRIu64 "\n",
                           out[1], out[3]);
                }
                for (unsigned i = 0; i < GARNET_VT_DENY_PER_PAGE; ++i) {
                    const uint64_t k = out[4u + i];
                    if (arg3 || k != 0ull) {
                        printf("  slot %2" PRIu64 " : 0x%" PRIx64 "\n",
                               pg * GARNET_VT_DENY_PER_PAGE + i, k);
                    }
                }
            }
            return 0;
        }
        if (strcmp(arg2, "sync") == 0) {
            const char *path = arg3 ? arg3 : "/private/tmp/garnet-vt-deny";
            FILE *fp = fopen(path, "r");
            if (!fp) {
                fprintf(stderr, "accel vcnctl vtdeny sync: cannot open \"%s\"\n", path);
                return 1;
            }
            if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                    garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_CLEAR, 0ull),
                                    out, &cnt, &kr) != 0) {
                fclose(fp);
                fprintf(stderr, "accel vcnctl vtdeny sync: clear failed (0x%x)\n", (unsigned)kr);
                return 1;
            }
            char line[256];
            unsigned added = 0;
            while (fgets(line, (int)sizeof(line), fp) != NULL) {
                char *p = line;
                while (*p == ' ' || *p == '\t') ++p;
                size_t len = strlen(p);
                while (len > 0u && (p[len - 1u] == '\n' || p[len - 1u] == '\r' ||
                                    p[len - 1u] == ' ' || p[len - 1u] == '\t')) {
                    p[--len] = '\0';
                }
                if (len == 0u || p[0] == '#') continue;
                const uint64_t key = garnet_vt_proc_key(p);
                if (key == 0ull) continue;
                if (invoke_accel_action(GARNET_ACT_VCN_CONTROL,
                                        garnet_vcnctl_pack(GARNET_VCNCTL_VT_DENY_ADD, key),
                                        out, &cnt, &kr) != 0) {
                    fclose(fp);
                    fprintf(stderr, "accel vcnctl vtdeny sync: add failed (0x%x)\n", (unsigned)kr);
                    return 1;
                }
                added++;
            }
            fclose(fp);
            printf("accel vcnctl vtdeny sync \"%s\": synced %u entries (active=%" PRIu64 "/%" PRIu64 ")\n",
                   path, added, out[1], out[3]);
            return 0;
        }
    }

    print_vcnctl_usage();
    return 2;
}

static int parse_size_arg(const char *s, uint32_t *out_bytes) {
    if (!s || !*s || !out_bytes) return 0;
    char *end = NULL;
    unsigned long long val = strtoull(s, &end, 0);
    if (!end || end == s || val == 0ull) return 0;
    uint64_t mult = 1ull;
    if (*end == 'k' || *end == 'K') {
        mult = 1024ull;
        ++end;
    } else if (*end == 'm' || *end == 'M') {
        mult = 1024ull * 1024ull;
        ++end;
    }
    if (*end != '\0') return 0;
    if (val > (4ull * 1024ull * 1024ull) / mult) return 0;
    *out_bytes = (uint32_t)(val * mult);
    return 1;
}

static const char *dma_mode_label(uint32_t mode) {
    switch (mode) {
        case 0u: return "off-no-iommu";
        case 1u: return "active-system";
        case 2u: return "active-device";
        case 3u: return "refused-killswitch";
        default: return "unknown";
    }
}

static int accel_dmastat(const char *arg) {
    uint64_t p0[GARNET_SCALAR_OUT_MAX];
    uint64_t p1[GARNET_SCALAR_OUT_MAX];
    uint64_t p2[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 8u;
    kern_return_t kr = KERN_SUCCESS;

    if (arg && strcmp(arg, "reset") == 0) {
        if (invoke_accel_action(GARNET_ACT_DMA_STAT, 0xFFFFFFFFull, p0, &cnt, &kr) != 0) {
            fprintf(stderr, "accel dmastat reset: call failed (0x%x)\n", (unsigned)kr);
            return 1;
        }
        printf("accel dmastat: counters reset\n");
        return 0;
    }
    if (arg) {
        fprintf(stderr, "usage: garnettest accel dmastat [reset]\n");
        return 2;
    }

    cnt = 8u;
    if (invoke_accel_action(GARNET_ACT_DMA_STAT, 0ull, p0, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dmastat page 0: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    cnt = 8u;
    if (invoke_accel_action(GARNET_ACT_DMA_STAT, 1ull, p1, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dmastat page 1: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }
    cnt = 8u;
    if (invoke_accel_action(GARNET_ACT_DMA_STAT, 2ull, p2, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dmastat page 2: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }

    const uint32_t active      = (uint32_t)(p0[0] & 1ull);
    const uint32_t domainBound = (uint32_t)((p0[0] >> 1) & 1ull);
    const uint32_t mode        = (uint32_t)((p0[0] >> 8) & 0xFFull);
    const uint32_t lruEntries  = (uint32_t)(p2[4] & 0xFFFFull);
    const uint32_t gartTotal   = (uint32_t)((p2[4] >> 16) & 0xFFFFull);
    const uint32_t gartInUse   = (uint32_t)((p2[4] >> 32) & 0xFFFFull);
    const uint64_t lruTotal    = p2[0] + p2[1];
    const double hitPct        = (lruTotal > 0ull) ? (100.0 * (double)p2[0] / (double)lruTotal) : 0.0;

    printf("accel dmastat:\n");
    printf("  AppleVTD / IOMMU        : active=%u domainBound=%u mode=%s s3Epoch=%" PRIu64 "\n",
           active, domainBound, dma_mode_label(mode), p1[7]);
    printf("  Persistent Mappings     : active=%" PRIu64 " (%" PRIu64 " KiB) quarantined=%" PRIu64 " (%" PRIu64 " KiB)\n",
           p0[1], p2[5] >> 10, p2[6], p2[7] >> 10);
    printf("  Readbacks               : total=%" PRIu64 " directIOVA=%" PRIu64 " bounceFallback=%" PRIu64 " fail=%" PRIu64 "\n",
           p0[2], p0[4], p0[5], p0[3]);
    printf("  SDMA Copy Latency       : total=%.3f ms p50=%.2f us p95=%.2f us\n",
           (double)p1[0] / 1e6, (double)p1[1] / 1e3, (double)p1[2] / 1e3);
    printf("  CPU Bounce Latency      : total=%.3f ms p50=%.2f us p95=%.2f us\n",
           (double)p1[3] / 1e6, (double)p1[4] / 1e3, (double)p1[5] / 1e3);
    printf("  VMID 0 GART & TLB       : slots=%u/%u tlbFlush=%" PRIu64 " tlbSkipped=%" PRIu64 " vmFault=%" PRIu64 "\n",
           gartInUse, gartTotal, p0[6], p1[6], p0[7]);
    printf("  IOVA LRU Cache          : entries=%u bytes=%" PRIu64 " KiB hits=%" PRIu64 " misses=%" PRIu64 " (%.1f%%) evictions=%" PRIu64 "\n",
           lruEntries, p2[3] >> 10, p2[0], p2[1], hitPct, p2[2]);
    return 0;
}

static int accel_dmabench(int argc, char **argv) {
    uint32_t iters = 12288u;
    uint32_t size_bytes = 4096u;
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            uint64_t v = 0ull;
            if (!parse_u64_strict(argv[++i], &v) || v == 0ull || v > 65536ull) {
                fprintf(stderr, "usage: garnettest accel dmabench [--iters 1..65536] [--size 4k..4m]\n");
                return 2;
            }
            iters = (uint32_t)v;
        } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &size_bytes)) {
                fprintf(stderr, "usage: garnettest accel dmabench [--iters 1..65536] [--size 4k..4m]\n");
                return 2;
            }
        } else {
            fprintf(stderr, "usage: garnettest accel dmabench [--iters 1..65536] [--size 4k..4m]\n");
            return 2;
        }
    }

    uint64_t out[GARNET_SCALAR_OUT_MAX];
    uint32_t cnt = 8u;
    kern_return_t kr = KERN_SUCCESS;
    const uint64_t packed = ((uint64_t)size_bytes << 32) | (uint64_t)iters;
    if (invoke_accel_action(GARNET_ACT_DMA_BENCH, packed, out, &cnt, &kr) != 0) {
        fprintf(stderr, "accel dmabench: call failed (0x%x)\n", (unsigned)kr);
        return 1;
    }

    const double total_ms = (double)out[0] / 1e6;
    const double avg_us   = (out[3] > 0ull) ? ((double)out[0] / (double)out[3] / 1e3) : 0.0;
    const double p50_us   = (double)out[1] / 1e3;
    const double p95_us   = (double)out[2] / 1e3;
    const double bw_mbs   = (out[0] > 0ull)
                                ? (((double)out[3] * (double)size_bytes / (1024.0 * 1024.0)) /
                                   ((double)out[0] / 1e9))
                                : 0.0;
    printf("accel dmabench (iters=%u, size=%u B):\n", iters, size_bytes);
    printf("  completed / failed      : %" PRIu64 " / %" PRIu64 "\n", out[3], out[4]);
    printf("  total / avg / p50 / p95 : %.3f ms / %.2f us / %.2f us / %.2f us (%.1f MiB/s)\n",
           total_ms, avg_us, p50_us, p95_us, bw_mbs);
    printf("  IOVA hits / TLB flushes : %" PRIu64 " / %" PRIu64 " (bounceFallback=%" PRIu64 ")\n",
           out[5], out[6], out[7]);
    return (out[4] == 0ull && out[3] == iters) ? 0 : 1;
}

static int dispatch_accel(int argc, char **argv) {
    const char *sub = arg_at(argc, argv, 2);
    if (!sub) {
        sub = "pipestat";
    }
    const char *a1 = arg_at(argc, argv, 3);
    const char *a2 = arg_at(argc, argv, 4);
    const char *a3 = arg_at(argc, argv, 5);

    if (strcmp(sub, "vramstat") == 0)    return accel_vramstat(a1);
    if (strcmp(sub, "vrampool") == 0)    return accel_vrampool();
    if (strcmp(sub, "barinfo") == 0)     return accel_barinfo();
    if (strcmp(sub, "bartest") == 0)     return accel_bartest(a1);
    if (strcmp(sub, "pipestat") == 0)    return accel_pipestat();
    if (strcmp(sub, "dcnstate") == 0)    return accel_dcnstate(a1);
    if (strcmp(sub, "sdmadcc") == 0)     return accel_sdmadcc(a1);
    if (strcmp(sub, "ddcread") == 0)     return accel_ddcread(a1, a2);
    if (strcmp(sub, "scdcread") == 0)    return accel_scdcread(a1, a2, a3);
    if (strcmp(sub, "dmubring") == 0)    return accel_dmubring(a1);
    if (strcmp(sub, "dispcensus") == 0)  return accel_dispcensus(a1);
    if (strcmp(sub, "region4read") == 0) return accel_region4read(a1, a2);
    if (strcmp(sub, "region4dump") == 0) return accel_region4dump();
    if (strcmp(sub, "hangstat") == 0)    return accel_hang(false, a1);
    if (strcmp(sub, "hangtest") == 0)    return accel_hang(true, a1);
    if (strcmp(sub, "sessstat") == 0)    return accel_sessstat(a1);
    if (strcmp(sub, "appallow") == 0)    return accel_appallow(a1, a2, a3);
    if (strcmp(sub, "appdeny") == 0)     return accel_appdeny(a1, a2, a3);
    if (strcmp(sub, "killswitch") == 0)  return accel_killswitch(a1);
    if (strcmp(sub, "vcnctl") == 0)      return accel_vcnctl(a1, a2, a3);
    if (strcmp(sub, "dmastat") == 0)     return accel_dmastat(a1);
    if (strcmp(sub, "dmabench") == 0)    return accel_dmabench(argc, argv);

    fprintf(stderr, "garnettest accel: unknown subcommand '%s'\n", sub);
    return 2;
}

static int run_umqstat(void) {
    uint32_t start_index = 0u;
    bool printed_header = false;
    uint32_t total_printed = 0u;

    for (uint32_t page = 0u; page < 16u; ++page) {
        struct RDNA4UmqSnapshot snap;
        memset(&snap, 0, sizeof(snap));
        uint64_t start_in = (uint64_t)start_index;
        size_t out_size = sizeof(snap);
        kern_return_t kr = IOConnectCallMethod(
            g_uc_conn, kGarnetUcGetUmqSnapshot,
            &start_in, 1u, NULL, 0u,
            NULL, NULL, &snap, &out_size);
        if (kr != KERN_SUCCESS || out_size < sizeof(snap)) {
            fprintf(stderr, "garnettest: umqstat failed (kr=0x%x, out_size=%zu)\n",
                    (unsigned)kr, out_size);
            return 1;
        }
        if (snap.abi_version != RDNA4_UMQ_SNAPSHOT_ABI_VERSION ||
            snap.entry_count > RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES) {
            fprintf(stderr, "garnettest: umqstat invalid snapshot (abi=%u, entries=%u)\n",
                    snap.abi_version, snap.entry_count);
            return 1;
        }
        if (!printed_header) {
            printf("UMQ Status: ready=%u quarantined=%u s3_quiesced=%u gang_quantum_us=%u\n",
                   (snap.flags & RDNA4_UMQ_SNAP_FLAG_READY) ? 1u : 0u,
                   (snap.flags & RDNA4_UMQ_SNAP_FLAG_QUARANTINED) ? 1u : 0u,
                   (snap.flags & RDNA4_UMQ_SNAP_FLAG_S3_QUIESCED) ? 1u : 0u,
                   snap.gang_quantum_us);
            printf("Totals: active=%u compute_mapped=%u gfx_mapped=%u tombstoned=%u unmap_unconfirmed=%u\n",
                   snap.total_active, snap.total_compute_mapped, snap.total_gfx_mapped,
                   snap.total_tombstoned, snap.total_unmap_unconfirmed);
            printf("%-4s %-4s %-5s %-7s %-6s %-6s %-4s %-6s %-10s %-10s %-10s %-7s\n",
                   "slot", "sess", "qid", "type", "pid", "mapped", "tomb", "unconf",
                   "rptr", "wptr", "lastW", "pending");
            printed_header = true;
        }
        for (uint32_t i = 0u; i < snap.entry_count; ++i) {
            const struct RDNA4UmqQueueInfo *q = &snap.entries[i];
            const bool active = (q->flags & RDNA4_UMQ_QFLAG_ACTIVE) != 0u;
            const char *type_str = !active
                                       ? "-"
                                       : (q->queue_type == 1u ? "compute"
                                                              : (q->queue_type == 0u ? "gfx" : "?"));
            uint32_t pending = 0u;
            if (active && q->ring_size_bytes >= 16384u &&
                (q->ring_size_bytes & (q->ring_size_bytes - 1u)) == 0u) {
                const uint32_t mask = (q->ring_size_bytes >> 2) - 1u;
                pending = (((uint32_t)q->wptr) - ((uint32_t)q->rptr)) & mask;
            }
            printf("%-4u %-4u %-5u %-7s %-6" PRId32 " %-6u %-4u %-6u 0x%08" PRIx64
                   " 0x%08" PRIx64 " 0x%08" PRIx64 " %-7u\n",
                   q->slot_index, q->session_slot, q->queue_id, type_str, q->pid,
                   (q->flags & RDNA4_UMQ_QFLAG_HW_MAPPED) ? 1u : 0u,
                   (q->flags & RDNA4_UMQ_QFLAG_TOMBSTONED) ? 1u : 0u,
                   (q->flags & RDNA4_UMQ_QFLAG_UNMAP_UNCONFIRMED) ? 1u : 0u,
                   q->rptr, q->wptr, q->last_observed_wptr, pending);
            ++total_printed;
        }
        if (snap.next_start_index == RDNA4_UMQ_SNAPSHOT_END ||
            snap.next_start_index <= start_index) {
            break;
        }
        start_index = snap.next_start_index;
    }
    if (total_printed == 0u) {
        printf("(no active or tombstoned UMQ slots)\n");
    }
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s <command> [args...]\n"
            "Commands:\n"
            "  info                                      Device ABI, stage, VRAM, and BAR0 summary\n"
            "  counters                                  KCQ, GFX, and VCN submission/recovery counters\n"
            "  umqstat                                   Read-only per-queue MES UMQ status (no root required)\n"
            "  reg <dword_addr>                          Read a single BAR5 MMIO register\n"
            "  regs [addr[:label] ...]                   Batch MMIO register census (argv or stdin)\n"
            "  vramread <offset> [dwords]                Read-only VRAM dword dump (1..1024 dwords)\n"
            "  log                                       Dump kernel driver log ring\n"
            "  logstream <file> [ms] [max_s] [stopfile]  Continuously stream driver log ring to file\n"
            "  metrics [repeat]                          Read SMU clocks, temperatures, power, and PCIe link\n"
            "  telemetry [--hz N] [--pmfw-hz N] [--secs N] [--out file.csv]\n"
            "  compute-profile auto|on|off               Configure SMU compute workload profile\n"
            "  accel <subcmd> [args...]                  Diagnostics: vramstat, vrampool, barinfo, bartest,\n"
            "                                            pipestat, dcnstate, sdmadcc, ddcread, scdcread,\n"
            "                                            dmubring, dispcensus, region4read, region4dump,\n"
            "                                            hangstat, hangtest, sessstat, appallow, appdeny,\n"
            "                                            killswitch, vcnctl, dmastat, dmabench\n",
            prog);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
        print_usage(argv[0]);
        return 0;
    }

    /* Validate CLI syntax before opening IOKit where deterministic usage errors are expected. */
    struct telemetry_opts telem_opts;
    if (strcmp(cmd, "telemetry") == 0) {
        if (!parse_telemetry_opts(argc, argv, &telem_opts)) {
            fprintf(stderr,
                    "usage: garnettest telemetry [--hz 1..1000] [--pmfw-hz 0..hz] [--secs 0..86400] [--out file.csv]\n");
            return 2;
        }
    } else if (strcmp(cmd, "compute-profile") == 0) {
        if (argc != 3 || !parse_compute_profile_mode(argv[2], NULL, NULL)) {
            fprintf(stderr, "usage: garnettest compute-profile auto|on|off\n");
            return 2;
        }
    } else if (strcmp(cmd, "accel") == 0 && argc > 2) {
        if (strcmp(argv[2], "bartest") == 0) {
            if (argc > 4 || !parse_bartest_mode(argc > 3 ? argv[3] : NULL, NULL)) {
                fprintf(stderr, "usage: garnettest accel bartest [0|1]\n");
                return 2;
            }
        } else if (strcmp(argv[2], "appdeny") == 0) {
            if (argc > 6 || !parse_appdeny_cli(arg_at(argc, argv, 3),
                                               arg_at(argc, argv, 4),
                                               arg_at(argc, argv, 5),
                                               NULL, NULL)) {
                fprintf(stderr,
                        "usage: garnettest accel appdeny add <name> | remove <name> | list [0..7] | clear\n");
                return 2;
            }
        }
    }

    const bool readonly_cmd = (strcmp(cmd, "umqstat") == 0);
    if ((readonly_cmd ? connect_driver_readonly_or_root() : connect_driver()) != 0) {
        return 1;
    }

    int rc = 2;
    if (strcmp(cmd, "info") == 0) {
        rc = run_info();
    } else if (strcmp(cmd, "counters") == 0) {
        rc = run_counters();
    } else if (strcmp(cmd, "umqstat") == 0) {
        rc = run_umqstat();
    } else if (strcmp(cmd, "reg") == 0 && argc == 3) {
        rc = run_reg(argv[2]);
    } else if (strcmp(cmd, "regs") == 0) {
        rc = run_regs(argc, argv);
    } else if (strcmp(cmd, "vramread") == 0 && argc >= 3 && argc <= 4) {
        rc = run_vramread(argv[2], arg_at(argc, argv, 3));
    } else if (strcmp(cmd, "log") == 0) {
        rc = run_log();
    } else if (strcmp(cmd, "logstream") == 0 && argc >= 3) {
        const char *ms_arg = arg_at(argc, argv, 3);
        const char *sec_arg = arg_at(argc, argv, 4);
        const int interval_ms = ms_arg ? atoi(ms_arg) : 1000;
        const int max_secs = sec_arg ? atoi(sec_arg) : 3600;
        rc = run_logstream(argv[2], interval_ms, max_secs, arg_at(argc, argv, 5));
    } else if (strcmp(cmd, "metrics") == 0) {
        const char *rep_arg = arg_at(argc, argv, 2);
        rc = run_metrics(rep_arg ? atoi(rep_arg) : 1);
    } else if (strcmp(cmd, "telemetry") == 0) {
        rc = run_telemetry(&telem_opts);
    } else if (strcmp(cmd, "compute-profile") == 0) {
        rc = run_compute_profile(argv[2]);
    } else if (strcmp(cmd, "accel") == 0) {
        rc = dispatch_accel(argc, argv);
    } else {
        fprintf(stderr, "garnettest: unknown command '%s'\n", cmd);
        print_usage(argv[0]);
        rc = 2;
    }

    disconnect_driver();
    return rc;
}
