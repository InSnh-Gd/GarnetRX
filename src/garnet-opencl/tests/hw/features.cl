/* One kernel per compiler feature the runtime has to serve; feature-check.c holds the expected values. */
typedef struct { int a; float b; short c; uchar d[5]; float3 v; } record;

__kernel void plain_args(__global float *o, const char c, const short s, const int i, const long l, const float f,
                         const float4 v, const record r) {
    o[0] = c; o[1] = s; o[2] = i; o[3] = (float)(l >> 32); o[4] = f; o[5] = v.w;
    o[6] = r.a; o[7] = r.b; o[8] = r.d[4]; o[9] = r.v.z; o[10] = r.c;
}
__kernel void constant_buffer(__global int *o, __constant int *c) {
    size_t i = get_global_id(0);
    o[i] = c[i] * 2 + 1;
}
__kernel void small_ints(__global const uchar *a, __global uchar *o, __global ushort *s) {
    size_t i = get_global_id(0);
    o[i] = a[i] + 200;
    s[i] = a[i] * 300;
}
__kernel void vectors(__global const uchar *a, __global uchar *o) {
    size_t i = get_global_id(0);
    vstore4(vload4(i, a).wzyx, i, o);
}
__kernel void wide_vectors(__global const float *a, __global float *o, __global int *r, const float8 bias, __local int16 *l) {
    size_t i = get_global_id(0);
    vstore8(fma(vload8(i, a), (float8)2.0f, bias).s76543210, i, o);
    l[0] = (int16)(int)i;
    l[1] = max(l[0], (int16)3) + (int16)(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    vstore16(l[1], i, r);
}
__kernel void math(__global const float *a, __global float *o) {
    size_t i = get_global_id(0);
    o[4 * i] = sqrt(a[i]);
    o[4 * i + 1] = sin(a[i]);
    o[4 * i + 2] = fma(a[i], 2.0f, 1.0f);
    o[4 * i + 3] = pow(a[i], 1.5f);
}
__kernel void private_array(__global int *o) {
    int t[16];
    size_t i = get_global_id(0);
    for (int k = 0; k < 16; k++) t[k] = k * (int)i;
    int r = 0;
    for (int k = 0; k < 8; k++) r += t[(k * 7) & 15];
    o[i] = r;
}
__kernel void wide_ints(__global long *o, const ulong a) {
    size_t i = get_global_id(0);
    o[i] = (long)(a * (i + 1)) >> 3;
}
__kernel void atomics(__global volatile int *o, __local int *l) {
    atomic_add(&o[0], (int)get_local_id(0));
    atomic_max(&o[1], (int)get_global_id(0));
    l[get_local_id(0)] = 1;
    barrier(CLK_LOCAL_MEM_FENCE);
    if (get_local_id(0) == 0) {
        int s = 0;
        for (uint k = 0; k < get_local_size(0); k++) s += l[k];
        atomic_add(&o[2], s);
    }
}
__kernel void pick_pointer(__global int *a, __global int *b, __global int *o) {
    size_t i = get_global_id(0);
    __global int *p = (i & 1) ? a : b;
    o[i] = p[i];
}
__constant sampler_t inside = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;
__kernel void image2d(read_only image2d_t img, __global float4 *o) {
    int2 p = (int2)(get_global_id(0), get_global_id(1));
    o[p.x + p.y * 4] = read_imagef(img, inside, p);
}
__kernel void image2d_store(write_only image2d_t img) {
    int2 p = (int2)(get_global_id(0), get_global_id(1));
    write_imagef(img, p, (float4)(p.x, p.y, p.x * p.y, 1.0f));
}
__kernel void image2d_sampler(read_only image2d_t img, sampler_t s, __global float4 *o, const float scale) {
    size_t i = get_global_id(0);
    o[i] = read_imagef(img, s, (float2)(((float)i - 1.0f) * scale, 0.5f * scale));
}
__kernel void image3d(read_only image3d_t img, __global float4 *o) {
    int4 p = (int4)(get_global_id(0), get_global_id(1), get_global_id(2), 0);
    o[p.x + 4 * (p.y + 4 * p.z)] = read_imagef(img, inside, p);
}
/* reads along x at i - 1, so both ends of the row lie outside the image */
__kernel void image3d_sampler(read_only image3d_t img, sampler_t s, __global float4 *o, const float scale) {
    size_t i = get_global_id(0);
    o[i] = read_imagef(img, s, (float4)(((float)i - 1.0f) * scale, 1.5f * scale, 2.5f * scale, 0.0f));
}
