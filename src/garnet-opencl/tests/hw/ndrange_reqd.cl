/* Kept apart from ndrange.cl: a required size applies to the whole module. */

__kernel __attribute__((reqd_work_group_size(4, 2, 1))) void reqd_ids(__global uint *out) {
    const size_t at = get_global_id(0) + get_global_size(0) * get_global_id(1);
    out[at] = (uint)(get_local_id(0) + 4 * get_local_id(1) + 100 * get_group_id(0) + 10000 * get_group_id(1));
}
