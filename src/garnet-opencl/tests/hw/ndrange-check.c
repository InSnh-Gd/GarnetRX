/* Runs ndrange.cl and ndrange_reqd.cl on the first OpenCL GPU and compares every value.
 * Build: make -C src/garnet-opencl test (the binary is left in the test build directory).
 * Usage: ndrange-check <directory holding the .cl files>, with clspv installed for the library.
 * Exit status: 0 all cases matched, 1 wrong results or an unexpected error, 2 setup failed. */
#include "../../garnet_cl_types.h"
#include "ndrange_expect.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cl_context g_ctx;
static cl_command_queue g_queue;
static cl_device_id g_dev;
static int g_failures;

static void check(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "setup failed: %s\n", what);
        exit(2);
    }
}

static cl_program build(const char *dir, const char *file) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    FILE *fp = fopen(path, "rb");
    check(fp != NULL, path);
    static char source[16384];
    const size_t len = fread(source, 1u, sizeof(source) - 1u, fp);
    fclose(fp);
    source[len] = '\0';
    const char *text = source;
    cl_int err = 0;
    cl_program prog = clCreateProgramWithSource(g_ctx, 1u, &text, &len, &err);
    check(prog != NULL, "clCreateProgramWithSource");
    if (clBuildProgram(prog, 1u, &g_dev, "-cl-std=CL1.2", NULL, NULL) != CL_SUCCESS) {
        static char log[4096];
        clGetProgramBuildInfo(prog, g_dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, NULL);
        fprintf(stderr, "%s: %s\n", file, log);
        check(0, "clBuildProgram");
    }
    return prog;
}

static cl_mem buffer(size_t bytes, const void *init) {
    cl_int err = 0;
    cl_mem m = clCreateBuffer(g_ctx, CL_MEM_READ_WRITE | (init ? CL_MEM_COPY_HOST_PTR : 0u), bytes, (void *)init, &err);
    check(m != NULL, "clCreateBuffer");
    return m;
}

static uint32_t *read_back(cl_mem m, size_t bytes) {
    uint32_t *p = (uint32_t *)malloc(bytes);
    check(p != NULL, "malloc");
    check(clEnqueueReadBuffer(g_queue, m, CL_TRUE, 0u, bytes, p, 0u, NULL, NULL) == CL_SUCCESS, "read");
    return p;
}

static cl_int run(cl_kernel k, const nd_case *c) {
    cl_int err = clEnqueueNDRangeKernel(g_queue, k, c->dim, c->offset, c->global, c->local[0] ? c->local : NULL, 0u,
                                        NULL, NULL);
    if (err == CL_SUCCESS) err = clFinish(g_queue);
    return err;
}

static void report(const char *kind, const char *name, int ok, const char *detail) {
    printf("%s %-8s %-20s %s\n", ok ? "ok  " : "FAIL", kind, name, detail);
    if (!ok) g_failures++;
}

