/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_io_queue.cpp - Pure-logic offline tests for Metal 3 Fast I/O
 * (MTLIOCommandQueue / MTLIOFileHandle / MTLIOCommandBuffer) helpers and the
 * reused garnet_io_queue.h state machine / scheduler.
 */
#include "native/gm_native_io_queue_pure.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));     \
            g_fail++;                                                         \
            return;                                                           \
        }                                                                     \
    } while (0)

using namespace gm::native::io;

static void test_kill_switch(void) {
    CHECK(native_io_queue_enabled(nullptr), "default NULL env must be enabled");
    CHECK(native_io_queue_enabled(""), "empty env must be enabled");
    CHECK(native_io_queue_enabled("1"), "env=1 must be enabled");
    CHECK(!native_io_queue_enabled("0"), "env=0 kill-switch must disable Fast I/O");
    g_pass++;
}

static void test_compression_refusal(void) {
    int err = 0;
    const char *why = nullptr;
    CHECK(native_io_check_compression(RDNA4IO_COMP_NONE, err, why),
          "RDNA4IO_COMP_NONE must be accepted");

    const int compressed[] = {
        RDNA4IO_COMP_ZLIB,
        RDNA4IO_COMP_LZFSE,
        RDNA4IO_COMP_LZ4,
        RDNA4IO_COMP_LZMA,
        RDNA4IO_COMP_LZBITMAP,
        99,
    };
    for (int m : compressed) {
        err = 0;
        why = nullptr;
        CHECK(!native_io_check_compression(m, err, why),
              "compressed or unknown method must fail closed");
        CHECK(err == RDNA4IO_ERR_INTERNAL,
              "compressed refusal must report MTLIOErrorInternal");
        CHECK(why != nullptr && why[0] != '\0',
              "compressed refusal must provide a reason string");
    }
    g_pass++;
}

static void test_queue_descriptor_validation(void) {
    uint32_t conc = 0;
    const char *why = nullptr;

    CHECK(native_io_check_queue_desc(RDNA4IO_QUEUE_CONCURRENT, RDNA4IO_PRIO_NORMAL, 64, 0, conc, why),
          "concurrent max_conc=0 must succeed");
    CHECK(conc == RDNA4_IO_DEFAULT_CONCURRENCY,
          "max_conc=0 must clamp to default concurrency (4)");

    CHECK(native_io_check_queue_desc(RDNA4IO_QUEUE_CONCURRENT, RDNA4IO_PRIO_HIGH, 64, 64, conc, why),
          "concurrent max_conc=64 must succeed with clamp");
    CHECK(conc == RDNA4_IO_MAX_CONCURRENCY,
          "max_conc>8 must clamp to max concurrency (8)");

    CHECK(native_io_check_queue_desc(RDNA4IO_QUEUE_SERIAL, RDNA4IO_PRIO_LOW, 16, 4, conc, why),
          "serial queue descriptor must succeed");
    CHECK(conc == 1u, "serial queue effective concurrency must be 1");

    CHECK(!native_io_check_queue_desc(99, RDNA4IO_PRIO_NORMAL, 64, 4, conc, why),
          "invalid queue type must fail closed");
    CHECK(!native_io_check_queue_desc(RDNA4IO_QUEUE_CONCURRENT, 99, 64, 4, conc, why),
          "invalid priority must fail closed");
    CHECK(!native_io_check_queue_desc(RDNA4IO_QUEUE_CONCURRENT, RDNA4IO_PRIO_NORMAL, 0, 4, conc, why),
          "maxCommandBufferCount=0 must fail closed");
    g_pass++;
}

