/* Runs the kernels of features.cl and constants.cl on the first OpenCL GPU and compares every value.
 * Build and usage as for ndrange-check: feature-check <directory holding the .cl files>.
 * Exit status: 0 all matched, 1 wrong results or an unexpected error, 2 setup failed. */
#include "../../garnet_cl_types.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cl_context g_ctx;
static cl_command_queue g_queue;
static cl_device_id g_dev;
static cl_program g_prog;
static int g_failures;

static void check(int ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "setup failed: %s\n", what);
        exit(2);
    }
}

static void report(const char *name, int ok, const char *detail) {
    printf("%s %-24s %s\n", ok ? "ok  " : "FAIL", name, ok ? "" : detail);
    if (!ok) g_failures++;
}

/* NULL when the program does not build; the log says why */
static cl_program build(const char *dir, const char *file) {
    char path[1024];
    static char source[16384];
    snprintf(path, sizeof(path), "%s/%s", dir, file);
    FILE *fp = fopen(path, "rb");
    check(fp != NULL, path);
    const size_t len = fread(source, 1u, sizeof(source) - 1u, fp);
    fclose(fp);
    const char *text = source;
    cl_program prog = clCreateProgramWithSource(g_ctx, 1u, &text, &len, NULL);
    check(prog != NULL, "clCreateProgramWithSource");
    if (clBuildProgram(prog, 1u, &g_dev, "-cl-std=CL1.2", NULL, NULL) == CL_SUCCESS) return prog;
    static char log[4096];
    clGetProgramBuildInfo(prog, g_dev, CL_PROGRAM_BUILD_LOG, sizeof(log), log, NULL);
    report(file, 0, log);
    clReleaseProgram(prog);
    return NULL;
}

static cl_mem buffer(size_t bytes, const void *init) {
    static const uint8_t zero[4096];
    check(bytes <= sizeof(zero), "buffer size");
    cl_mem m = clCreateBuffer(g_ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, bytes, (void *)(init ? init : zero), NULL);
    check(m != NULL, "clCreateBuffer");
    return m;
}

typedef struct arg {
    size_t size;
    const void *value;
} arg;
#define ARG(x) { sizeof(x), &(x) }

/* Runs a kernel; returns 0 and reports when it fails. */
static int run(const char *name, const arg *args, cl_uint count, cl_uint dim, const size_t *global, const size_t *local) {
    char detail[96];
    cl_int err = 0;
    cl_kernel k = clCreateKernel(g_prog, name, &err);
    for (cl_uint i = 0u; i < count && err == CL_SUCCESS; ++i) err = clSetKernelArg(k, i, args[i].size, args[i].value);
    if (err == CL_SUCCESS) err = clEnqueueNDRangeKernel(g_queue, k, dim, NULL, global, local, 0u, NULL, NULL);
    if (err == CL_SUCCESS) err = clFinish(g_queue);
    if (k) clReleaseKernel(k);
    snprintf(detail, sizeof(detail), "returned %d", err);
    if (err != CL_SUCCESS) report(name, 0, detail);
    return err == CL_SUCCESS;
}

static void expect_floats(const char *name, cl_mem m, const float *want, size_t n, float tolerance) {
    float got[512];
    char detail[96] = "";
    int ok = 1;
    check(n <= 512u && clEnqueueReadBuffer(g_queue, m, CL_TRUE, 0u, n * 4u, got, 0u, NULL, NULL) == CL_SUCCESS, "read");
    for (size_t i = 0u; i < n && ok; ++i) {
        ok = fabsf(got[i] - want[i]) <= tolerance;
        if (!ok) snprintf(detail, sizeof(detail), "value %zu: got %g want %g", i, (double)got[i], (double)want[i]);
    }
    report(name, ok, detail);
    clReleaseMemObject(m);
}