static void id_case(cl_kernel k, const nd_case *c, int non_uniform_supported) {
    const size_t items = nd_items(c);
    const size_t bytes = items * ND_RECORD * sizeof(uint32_t);
    const uint32_t capacity = (uint32_t)items;
    uint32_t *zero = (uint32_t *)calloc(items + 1u, sizeof(uint32_t));
    check(zero != NULL, "calloc");
    cl_mem out = buffer(bytes, NULL);
    cl_mem hits = buffer((items + 1u) * sizeof(uint32_t), zero);
    free(zero);
    check(clSetKernelArg(k, 0u, sizeof(out), &out) == CL_SUCCESS, "arg 0");
    check(clSetKernelArg(k, 1u, sizeof(hits), &hits) == CL_SUCCESS, "arg 1");
    check(clSetKernelArg(k, 2u, sizeof(capacity), &capacity) == CL_SUCCESS, "arg 2");

    char detail[256] = "";
    int ok = 1;
    const cl_int err = run(k, c);
    if (!nd_divisible(c) && !non_uniform_supported) {
        ok = err == CL_INVALID_WORK_GROUP_SIZE;
        snprintf(detail, sizeof(detail), "returned %d, want CL_INVALID_WORK_GROUP_SIZE", err);
    } else if (err != CL_SUCCESS) {
        ok = 0;
        snprintf(detail, sizeof(detail), "enqueue returned %d", err);
    } else {
        uint32_t *got = read_back(out, bytes);
        uint32_t *count = read_back(hits, (items + 1u) * sizeof(uint32_t));
        size_t local[3] = { c->local[0], c->local[1], c->local[2] };
        if (!local[0]) { /* take the chosen size from the first item; it has to divide the range */
            for (uint32_t d = 0u; d < 3u; ++d) local[d] = got[12u + d] ? got[12u + d] : 1u;
            for (uint32_t d = 0u; d < c->dim; ++d) {
                if (!non_uniform_supported && c->global[d] % local[d]) ok = 0;
            }
            if (!ok) snprintf(detail, sizeof(detail), "chosen local size does not divide the range");
        }
        if (count[items]) {
            ok = 0;
            snprintf(detail, sizeof(detail), "%u work-items outside the range", count[items]);
        }
        for (size_t at = 0u; at < items && ok; ++at) {
            uint32_t want[ND_RECORD];
            nd_expect_record(c, local, at, want);
            if (count[at] != 1u) {
                ok = 0;
                snprintf(detail, sizeof(detail), "item %zu ran %u times", at, count[at]);
            }
            for (uint32_t f = 0u; f < ND_RECORD && ok; ++f) {
                if (got[at * ND_RECORD + f] != want[f]) {
                    ok = 0;
                    snprintf(detail, sizeof(detail), "item %zu field %u: got %u want %u", at, f,
                             got[at * ND_RECORD + f], want[f]);
                }
            }
        }
        free(got);
        free(count);
    }
    report("ids", c->name, ok, detail);
    clReleaseMemObject(out);
    clReleaseMemObject(hits);
}

static void local_case(cl_kernel k, const nd_case *c) {
    const size_t items = nd_items(c), bytes = items * sizeof(uint32_t);
    uint32_t *in = (uint32_t *)malloc(bytes);
    check(in != NULL, "malloc");
    for (size_t i = 0u; i < items; ++i) in[i] = nd_local_input(i);
    cl_mem m[4] = { buffer(bytes, in), buffer(bytes, NULL), buffer(bytes, NULL), buffer(bytes, NULL) };
    free(in);
    const size_t group = c->local[0] * (c->dim > 1u ? c->local[1] : 1u);
    for (cl_uint a = 0u; a < 4u; ++a) check(clSetKernelArg(k, a, sizeof(cl_mem), &m[a]) == CL_SUCCESS, "arg");
    check(clSetKernelArg(k, 4u, group * sizeof(uint32_t), NULL) == CL_SUCCESS, "local arg 4");
    check(clSetKernelArg(k, 5u, group * 4u * sizeof(uint32_t), NULL) == CL_SUCCESS, "local arg 5");

    char detail[256] = "";
    int ok = 1;
    const cl_int err = run(k, c);
    if (err != CL_SUCCESS) {
        ok = 0;
        snprintf(detail, sizeof(detail), "enqueue returned %d", err);
    } else {
        uint32_t *sum = read_back(m[1], bytes), *mirrored = read_back(m[2], bytes),
                 *neighbour = read_back(m[3], bytes);
        for (size_t at = 0u; at < items && ok; ++at) {
            uint32_t s, r, n;
            nd_expect_local(c, at, &s, &r, &n);
            if (sum[at] != s || mirrored[at] != r || neighbour[at] != n) {
                ok = 0;
                snprintf(detail, sizeof(detail), "item %zu: got %u/%u/%u want %u/%u/%u", at, sum[at], mirrored[at],
                         neighbour[at], s, r, n);
            }
        }
        free(sum);
        free(mirrored);
        free(neighbour);
    }
    report("local", c->name, ok, detail);
    for (int a = 0; a < 4; ++a) clReleaseMemObject(m[a]);
}