static void test_load_bounds_and_format_guards(void) {
    const char *why = nullptr;
    CHECK(native_io_check_load_bytes(1024, 64, 128, true, why),
          "valid loadBytes must succeed");
    CHECK(!native_io_check_load_bytes(1024, 64, 128, false, why),
          "loadBytes with null dst must fail");
    CHECK(!native_io_check_load_bytes(1024, 960, 128, true, why),
          "loadBytes past EOF must fail");
    CHECK(!native_io_check_load_bytes(1024, UINT64_MAX - 8, 32, true, why),
          "loadBytes offset overflow must fail");

    CHECK(native_io_check_load_buffer(1024, 128, 512, 256, 256, why),
          "valid loadBuffer must succeed");
    CHECK(!native_io_check_load_buffer(1024, 900, 512, 0, 256, why),
          "loadBuffer past EOF must fail");
    CHECK(!native_io_check_load_buffer(1024, 0, 512, 400, 256, why),
          "loadBuffer past dst length must fail");
    CHECK(!native_io_check_load_buffer(1024, 0, 512, UINT64_MAX - 4, 16, why),
          "loadBuffer dst offset overflow must fail");

    CHECK(native_io_format_allowed(false, false, 1), "color 1x must be allowed");
    CHECK(native_io_format_allowed(true, false, 1), "depth-only 1x must be allowed");
    CHECK(native_io_format_allowed(false, true, 1), "stencil-only 1x must be allowed");
    CHECK(!native_io_format_allowed(true, true, 1), "combined depth+stencil must be rejected");
    CHECK(!native_io_format_allowed(false, false, 4), "multisample > 1 must be rejected");
    g_pass++;
}

static void test_texture_plan_and_bc_alignment(void) {
    rdna4io_tex_plan_t plan = {};
    const char *why = nullptr;

    /* 2D RGBA8 sub-rect 4x3 at (2, 1) with padded sourceBytesPerRow=48. */
    CHECK(native_io_plan_texture_load(
              1024, 0, 48, 0,
              8, 8, 1, 4, 1,
              false, false, false, 4,
              0, 0,
              2, 1, 0, 4, 3, 1,
              plan, why),
          "valid 2D padded sub-rect plan must succeed");
    CHECK(plan.row_bytes == 16u && plan.row_stride == 48u &&
              plan.bh == 3u && plan.packed_bytes == 48u &&
              plan.src_span == 2u * 48u + 16u,
          "2D padded plan fields mismatch");

    /* BC 4x4 aligned must pass; unaligned origin must fail. */
    CHECK(native_io_plan_texture_load(
              4096, 0, 32, 0,
              16, 16, 1, 1, 1,
              false, false, true, 8,
              0, 0,
              4, 4, 0, 8, 8, 1,
              plan, why),
          "BC 4x4-aligned sub-rect must succeed");
    CHECK(plan.bw == 2u && plan.bh == 2u && plan.row_bytes == 16u && plan.packed_bytes == 32u,
          "BC plan block dimensions mismatch");

    CHECK(!native_io_plan_texture_load(
              4096, 0, 32, 0,
              16, 16, 1, 1, 1,
              false, false, true, 8,
              0, 0,
              2, 0, 0, 8, 8, 1,
              plan, why),
          "BC unaligned origin must fail closed");

    /* Padded src_span exceeding file_size must fail. */
    CHECK(!native_io_plan_texture_load(
              100, 0, 48, 0,
              8, 8, 1, 1, 1,
              false, false, false, 4,
              0, 0,
              0, 0, 0, 4, 3, 1,
              plan, why),
          "texture plan exceeding EOF must fail closed");

    /* Multiplication overflow must fail closed. */
    CHECK(!native_io_plan_texture_load(
              UINT64_MAX, 0, UINT64_MAX / 2, 0,
              8, 8, 1, 1, 1,
              false, false, false, 4,
              0, 0,
              0, 0, 0, 4, 4, 1,
              plan, why),
          "texture plan overflow must fail closed");
    g_pass++;
}