static void expect_bytes(const char *name, cl_mem m, const void *want, size_t bytes) {
    uint8_t got[1024];
    char detail[96] = "";
    check(bytes <= sizeof(got) && clEnqueueReadBuffer(g_queue, m, CL_TRUE, 0u, bytes, got, 0u, NULL, NULL) == CL_SUCCESS, "read");
    size_t at = 0u;
    while (at < bytes && got[at] == ((const uint8_t *)want)[at]) at++;
    snprintf(detail, sizeof(detail), "first difference at byte %zu", at);
    report(name, at == bytes, detail);
    clReleaseMemObject(m);
}

static const size_t N8 = 8u;

static void buffers(void) {
    struct {
        cl_int a;
        cl_float b;
        cl_short c;
        cl_uchar d[5];
        _Alignas(16) cl_float v[4];
    } r = { 11, 2.5f, -7, { 1, 2, 3, 4, 250 }, { 1.0f, 2.0f, 3.0f, 0.0f } };
    const size_t one = 1u;
    const cl_char c = -5;
    const cl_short s = -300;
    const cl_int i = 70000;
    const cl_long l = (cl_long)-9 * ((cl_long)1 << 32);
    const cl_float f = 0.25f;
    _Alignas(16) const cl_float v[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    cl_mem o = buffer(64u, NULL);
    const arg plain[] = { ARG(o), ARG(c), ARG(s), ARG(i), ARG(l), ARG(f), ARG(v), ARG(r) };
    const float plain_want[] = { -5.0f, -300.0f, 70000.0f, -9.0f, 0.25f, 4.0f, 11.0f, 2.5f, 250.0f, 3.0f, -7.0f };
    if (run("plain_args", plain, 8u, 1u, &one, NULL)) expect_floats("plain_args", o, plain_want, 11u, 0.0f);

    cl_int in[8], other[8], want[8];
    for (int n = 0; n < 8; ++n) {
        in[n] = 100 + n;
        other[n] = -n;
        want[n] = in[n] * 2 + 1;
    }
    cl_mem a = buffer(sizeof(in), in), b = buffer(sizeof(other), other);
    o = buffer(sizeof(want), NULL);
    const arg constant[] = { ARG(o), ARG(a) };
    if (run("constant_buffer", constant, 2u, 1u, &N8, NULL)) expect_bytes("constant_buffer", o, want, sizeof(want));

    o = buffer(sizeof(want), NULL);
    const arg pick[] = { ARG(a), ARG(b), ARG(o) };
    for (int n = 0; n < 8; ++n) want[n] = (n & 1) ? in[n] : other[n];
    if (run("pick_pointer", pick, 3u, 1u, &N8, NULL)) expect_bytes("pick_pointer", o, want, sizeof(want));

    o = buffer(sizeof(want), NULL);
    const arg only_o[] = { ARG(o) };
    for (int n = 0; n < 8; ++n) want[n] = (0 + 7 + 14 + 5 + 12 + 3 + 10 + 1) * n;
    if (run("private_array", only_o, 1u, 1u, &N8, NULL)) expect_bytes("private_array", o, want, sizeof(want));

    cl_uchar small[32], sum[8], swapped[32];
    cl_ushort product[8];
    for (int n = 0; n < 32; ++n) {
        small[n] = (cl_uchar)(n * 9);
        swapped[n ^ 3] = small[n];
        if (n < 8) sum[n] = (cl_uchar)(small[n] + 200);
        if (n < 8) product[n] = (cl_ushort)(small[n] * 300);
    }
    cl_mem bytes = buffer(sizeof(small), small), o16 = buffer(sizeof(product), NULL);
    o = buffer(sizeof(sum), NULL);
    const arg ints[] = { ARG(bytes), ARG(o), ARG(o16) };
    if (run("small_ints", ints, 3u, 1u, &N8, NULL)) {
        expect_bytes("small_ints 8-bit", o, sum, sizeof(sum));
        expect_bytes("small_ints 16-bit", o16, product, sizeof(product));
    }
    o = buffer(sizeof(swapped), NULL);
    const arg vec[] = { ARG(bytes), ARG(o) };
    if (run("vectors", vec, 2u, 1u, &N8, NULL)) expect_bytes("vectors", o, swapped, sizeof(swapped));

    cl_float x[8], fwant[32];
    for (int n = 0; n < 8; ++n) {
        x[n] = 0.3f * (float)n;
        fwant[4 * n] = sqrtf(x[n]);
        fwant[4 * n + 1] = sinf(x[n]);
        fwant[4 * n + 2] = fmaf(x[n], 2.0f, 1.0f);
        fwant[4 * n + 3] = powf(x[n], 1.5f);
    }
    cl_mem fx = buffer(sizeof(x), x);
    o = buffer(sizeof(fwant), NULL);
    const arg math_args[] = { ARG(fx), ARG(o) };
    if (run("math", math_args, 2u, 1u, &N8, NULL)) expect_floats("math", o, fwant, 32u, 1e-5f);

    cl_float a8[32], bias[8], want8[32];
    cl_int want16[64];
    for (int n = 0; n < 32; ++n) a8[n] = (float)n;
    for (int n = 0; n < 8; ++n) bias[n] = 0.5f * (float)n;
    for (int n = 0; n < 32; ++n) want8[n ^ 7] = a8[n] * 2.0f + bias[n & 7];
    for (int n = 0; n < 64; ++n) want16[n] = (n / 16 > 3 ? n / 16 : 3) + n % 16;
    const size_t four = 4u, alone = 1u;
    cl_mem wide_in = buffer(sizeof(a8), a8), o16x = buffer(sizeof(want16), NULL);
    o = buffer(sizeof(want8), NULL);
    const arg wide_args[] = { ARG(wide_in), ARG(o), ARG(o16x), ARG(bias), { 2u * 64u, NULL } };
    if (run("wide_vectors", wide_args, 5u, 1u, &four, &alone)) {
        expect_floats("wide_vectors float8", o, want8, 32u, 0.0f);
        expect_bytes("wide_vectors int16", o16x, want16, sizeof(want16));
    }

    const cl_ulong big = 0xF123456789ABCDEFull;
    cl_long lwant[8];
    for (int n = 0; n < 8; ++n) lwant[n] = (cl_long)(big * (cl_ulong)(n + 1)) >> 3;
    o = buffer(sizeof(lwant), NULL);
    const arg wide[] = { ARG(o), ARG(big) };
    if (run("wide_ints", wide, 2u, 1u, &N8, NULL)) expect_bytes("wide_ints", o, lwant, sizeof(lwant));

    const cl_ushort halves[8] = { 0x0000, 0x3c00, 0x4000, 0xc000, 0x3800, 0x4248, 0x7000, 0x0400 };
    cl_ushort doubled[8] = { 0 };
    const cl_float half_values[8] = { 0.0f, 1.0f, 2.0f, -2.0f, 0.5f, 3.140625f, 8192.0f, 0x1p-14f };
    for (int n = 1; n < 8; ++n) doubled[n] = (cl_ushort)(halves[n] + 0x400); /* exponent plus one */
    cl_mem h = buffer(sizeof(halves), halves);
    o = buffer(sizeof(half_values), NULL);
    const arg half_args[] = { ARG(h), ARG(o) };
    if (run("half_floats", half_args, 2u, 1u, &N8, NULL)) {
        expect_floats("half_floats load", o, half_values, 8u, 0.0f);
        expect_bytes("half_floats store", h, doubled, sizeof(doubled));
    }

    typedef struct {
        cl_float p[4], m;
        cl_short id;
        cl_uchar tag, pad[9];
    } body;
    body bodies[4], moved[4];
    memset(bodies, 0, sizeof(bodies));
    for (int n = 0; n < 4; ++n) {
        for (int c = 0; c < 4; ++c) bodies[n].p[c] = (float)(n * 4 + c);
        bodies[n].m = 0.5f + (float)n;
        bodies[n].id = (cl_short)(n * 1000);
        bodies[n].tag = (cl_uchar)(n * 60);
        moved[n] = bodies[n];
        for (int c = 0; c < 4; ++c) moved[n].p[c] += bodies[n].m;
        moved[n].id = (cl_short)-bodies[n].id;
        moved[n].tag ^= 0xffu;
    }
    o = buffer(sizeof(bodies), bodies);
    const arg body_args[] = { ARG(o) };
    if (run("struct_buffer", body_args, 1u, 1u, &four, NULL)) expect_bytes("struct_buffer", o, moved, sizeof(moved));

    const cl_int steps = 8;
    for (int n = 0; n < 8; ++n) want[n] = 7 - n;
    o = buffer(sizeof(want), NULL);
    const arg walk[] = { ARG(o), ARG(steps) };
    if (run("walk_pointer", walk, 2u, 1u, &one, NULL)) expect_bytes("walk_pointer", o, want, sizeof(want));

    const cl_uint words[4] = { 0u, 1u, 0x80000001u, 0xffffffffu };
    cl_uint bits[16];
    for (int n = 0; n < 4; ++n) {
        const cl_uint w = words[n];
        cl_uint zeros = 0u, ones = 0u;
        for (int b = 31; b >= 0 && !(w >> b & 1u); --b) zeros++;
        for (int b = 0; b < 32; ++b) ones += w >> b & 1u;
        bits[4 * n] = w << 5 | w >> 27;
        bits[4 * n + 1] = zeros;
        bits[4 * n + 2] = (cl_uint)((cl_ulong)w * 0x10001u >> 32);
        bits[4 * n + 3] = ones + (w > 0xfu ? 0xffffffffu : w + 0xfffffff0u);
    }
    cl_mem w4 = buffer(sizeof(words), words);
    o = buffer(sizeof(bits), NULL);
    const arg bit_args[] = { ARG(w4), ARG(o) };
    if (run("bit_ops", bit_args, 2u, 1u, &four, NULL)) expect_bytes("bit_ops", o, bits, sizeof(bits));

    for (int n = 0; n < 8; ++n) want[n] = in[7 - n];
    o = buffer(sizeof(want), NULL);
    const arg copy[] = { ARG(a), ARG(o), { sizeof(want), NULL } };
    if (run("group_copy", copy, 3u, 1u, &N8, &N8)) expect_bytes("group_copy", o, want, sizeof(want));

    const size_t global = 32u, local = 8u;
    const cl_int awant[3] = { 4 * 28, 31, 32 };
    o = buffer(sizeof(awant), NULL);
    const arg atom[] = { ARG(o), { local * sizeof(cl_int), NULL } };
    if (run("atomics", atom, 2u, 1u, &global, &local)) expect_bytes("atomics", o, awant, sizeof(awant));
}

/* texel x, y, z of the test images */
static void texel(int x, int y, int z, float out[4]) {
    out[0] = (float)x + 1.0f;
    out[1] = (float)y + 10.0f;
    out[2] = (float)z + 20.0f;
    out[3] = 1.0f;
}

/* What a sampler returns along x at i - 1 in row 1, slice 2 (row 0 of the 2D image), i = 0..7. */
static void sampled(cl_addressing_mode mode, cl_filter_mode filter, int y, int z, float *out) {
    for (int i = 0; i < 8; ++i) {
        const float u = (float)i - 1.0f;
        const float left = filter == CL_FILTER_LINEAR ? floorf(u - 0.5f) : floorf(u);
        const float frac = filter == CL_FILTER_LINEAR ? u - 0.5f - left : 0.0f;
        float sum[4] = { 0 };
        for (int side = 0; side < 2; ++side) {
            int x = (int)left + side;
            float t[4] = { 0 };
            if (mode == CL_ADDRESS_REPEAT) x = (x + 8) % 4;
            if (mode == CL_ADDRESS_CLAMP_TO_EDGE) x = x < 0 ? 0 : x > 3 ? 3 : x;
            if (x >= 0 && x <= 3) texel(x, y, z, t);
            for (int c = 0; c < 4; ++c) sum[c] += t[c] * (side ? frac : 1.0f - frac);
        }
        memcpy(out + 4 * i, sum, sizeof(sum));
    }
}

/* Commands that move whole texels: the corner box of a 3D image or a layered one. */
static void image_commands(const char *kind, cl_mem img) {
    const size_t zero[3] = { 0u, 0u, 0u }, all[3] = { 4u, 4u, 4u };
    const size_t at[3] = { 1u, 2u, 1u }, box[3] = { 3u, 2u, 3u };
    float was[256], got[256], boxed[72];
    char name[64];
    check(clEnqueueReadImage(g_queue, img, CL_TRUE, zero, all, 0u, 0u, was, 0u, NULL, NULL) == CL_SUCCESS, "read image");
    for (size_t n = 0u; n < 18u; ++n) {
        const size_t x = 1u + n % 3u, y = 2u + n / 3u % 2u, z = 1u + n / 6u;
        memcpy(boxed + 4u * n, was + 4u * (x + 4u * y + 16u * z), 16u);
    }

    cl_mem o = buffer(sizeof(boxed) + 32u, NULL);
    for (size_t offset = 16u; offset <= 20u; offset += 4u) { /* on and off a texel boundary */
        snprintf(name, sizeof(name), "%s to buffer at %zu", kind, offset);
        check(clEnqueueCopyImageToBuffer(g_queue, img, o, at, box, offset, 0u, NULL, NULL) == CL_SUCCESS, name);
        check(clEnqueueReadBuffer(g_queue, o, CL_TRUE, offset, sizeof(boxed), got, 0u, NULL, NULL) == CL_SUCCESS, name);
        report(name, memcmp(got, boxed, sizeof(boxed)) == 0, "wrong texels");

        const float color[4] = { 7.0f, -2.0f, 0.5f, 1.0f };
        check(clEnqueueFillImage(g_queue, img, color, at, box, 0u, NULL, NULL) == CL_SUCCESS, "fill image");
        check(clEnqueueReadImage(g_queue, img, CL_TRUE, zero, all, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS, "read image");
        int ok = 1;
        for (size_t n = 0u; n < 64u; ++n) {
            const int inside = n % 4u >= 1u && n / 4u % 4u >= 2u && n / 16u >= 1u;
            ok &= memcmp(got + 4u * n, inside ? color : was + 4u * n, 16u) == 0;
        }
        snprintf(name, sizeof(name), "%s fill", kind);
        report(name, ok, "wrong texels");

        snprintf(name, sizeof(name), "%s from buffer at %zu", kind, offset);
        check(clEnqueueCopyBufferToImage(g_queue, o, img, offset, at, box, 0u, NULL, NULL) == CL_SUCCESS, name);
        check(clEnqueueReadImage(g_queue, img, CL_TRUE, zero, all, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS, "read image");
        report(name, memcmp(got, was, sizeof(was)) == 0, "wrong texels");
    }
    clReleaseMemObject(o);

    size_t row = 0u, slice = 0u;
    snprintf(name, sizeof(name), "%s map", kind);
    char *map = clEnqueueMapImage(g_queue, img, CL_TRUE, CL_MAP_READ | CL_MAP_WRITE, at, box, &row, &slice, 0u, NULL,
                                  NULL, NULL);
    check(map != NULL, name);
    if (!map) return;
    float *texel = (float *)(void *)(map + 2u * slice + row + 2u * 16u); /* the last one of the image */
    int ok = memcmp(texel, was + 4u * 63u, 16u) == 0;
    texel[0] = 123.0f;
    check(clEnqueueUnmapMemObject(g_queue, img, map, 0u, NULL, NULL) == CL_SUCCESS, "unmap image");
    check(clEnqueueReadImage(g_queue, img, CL_TRUE, zero, all, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS, "read image");
    ok &= got[252] == 123.0f;
    got[252] = was[252];
    report(name, ok && memcmp(got, was, sizeof(was)) == 0, "wrong texels");
}

static void images(void) {
    const cl_image_format fmt = { CL_RGBA, CL_FLOAT };
    float texels[4 * 4 * 4 * 4];
    for (int n = 0; n < 64; ++n) texel(n % 4, n / 4 % 4, n / 16, texels + 4 * n);
    cl_image_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE2D;
    desc.image_width = desc.image_height = 4u;
    cl_mem img2 = clCreateImage(g_ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, &fmt, &desc, texels, NULL);
    cl_mem dst = clCreateImage(g_ctx, CL_MEM_READ_WRITE, &fmt, &desc, NULL, NULL);
    desc.image_type = CL_MEM_OBJECT_IMAGE3D;
    desc.image_depth = 4u;
    cl_mem img3 = clCreateImage(g_ctx, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, &fmt, &desc, texels, NULL);
    check(img2 && dst && img3, "clCreateImage");
    const size_t range[3] = { 4u, 4u, 4u };

    cl_mem o = buffer(16u * 16u, NULL);
    const arg a2[] = { ARG(img2), ARG(o) };
    if (run("image2d", a2, 2u, 2u, range, NULL)) expect_floats("image2d", o, texels, 64u, 0.0f);
    o = buffer(64u * 16u, NULL);
    const arg a3[] = { ARG(img3), ARG(o) };
    if (run("image3d", a3, 2u, 3u, range, NULL)) expect_floats("image3d", o, texels, 256u, 0.0f);

    const arg store[] = { ARG(dst) };
    if (run("image2d_store", store, 1u, 2u, range, NULL)) {
        float want[64];
        for (int n = 0; n < 16; ++n) {
            const float t[4] = { (float)(n % 4), (float)(n / 4), (float)(n % 4 * (n / 4)), 1.0f };
            memcpy(want + 4 * n, t, sizeof(t));
        }
        const size_t origin[3] = { 0u, 0u, 0u }, region[3] = { 4u, 4u, 1u };
        float got[64];
        check(clEnqueueReadImage(g_queue, dst, CL_TRUE, origin, region, 0u, 0u, got, 0u, NULL, NULL) == CL_SUCCESS, "read image");
        report("image2d_store", memcmp(got, want, sizeof(got)) == 0, "wrong texels");
    }

    static const struct {
        const char *name;
        cl_bool normalized;
        cl_addressing_mode mode;
        cl_filter_mode filter;
    } samplers[] = {
        { "pixels edge nearest", CL_FALSE, CL_ADDRESS_CLAMP_TO_EDGE, CL_FILTER_NEAREST },
        { "pixels edge linear", CL_FALSE, CL_ADDRESS_CLAMP_TO_EDGE, CL_FILTER_LINEAR },
        { "pixels border nearest", CL_FALSE, CL_ADDRESS_CLAMP, CL_FILTER_NEAREST },
        { "pixels border linear", CL_FALSE, CL_ADDRESS_CLAMP, CL_FILTER_LINEAR },
        { "unit edge linear", CL_TRUE, CL_ADDRESS_CLAMP_TO_EDGE, CL_FILTER_LINEAR },
        { "unit repeat linear", CL_TRUE, CL_ADDRESS_REPEAT, CL_FILTER_LINEAR },
    };
    for (size_t n = 0u; n < sizeof(samplers) / sizeof(samplers[0]); ++n) {
        cl_sampler s = clCreateSampler(g_ctx, samplers[n].normalized, samplers[n].mode, samplers[n].filter, NULL);
        check(s != NULL, "clCreateSampler");
        const cl_float scale = samplers[n].normalized ? 0.25f : 1.0f;
        for (int three = 0; three < 2; ++three) {
            char name[64];
            float want[32];
            snprintf(name, sizeof(name), "%s %s", three ? "3D" : "2D", samplers[n].name);
            sampled(samplers[n].mode, samplers[n].filter, three, three ? 2 : 0, want);
            o = buffer(sizeof(want), NULL);
            const arg args[] = { { sizeof(cl_mem), three ? &img3 : &img2 }, ARG(s), ARG(o), ARG(scale) };
            /* linear weights have 8 bits of precision */
            if (run(three ? "image3d_sampler" : "image2d_sampler", args, 4u, 1u, &N8, NULL)) {
                expect_floats(name, o, want, 32u, samplers[n].filter == CL_FILTER_LINEAR ? 0.1f : 0.0f);
            }
        }
        clReleaseSampler(s);
    }
    const cl_int sizes[4] = { 4, 4, 4, 4 };
    const size_t one = 1u;
    o = buffer(sizeof(sizes), NULL);
    const arg size_args[] = { ARG(img2), ARG(img3), ARG(o) };
    if (run("image_sizes", size_args, 3u, 1u, &one, NULL)) expect_bytes("image_sizes", o, sizes, sizeof(sizes));

    memset(&desc, 0, sizeof(desc));
    desc.image_type = CL_MEM_OBJECT_IMAGE1D;
    desc.image_width = 4u;
    cl_mem img1 = clCreateImage(g_ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &fmt, &desc, texels, NULL);
    desc.image_type = CL_MEM_OBJECT_IMAGE2D_ARRAY;
    desc.image_height = 4u;
    desc.image_array_size = 4u;
    cl_mem layers = clCreateImage(g_ctx, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &fmt, &desc, texels, NULL);
    cl_sampler nearest = clCreateSampler(g_ctx, CL_FALSE, CL_ADDRESS_CLAMP_TO_EDGE, CL_FILTER_NEAREST, NULL);
    check(img1 && layers && nearest, "clCreateImage");
    o = buffer(16u * 4u, NULL);
    const arg line[] = { ARG(img1), ARG(nearest), ARG(o) };
    if (run("image1d", line, 3u, 1u, range, NULL)) expect_floats("image1d", o, texels, 16u, 0.0f);
    o = buffer(64u * 16u, NULL);
    const arg layer_args[] = { ARG(layers), ARG(nearest), ARG(o) };
    if (run("image2d_layers", layer_args, 3u, 3u, range, NULL)) expect_floats("image2d_layers", o, texels, 256u, 0.0f);
    image_commands("3D image", img3);
    image_commands("layered image", layers);
    clReleaseSampler(nearest);
    clReleaseMemObject(img1);
    clReleaseMemObject(layers);
    clReleaseMemObject(img2);
    clReleaseMemObject(img3);
    clReleaseMemObject(dst);
}

int main(int argc, char **argv) {
    check(argc == 2, "usage: feature-check <directory holding the .cl files>");
    cl_platform_id platform = NULL;
    char name[256] = "";
    check(clGetPlatformIDs(1u, &platform, NULL) == CL_SUCCESS, "no OpenCL platform");
    check(clGetDeviceIDs(platform, CL_DEVICE_TYPE_GPU, 1u, &g_dev, NULL) == CL_SUCCESS, "no OpenCL GPU");
    clGetDeviceInfo(g_dev, CL_DEVICE_NAME, sizeof(name), name, NULL);
    printf("device: %s\n", name);
    g_ctx = clCreateContext(NULL, 1u, &g_dev, NULL, NULL, NULL);
    g_queue = g_ctx ? clCreateCommandQueue(g_ctx, g_dev, 0u, NULL) : NULL;
    check(g_queue != NULL, "context or queue");

    if ((g_prog = build(argv[1], "features.cl")) != NULL) {
        buffers();
        images();
        clReleaseProgram(g_prog);
    }
    if ((g_prog = build(argv[1], "constants.cl")) != NULL) {
        const cl_int want[8] = { 6, 2, 8, 2, 10, 18, 4, 12 };
        cl_mem o = buffer(sizeof(want), NULL);
        const arg args[] = { ARG(o) };
        if (run("constant_table", args, 1u, 1u, &N8, NULL)) expect_bytes("constant_table", o, want, sizeof(want));
        clReleaseProgram(g_prog);
    }
    clReleaseCommandQueue(g_queue);
    clReleaseContext(g_ctx);
    printf("%d check(s) failed\n", g_failures);
    return g_failures ? 1 : 0;
}