static void reqd_cases(cl_program prog) {
    cl_int err = 0;
    cl_kernel k = clCreateKernel(prog, "reqd_ids", &err);
    check(k != NULL, "clCreateKernel reqd_ids");
    size_t compiled[3] = { 0u, 0u, 0u };
    clGetKernelWorkGroupInfo(k, g_dev, CL_KERNEL_COMPILE_WORK_GROUP_SIZE, sizeof(compiled), compiled, NULL);
    report("reqd", "compile size", compiled[0] == 4u && compiled[1] == 2u && compiled[2] == 1u, "");

    const size_t global[2] = { 16u, 8u }, right[2] = { 4u, 2u }, wrong[2] = { 8u, 2u };
    cl_mem out = buffer(16u * 8u * sizeof(uint32_t), NULL);
    check(clSetKernelArg(k, 0u, sizeof(out), &out) == CL_SUCCESS, "arg");
    for (int given = 0; given < 2; ++given) {
        err = clEnqueueNDRangeKernel(g_queue, k, 2u, NULL, global, given ? right : NULL, 0u, NULL, NULL);
        int ok = err == CL_SUCCESS && clFinish(g_queue) == CL_SUCCESS;
        if (ok) {
            uint32_t *got = read_back(out, 16u * 8u * sizeof(uint32_t));
            for (size_t y = 0u; y < 8u; ++y) {
                for (size_t x = 0u; x < 16u; ++x) ok &= got[x + 16u * y] == nd_expect_reqd(x, y);
            }
            free(got);
        }
        report("reqd", given ? "given size" : "chosen size", ok, "");
    }
    err = clEnqueueNDRangeKernel(g_queue, k, 2u, NULL, global, wrong, 0u, NULL, NULL);
    report("reqd", "other size refused", err == CL_INVALID_WORK_GROUP_SIZE, "");
    clReleaseMemObject(out);
    clReleaseKernel(k);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <directory holding the .cl files>\n", argv[0]);
        return 2;
    }
    cl_platform_id platform = NULL;
    check(clGetPlatformIDs(1u, &platform, NULL) == CL_SUCCESS, "platform");
    check(clGetDeviceIDs(platform, CL_DEVICE_TYPE_GPU, 1u, &g_dev, NULL) == CL_SUCCESS, "GPU device");
    cl_int err = 0;
    g_ctx = clCreateContext(NULL, 1u, &g_dev, NULL, NULL, &err);
    check(g_ctx != NULL, "context");
    g_queue = clCreateCommandQueue(g_ctx, g_dev, 0u, &err);
    check(g_queue != NULL, "queue");
    cl_bool non_uniform = CL_FALSE;
    clGetDeviceInfo(g_dev, CL_DEVICE_NON_UNIFORM_WORK_GROUP_SUPPORT, sizeof(non_uniform), &non_uniform, NULL);

    cl_program prog = build(argv[1], "ndrange.cl");
    cl_kernel ids = clCreateKernel(prog, "record_ids", &err);
    check(ids != NULL, "clCreateKernel record_ids");
    cl_kernel local = clCreateKernel(prog, "local_exchange", &err);
    check(local != NULL, "clCreateKernel local_exchange");
    for (size_t i = 0u; i < ND_COUNT(nd_id_cases); ++i) id_case(ids, &nd_id_cases[i], non_uniform == CL_TRUE);
    for (size_t i = 0u; i < ND_COUNT(nd_local_cases); ++i) local_case(local, &nd_local_cases[i]);
    cl_program reqd = build(argv[1], "ndrange_reqd.cl");
    reqd_cases(reqd);

    clReleaseProgram(reqd);
    clReleaseKernel(local);
    clReleaseKernel(ids);
    clReleaseProgram(prog);
    clReleaseCommandQueue(g_queue);
    clReleaseContext(g_ctx);
    printf("%d case(s) failed\n", g_failures);
    return g_failures ? 1 : 0;
}