static int make_temp_file(const std::vector<uint8_t> &bytes, std::string &out_path) {
    char tmpl[] = "/tmp/garnet_io_q01_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    out_path = tmpl;
    size_t written = 0;
    while (written < bytes.size()) {
        ssize_t n = write(fd, bytes.data() + written, bytes.size() - written);
        if (n <= 0) {
            close(fd);
            unlink(tmpl);
            return -1;
        }
        written += static_cast<size_t>(n);
    }
    return fd;
}

static void test_pread_and_unpack_texture_rows(void) {
    /* Build 2D padded fixture: 3 rows, row_stride=48, row_bytes=16 (4 RGBA8 pixels). */
    std::vector<uint8_t> file_data(3u * 48u, 0xEEu);
    for (uint32_t y = 0; y < 3u; y++) {
        for (uint32_t x = 0; x < 16u; x++) {
            file_data[y * 48u + x] = static_cast<uint8_t>(y * 32u + x);
        }
    }
    std::string path;
    int fd = make_temp_file(file_data, path);
    CHECK(fd >= 0, "mkstemp failed");

    std::string err;
    uint8_t buf[32] = {};
    CHECK(native_io_pread_exact(fd, file_data.size(), buf, 16, 48, err),
          "pread_exact row 1 must succeed");
    CHECK(std::memcmp(buf, file_data.data() + 48, 16) == 0,
          "pread_exact payload mismatch");

    /* Truncated/EOF overrun must fail closed. */
    CHECK(!native_io_pread_exact(fd, file_data.size(), buf, 16, file_data.size() - 8, err),
          "pread_exact past EOF must fail closed");
    CHECK(!native_io_pread_exact(fd, file_data.size() + 64, buf, 16, file_data.size(), err),
          "pread_exact premature EOF must fail closed");

    /* Unpack padded 3 rows into packed 48-byte staging buffer. */
    rdna4io_tex_plan_t plan = {};
    const char *why = nullptr;
    CHECK(native_io_plan_texture_load(
              file_data.size(), 0, 48, 0,
              4, 3, 1, 1, 1,
              false, false, false, 4,
              0, 0,
              0, 0, 0, 4, 3, 1,
              plan, why),
          "plan for unpack fixture must succeed");
    uint8_t packed[48] = {};
    CHECK(native_io_unpack_texture_rows(fd, file_data.size(), plan, 0, packed, sizeof(packed), err),
          "unpack_texture_rows must succeed");
    for (uint32_t y = 0; y < 3u; y++) {
        CHECK(std::memcmp(packed + y * 16u, file_data.data() + y * 48u, 16u) == 0,
              "unpacked row data mismatch");
    }

    /* Undersized dst_capacity must fail closed. */
    CHECK(!native_io_unpack_texture_rows(fd, file_data.size(), plan, 0, packed, 47, err),
          "unpack_texture_rows with short dst_capacity must fail closed");

    close(fd);
    unlink(path.c_str());
    g_pass++;
}

static void test_command_limit_and_cancel_state(void) {
    rdna4io_cb_state_t st = {};
    rdna4io_cb_init(&st);
    rdna4io_reason_t last = RDNA4IO_OK;
    CHECK(native_io_cb_enforce_command_limit(st, RDNA4_IO_MAX_COMMANDS, last),
          "8192 commands must be accepted");
    CHECK(last == RDNA4IO_OK && st.sticky_reason == RDNA4IO_OK,
          "8192 commands must not latch error");

    rdna4io_cb_state_t st2 = {};
    rdna4io_cb_init(&st2);
    CHECK(!native_io_cb_enforce_command_limit(st2, RDNA4_IO_MAX_COMMANDS + 1u, last),
          "8193rd command must fail");
    CHECK(last == RDNA4IO_R_COMMAND_LIMIT && st2.sticky_reason == RDNA4IO_R_COMMAND_LIMIT,
          "8193rd command must latch RDNA4IO_R_COMMAND_LIMIT");

    /* Pre-commit cancel must transition to CANCELLED on commit/finish. */
    rdna4io_cb_state_t sc = {};
    rdna4io_cb_init(&sc);
    CHECK(rdna4io_cb_request_cancel(&sc) != 0, "pre-commit cancel must succeed");
    CHECK(rdna4io_cb_commit(&sc) != 0, "commit after cancel must still transition");
    CHECK(rdna4io_cb_begin_run(&sc) == 0, "cancelled buffer must not run");
    CHECK(sc.status == RDNA4IO_STATUS_CANCELLED, "cancelled buffer status must be CANCELLED");
    g_pass++;
}

