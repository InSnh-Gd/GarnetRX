/* A table at program scope. */
__constant int table[8] = { 3, 1, 4, 1, 5, 9, 2, 6 };
__kernel void constant_table(__global int *o) {
    size_t i = get_global_id(0);
    o[i] = table[i & 7] * 2;
}
