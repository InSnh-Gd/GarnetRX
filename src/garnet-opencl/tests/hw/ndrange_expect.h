#ifndef GARNET_CL_NDRANGE_EXPECT_H
#define GARNET_CL_NDRANGE_EXPECT_H

/* Cases and expected results for ndrange.cl and ndrange_reqd.cl, computed from the OpenCL
 * definitions of the work-item functions and independent of any implementation. */

#include <stddef.h>
#include <stdint.h>

#define ND_RECORD 22u

typedef struct nd_case {
    const char *name;
    uint32_t dim;
    size_t offset[3];
    size_t global[3];
    size_t local[3]; /* local[0] == 0: the implementation chooses (local_work_size NULL) */
} nd_case;

static const nd_case nd_id_cases[] = {
    { "1d", 1u, { 0 }, { 64 }, { 8 } },
    { "1d chosen", 1u, { 0 }, { 1000 }, { 0 } },
    { "2d", 2u, { 0 }, { 64, 32 }, { 8, 4 } },
    { "3d", 3u, { 0 }, { 12, 10, 14 }, { 3, 5, 7 } },
    { "3d chosen", 3u, { 0 }, { 16, 8, 4 }, { 0 } },
    { "offset 1d", 1u, { 5 }, { 64 }, { 8 } },
    { "offset 2d", 2u, { 3, 11 }, { 16, 8 }, { 4, 2 } },
    { "offset 3d", 3u, { 1, 2, 3 }, { 8, 6, 4 }, { 2, 3, 2 } },
    { "offset large", 1u, { 1u << 20 }, { 128 }, { 0 } },
    /* Not divisible: CL_INVALID_WORK_GROUP_SIZE unless the device has non-uniform groups. */
    { "non-uniform 1d", 1u, { 0 }, { 100 }, { 8 } },
    { "non-uniform 2d", 2u, { 2, 2 }, { 30, 14 }, { 4, 4 } },
    { "prime chosen", 1u, { 0 }, { 97 }, { 0 } },
    { "large prime chosen", 1u, { 7 }, { 131071 }, { 0 } },
    /* More than 65535 groups in Y or Z (the X limit of the device is far higher). */
    { "split 2d", 2u, { 0 }, { 4, 70000 }, { 2, 1 } },
    { "split 2d offset", 2u, { 5, 9 }, { 4, 140000 }, { 2, 2 } },
    { "split 3d", 3u, { 1, 2, 3 }, { 2, 2, 70000 }, { 1, 1, 1 } },
    { "many items chosen", 2u, { 0 }, { 2, 200000 }, { 0 } },
};

static const nd_case nd_local_cases[] = {
    { "local 16", 1u, { 0 }, { 256 }, { 16 } },
    { "local 256", 1u, { 0 }, { 512 }, { 256 } },
    { "local 2d offset", 2u, { 3, 5 }, { 32, 16 }, { 8, 4 } },
    { "local odd", 2u, { 0 }, { 21, 15 }, { 7, 5 } },
};

#define ND_COUNT(a) (sizeof(a) / sizeof((a)[0]))

static inline size_t nd_items(const nd_case *c) {
    size_t n = 1u;
    for (uint32_t d = 0u; d < c->dim; ++d) n *= c->global[d];
    return n;
}

static inline int nd_divisible(const nd_case *c) {
    for (uint32_t d = 0u; d < c->dim && c->local[0]; ++d) {
        if (c->global[d] % c->local[d]) return 0;
    }
    return 1;
}

/* The record of the item at position `at` when the enqueued local size is `local`. */
static inline void nd_expect_record(const nd_case *c, const size_t local[3], size_t at, uint32_t r[ND_RECORD]) {
    size_t pos[3];
    for (uint32_t d = 0u; d < 3u; ++d) {
        const size_t g = d < c->dim ? c->global[d] : 1u;
        const size_t l = d < c->dim ? local[d] : 1u;
        const size_t o = d < c->dim ? c->offset[d] : 0u;
        pos[d] = at % g;
        at /= g;
        const size_t group = pos[d] / l;
        const size_t groups = (g + l - 1u) / l;
        r[d] = (uint32_t)(o + pos[d]);
        r[3u + d] = (uint32_t)(pos[d] % l);
        r[6u + d] = (uint32_t)group;
        r[9u + d] = (uint32_t)groups;
        r[12u + d] = (uint32_t)(group + 1u == groups ? g - group * l : l);
        r[15u + d] = (uint32_t)g;
        r[18u + d] = (uint32_t)o;
    }
    r[21] = c->dim;
}

static inline uint32_t nd_local_input(size_t at) {
    return (uint32_t)(at * 7u + 1u);
}

/* local_exchange results for the item at position `at`; case sizes are divisible. */
static inline void nd_expect_local(const nd_case *c, size_t at, uint32_t *sum, uint32_t *mirrored,
                                   uint32_t *neighbour) {
    const size_t width = c->global[0];
    const size_t lx = c->local[0], ly = c->dim > 1u ? c->local[1] : 1u;
    const size_t x = at % width, y = at / width;
    const size_t x0 = x - x % lx, y0 = y - y % ly;
    const size_t n = lx * ly, me = x % lx + lx * (y % ly);
    *sum = 0u;
    for (size_t i = 0u; i < n; ++i) *sum += nd_local_input(x0 + i % lx + width * (y0 + i / lx));
    const size_t m = n - 1u - me, next = (me + 1u) % n;
    *mirrored = nd_local_input(x0 + m % lx + width * (y0 + m / lx));
    *neighbour = nd_local_input(x0 + next % lx + width * (y0 + next / lx)) + 3u;
}

static inline uint32_t nd_expect_reqd(size_t x, size_t y) {
    return (uint32_t)(x % 4u + 4u * (y % 2u) + 100u * (x / 4u) + 10000u * (y / 2u));
}

#endif