static void test_scheduler_serial_and_concurrent_barrier(void) {
    /* Serial queue: reserve A, B; commit B before A -> must still pick A before B. */
    rdna4io_qsched_t qs = {};
    rdna4io_qsched_init(&qs, RDNA4IO_QUEUE_SERIAL, 4);
    uint64_t a = rdna4io_qsched_reserve(&qs, 0);
    uint64_t b = rdna4io_qsched_reserve(&qs, 0);
    CHECK(a != 0 && b != 0, "reserve A, B");
    CHECK(rdna4io_qsched_mark_committed(&qs, b) == 1, "commit B first");
    CHECK(rdna4io_qsched_pick(&qs) == 0,
          "serial must not pick B while A is uncommitted");
    CHECK(rdna4io_qsched_mark_committed(&qs, a) == 1, "commit A");
    uint64_t picked = rdna4io_qsched_pick(&qs);
    CHECK(picked == a, "serial must pick A before B");
    CHECK(rdna4io_qsched_pick(&qs) == 0,
          "serial must wait for A completion before picking B");
    rdna4io_qsched_complete(&qs, a);
    picked = rdna4io_qsched_pick(&qs);
    CHECK(picked == b, "serial must pick B after A completes");
    rdna4io_qsched_complete(&qs, b);
    rdna4io_qsched_destroy(&qs);

    /* Concurrent queue + enqueueBarrier epoch isolation + cancel_pending. */
    rdna4io_qsched_t qc = {};
    rdna4io_qsched_init(&qc, RDNA4IO_QUEUE_CONCURRENT, 4);
    uint64_t c1 = rdna4io_qsched_reserve(&qc, 0);
    rdna4io_qsched_barrier(&qc);
    uint64_t c2 = rdna4io_qsched_reserve(&qc, 0);
    uint64_t c3 = rdna4io_qsched_reserve(&qc, 0);
    CHECK(rdna4io_qsched_mark_committed(&qc, c2) == 1, "commit post-barrier c2");
    CHECK(rdna4io_qsched_pick(&qc) == 0,
          "post-barrier c2 must wait for pre-barrier c1");
    CHECK(rdna4io_qsched_mark_committed(&qc, c1) == 1, "commit pre-barrier c1");
    picked = rdna4io_qsched_pick(&qc);
    CHECK(picked == c1, "pre-barrier c1 must be picked first");
    CHECK(rdna4io_qsched_cancel_pending(&qc, c1) == 0,
          "running slot must not cancel_pending");
    CHECK(rdna4io_qsched_cancel_pending(&qc, c3) == 1,
          "unstarted slot must cancel_pending");
    CHECK(rdna4io_qsched_pick(&qc) == 0,
          "c2 must wait until c1 completes");
    rdna4io_qsched_complete(&qc, c1);
    picked = rdna4io_qsched_pick(&qc);
    CHECK(picked == c2, "c2 must run after c1 completes");
    rdna4io_qsched_complete(&qc, c2);
    rdna4io_qsched_destroy(&qc);
    g_pass++;
}

int main(void) {
    test_kill_switch();
    test_compression_refusal();
    test_queue_descriptor_validation();
    test_load_bounds_and_format_guards();
    test_texture_plan_and_bc_alignment();
    test_pread_and_unpack_texture_rows();
    test_command_limit_and_cancel_state();
    test_scheduler_serial_and_concurrent_barrier();
    std::printf("test_native_m3_io_queue: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
