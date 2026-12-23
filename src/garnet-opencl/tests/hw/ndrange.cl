/* NDRange semantics, compared on hardware by ndrange-check.c. */

#define RECORD 22

/* One record per work-item, placed by its position inside the range. hits catches items that
 * ran twice or claim a position outside the range. */
__kernel void record_ids(__global uint *out, __global uint *hits, const uint capacity) {
    const size_t x = get_global_id(0) - get_global_offset(0);
    const size_t y = get_global_id(1) - get_global_offset(1);
    const size_t z = get_global_id(2) - get_global_offset(2);
    const size_t at = x + get_global_size(0) * (y + get_global_size(1) * z);
    if (at >= capacity) {
        atomic_inc(&hits[capacity]);
        return;
    }
    atomic_inc(&hits[at]);
    __global uint *r = out + at * RECORD;
    for (uint d = 0; d < 3; ++d) {
        r[d] = (uint)get_global_id(d);
        r[3 + d] = (uint)get_local_id(d);
        r[6 + d] = (uint)get_group_id(d);
        r[9 + d] = (uint)get_num_groups(d);
        r[12 + d] = (uint)get_local_size(d);
        r[15 + d] = (uint)get_global_size(d);
        r[18 + d] = (uint)get_global_offset(d);
    }
    r[21] = get_work_dim();
}

/* __local memory, both from clSetKernelArg and declared in the kernel. Groups hold at most
 * 256 work-items. */
__kernel void local_exchange(__global const uint *in, __global uint *sum, __global uint *mirrored,
                             __global uint *neighbour, __local uint *scratch, __local uint4 *wide) {
    __local uint held[256];
    const size_t at = (get_global_id(0) - get_global_offset(0)) +
                      get_global_size(0) * (get_global_id(1) - get_global_offset(1));
    const size_t n = get_local_size(0) * get_local_size(1);
    const size_t me = get_local_id(0) + get_local_size(0) * get_local_id(1);
    const uint v = in[at];
    scratch[me] = v;
    held[me] = v;
    wide[me] = (uint4)(v, v + 1, v + 2, v + 3);
    barrier(CLK_LOCAL_MEM_FENCE);
    uint total = 0;
    for (size_t i = 0; i < n; ++i) total += scratch[i];
    sum[at] = total;
    mirrored[at] = held[n - 1 - me];
    neighbour[at] = wide[(me + 1) % n].w;
}
