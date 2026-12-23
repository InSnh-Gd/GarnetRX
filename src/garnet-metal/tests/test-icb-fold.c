/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test-icb-fold.c - compute ICB slots with more than 65535 threadgroups in Y or Z. Interprets the
 * expander and a lowered kernel, delivers workgroup IDs as GFX12 does (32 bits in X, 16 in Y and
 * Z), and checks that every Metal threadgroup runs once with Metal's builtin values.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__has_include)
#if __has_include(<vulkan/vulkan.h>)
#define TEST_HAS_VULKAN_H 1
#endif
#endif

#ifndef TEST_HAS_VULKAN_H
int main(void) {
    printf("test-icb-fold: SKIP (no Vulkan headers)\n");
    return 0;
}
#else
#include "garnet_spvrefl.h"
#include "garnet_icb_abi.h"

/* ---- interpreter for the opcodes the two generated shaders use ---- */
typedef struct { uint32_t v[4]; } val_t;
typedef struct { uint32_t *p; size_t dwords; } mem_t;
typedef struct {
    const uint32_t *w;
    size_t n, entry;
    RDNA4sMod mod;
    size_t *label;
    val_t *val, *priv;
    mem_t bind[2][8]; /* [0]: bindings 0..7, [1]: from RDNA4_ICB_TABLE_BINDING */
    uint32_t builtin[32][3];
} vm_t;

static void vm_open(vm_t *vm, const uint32_t *w, size_t n) {
    char why[256] = "";
    memset(vm, 0, sizeof *vm);
    vm->w = w; vm->n = n;
    assert(rdna4s_parse(w, n, &vm->mod, why, sizeof why) == 0);
    vm->label = calloc(w[3], sizeof *vm->label);
    vm->val = calloc(w[3], sizeof *vm->val);
    vm->priv = calloc(w[3], sizeof *vm->priv);
    assert(vm->label && vm->val && vm->priv);
    for (size_t pos = 5u; pos < n; pos += w[pos] >> 16) {
        const uint32_t op = w[pos] & 0xffffu;
        if (op == 43u) vm->val[w[pos + 2u]].v[0] = w[pos + 3u];
        if (op == 41u) vm->val[w[pos + 2u]].v[0] = 1u;
        if (op == 248u) vm->label[w[pos + 1u]] = pos;
        if (op == 54u && w[pos + 2u] == vm->mod.ep_id) vm->entry = pos;
    }
    assert(vm->entry);
}

static void vm_close(vm_t *vm) {
    rdna4s_free(&vm->mod);
    free(vm->label); free(vm->val); free(vm->priv);
}

static uint32_t vm_width(const vm_t *vm, uint32_t ty) {
    return vm->mod.id[ty].op == 23u ? vm->mod.id[ty].n : 1u;
}

/* A pointer value is { variable, dword offset }. */
static uint32_t *vm_at(vm_t *vm, uint32_t ptr, uint32_t width) {
    const RDNA4sId *direct = &vm->mod.id[ptr];
    const uint32_t var = direct->op == 59u ? ptr : vm->val[ptr].v[0];
    const uint32_t off = direct->op == 59u ? 0u : vm->val[ptr].v[1];
    const RDNA4sId *v = &vm->mod.id[var];
    assert(v->op == 59u);
    if (v->sc == 1u) { assert(v->builtin >= 0 && v->builtin < 32); return vm->builtin[v->builtin] + off; }
    if (v->sc == 6u) return vm->priv[var].v + off;
    assert(v->sc == 12u);
    const uint32_t hi = (uint32_t)v->bind >= RDNA4_ICB_TABLE_BINDING;
    const mem_t *m = &vm->bind[hi][(uint32_t)v->bind - (hi ? RDNA4_ICB_TABLE_BINDING : 0u)];
    assert(m->p && (size_t)off + width <= m->dwords);
    return m->p + off;
}

static uint32_t vm_binary(uint32_t op, uint32_t a, uint32_t b) {
    switch (op) {
    case 128u: return a + b;
    case 130u: return a - b;
    case 132u: return a * b;
    case 134u: assert(b); return a / b;
    case 137u: assert(b); return a % b;
    case 166u: return a | b;
    case 167u: return a & b;
    case 170u: return a == b;
    case 171u: return a != b;
    case 172u: return a > b;
    case 174u: return a >= b;
    case 176u: return a < b;
    case 178u: return a <= b;
    case 196u: return a << (b & 31u);
    case 197u: return a | b;
    case 198u: return a ^ b;
    case 199u: return a & b;
    default: fprintf(stderr, "unhandled SPIR-V opcode %u\n", op); abort();
    }
}

static void vm_run(vm_t *vm) {
    const uint32_t *w = vm->w;
    uint32_t cur = 0u, prev = 0u;
    for (size_t pos = vm->entry;;) {
        const uint32_t *i = w + pos, op = i[0] & 0xffffu, sz = i[0] >> 16;
        pos += sz;
        switch (op) {
        case 54u: case 59u: case 224u: case 246u: case 247u: break;
        case 248u: prev = cur; cur = i[1]; break;
        case 249u: pos = vm->label[i[1]]; break;
        case 250u: pos = vm->label[vm->val[i[1]].v[0] ? i[2] : i[3]]; break;
        case 253u: return;
        case 61u: {
            const uint32_t n = vm_width(vm, i[1]);
            memcpy(vm->val[i[2]].v, vm_at(vm, i[3], n), n * 4u);
            break;
        }
        case 62u: {
            /* Only a scalar or a uvec3 is stored, and only private variables hold a uvec3. */
            const RDNA4sId *p = &vm->mod.id[i[1]];
            const uint32_t n = p->op == 59u && p->sc == 6u ? 3u : 1u;
            memcpy(vm_at(vm, i[1], n), vm->val[i[2]].v, n * 4u);
            break;
        }
        case 65u: vm->val[i[2]] = (val_t){ { i[3], vm->val[i[sz - 1u]].v[0] } }; break;
        case 80u: for (uint32_t c = 3u; c < sz; ++c) vm->val[i[2]].v[c - 3u] = vm->val[i[c]].v[0]; break;
        case 81u: vm->val[i[2]].v[0] = vm->val[i[3]].v[i[4]]; break;
        case 168u: vm->val[i[2]].v[0] = !vm->val[i[3]].v[0]; break;
        case 169u: vm->val[i[2]] = vm->val[i[3]].v[0] ? vm->val[i[4]] : vm->val[i[5]]; break;
        case 245u: {
            uint32_t c = 3u;
            while (c + 1u < sz && i[c + 1u] != prev) c += 2u;
            assert(c + 1u < sz); /* the predecessor must be listed */
            vm->val[i[2]] = vm->val[i[c]];
            break;
        }
        default: {
            const uint32_t n = vm_width(vm, i[1]);
            for (uint32_t c = 0u; c < n; ++c)
                vm->val[i[2]].v[c] = vm_binary(op, vm->val[i[3]].v[c], vm->val[i[4]].v[c]);
        }
        }
    }
}

static void maybe_spirv_val(const uint32_t *words, size_t n, const char *tag) {
    const char *tmp = getenv("TMPDIR");
    char path[512], cmd[640];
    if (system("command -v spirv-val >/dev/null 2>&1") != 0) return;
    snprintf(path, sizeof path, "%s/garnet-test-icb-fold-%s.spv", tmp && tmp[0] ? tmp : "/tmp", tag);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(words, 4u, n, f) == n);
    fclose(f);
    snprintf(cmd, sizeof cmd, "spirv-val --target-env vulkan1.3 '%s'", path);
    const int rc = system(cmd);
    remove(path);
    assert(rc == 0);
}

/* ---- kernel: out[0..2] = WorkgroupId, [3..5] = NumWorkgroups, [6..8] = GlobalInvocationId, [9] = entry phi ---- */
enum { K_BARRIER = 1, K_NO_WG = 2, K_CHAIN = 4, OUT_DWORDS = 10 };

static void build_kernel(int flags, uint32_t **words, size_t *count) {
    rdna4_icbc_buf_t s = {0};
    enum { MAIN = 1, VOID, BOOL, U32, V3, FN, P_IN, P_IN_U, RT, ST, P_ST, P_U, V_OUT, V_WG, V_NUM, V_GID,
           FALSE_, SCOPE, SEM, C0, L0 = C0 + OUT_DWORDS, L1, L2, PHI, NEXT };
    uint32_t next = NEXT;
#define OP(op_, ...) do { const uint32_t a_[] = { __VA_ARGS__ }; rdna4_icbc_emit_op(&s, (op_), a_, sizeof a_ / 4u); } while (0)
    rdna4_icbc_push(&s, 0x07230203u); rdna4_icbc_push(&s, 0x00010500u); rdna4_icbc_push(&s, 0u);
    rdna4_icbc_push(&s, 0u); rdna4_icbc_push(&s, 0u);
    OP(17, 1u);
    OP(14, 0u, 1u);
    if (flags & K_NO_WG) OP(15, 5u, MAIN, 0x6e69616du, 0u, V_OUT, V_NUM);
    else OP(15, 5u, MAIN, 0x6e69616du, 0u, V_OUT, V_NUM, V_WG, V_GID);
    OP(16, MAIN, 17u, 4u, 2u, 1u);
    OP(71, RT, 6u, 4u); OP(72, ST, 0u, 35u, 0u); OP(71, ST, 2u);
    OP(71, V_OUT, 34u, 0u); OP(71, V_OUT, 33u, 0u);
    OP(71, V_NUM, 11u, 24u);
    if (!(flags & K_NO_WG)) { OP(71, V_WG, 11u, 26u); OP(71, V_GID, 11u, 28u); }
    OP(19, VOID); OP(20, BOOL); OP(21, U32, 32u, 0u); OP(23, V3, U32, 3u); OP(33, FN, VOID);
    OP(32, P_IN, 1u, V3); OP(32, P_IN_U, 1u, U32); OP(29, RT, U32); OP(30, ST, RT);
    OP(32, P_ST, 12u, ST); OP(32, P_U, 12u, U32);
    OP(42, BOOL, FALSE_); OP(43, U32, SCOPE, 2u); OP(43, U32, SEM, 0x108u);
    for (uint32_t c = 0u; c < OUT_DWORDS; ++c) OP(43, U32, C0 + c, c);
    OP(59, P_ST, V_OUT, 12u); OP(59, P_IN, V_NUM, 1u);
    if (!(flags & K_NO_WG)) { OP(59, P_IN, V_WG, 1u); OP(59, P_IN, V_GID, 1u); }
    OP(54, VOID, MAIN, 0u, FN);
    OP(248, L0);
    OP(247, L2, 0u); OP(250, FALSE_, L1, L2);
    OP(248, L1); OP(249, L2);
    OP(248, L2);
    OP(245, U32, PHI, C0 + 7u, L1, C0 + 5u, L0);
    if (flags & K_BARRIER) OP(224, SCOPE, SCOPE, SEM);
    const uint32_t src[3] = { V_WG, V_NUM, V_GID };
    for (uint32_t b = 0u; b < 3u; ++b) {
        if ((flags & K_NO_WG) && b != 1u) continue;
        const uint32_t vec = next++;
        if (!((flags & K_CHAIN) && b == 0u)) OP(61, V3, vec, src[b]);
        for (uint32_t c = 0u; c < 3u; ++c) {
            const uint32_t x = next++, at = next++;
            if ((flags & K_CHAIN) && b == 0u) {
                const uint32_t p = next++;
                OP(65, P_IN_U, p, V_WG, C0 + c); OP(61, U32, x, p);
            } else {
                OP(81, U32, x, vec, c);
            }
            OP(65, P_U, at, V_OUT, C0, C0 + b * 3u + c); OP(62, at, x);
        }
    }
    const uint32_t at = next++;
    OP(65, P_U, at, V_OUT, C0, C0 + 9u); OP(62, at, PHI);
    OP(253); OP(56);
#undef OP
    assert(!s.oom);
    s.w[3] = next;
    *words = s.w;
    *count = s.len;
}

typedef struct {
    int threads; /* concurrentDispatchThreads */
    int indirect_range;
    uint32_t grid[3];
    uint32_t want[3]; /* counts the expander must write */
} case_t;

enum { SLOTS = 3, RUN = 1 }; /* the case sits in slot 1, reached through location 1 */

static void expand(const case_t *c, const uint32_t local[3], uint32_t flags, uint32_t disp[2][3],
                   uint32_t slot[RDNA4_ICB_V4_SLOT_STRIDE / 4u]) {
    const uint64_t tok = RDNA4_ICB_PSO_TOKEN_TAG | RDNA4_ICB_COMPUTE_PSO_BIT | 1ull;
    uint32_t *backing = calloc(1u, rdna4_icb_backing_bytes(SLOTS));
    assert(backing);
    rdna4_icb_header_t *h = (rdna4_icb_header_t *)backing;
    h->magic = RDNA4_ICB_MAGIC;
    h->max_command_count = SLOTS;
    h->command_types = RDNA4_ICB_COMPUTE_CMD_MASK;
    h->max_vertex_binds = 4u;
    h->slot_stride = RDNA4_ICB_SLOT_BYTES;
    rdna4_icb_compute_slot_t *s = (rdna4_icb_compute_slot_t *)((uint8_t *)backing + RDNA4_ICB_HEADER_BYTES) + RUN;
    assert(rdna4_icb_compute_slot_set_pipeline(s, 0u, tok));
    assert(rdna4_icb_compute_slot_set_dispatch(s, h->command_types, 0u,
        c->threads ? RDNA4_ICB_KIND_CONCURRENT_DISPATCH_THREADS : RDNA4_ICB_KIND_CONCURRENT_DISPATCH, c->grid, local));

    rdna4_icb_compute_v4_cfg_t cfg = { .max_output_slots = 1u, .num_buckets = 2u };
    uint32_t range[2] = { 0u, 0u };
    if (c->indirect_range) { cfg.use_indirect_range = 1u; range[0] = RUN; range[1] = 1u; }
    else { cfg.direct_location = RUN; cfg.direct_length = 1u; }
    static const uint32_t other[3] = { 64u, 1u, 1u };
    rdna4_icb_compute_v4_bucket_t bkt[2];
    rdna4_icb_compute_v4_bucket_init(&bkt[0], tok, other, flags, NULL);
    rdna4_icb_compute_v4_bucket_init(&bkt[1], tok, local, flags, NULL);

    uint32_t *w = NULL;
    size_t n = 0u;
    assert(rdna4_icb_emit_compute_v4_expand_spv(&w, &n) == 1);
    vm_t vm;
    vm_open(&vm, w, n);
    vm.bind[0][0] = (mem_t){ backing, rdna4_icb_backing_bytes(SLOTS) / 4u };
    vm.bind[0][1] = (mem_t){ (uint32_t *)&cfg, sizeof cfg / 4u };
    vm.bind[0][2] = (mem_t){ range, 2u };
    vm.bind[0][3] = (mem_t){ disp[0], 6u };
    vm.bind[0][4] = (mem_t){ slot, RDNA4_ICB_V4_SLOT_STRIDE / 4u };
    vm.bind[0][5] = (mem_t){ (uint32_t *)bkt, sizeof bkt / 4u };
    memset(disp, 0xa5, 6u * 4u);
    memset(slot, 0xa5, RDNA4_ICB_V4_SLOT_STRIDE);
    vm_run(&vm);
    vm_close(&vm);
    free(w);
    free(backing);
    assert(disp[0][0] == 0u && disp[0][1] == 0u && disp[0][2] == 0u);
}

/* Runs every workgroup's first and last invocation; returns the Metal threadgroups not run exactly once. */
static uint32_t run_kernel(const case_t *c, const uint32_t local[3], int kernel, int want_fold) {
    uint32_t *in = NULL, *w = NULL, disp[2][3], slot[RDNA4_ICB_V4_SLOT_STRIDE / 4u], out[OUT_DWORDS];
    size_t in_n = 0u, n = 0u;
    char why[256] = "";
    int folds = 0;
    build_kernel(kernel, &in, &in_n);
    assert(rdna4s_icb_v4_compute_lower(in, in_n, &w, &n, want_fold ? &folds : NULL, why, sizeof why) == 0);
    assert(folds == want_fold);
    maybe_spirv_val(w, n, "kernel");
    expand(c, local, folds ? RDNA4_ICB_COMPUTE_BUCKET_FOLD_GROUPS : 0u, disp, slot);
    for (uint32_t d = 0u; d < 3u && want_fold; ++d) assert(disp[1][d] == c->want[d]);

    uint32_t groups[3];
    for (uint32_t d = 0u; d < 3u; ++d) groups[d] = c->threads ? (c->grid[d] - 1u) / local[d] + 1u : c->grid[d];
    const uint32_t total = groups[0] * groups[1] * groups[2];
    uint8_t *hits = calloc(total, 1u);
    assert(hits);
    vm_t vm;
    vm_open(&vm, w, n);
    vm.bind[0][0] = (mem_t){ out, OUT_DWORDS };
    vm.bind[1][1] = (mem_t){ slot + 64u, RDNA4_ICB_V4_META_BYTES / 4u };
    for (uint32_t z = 0u; z < disp[1][2]; ++z)
    for (uint32_t y = 0u; y < disp[1][1]; ++y)
    for (uint32_t x = 0u; x < disp[1][0]; ++x)
    for (uint32_t last = 0u; last < 2u; ++last) {
        const uint32_t hw[3] = { x, y & 0xffffu, z & 0xffffu };
        for (uint32_t d = 0u; d < 3u; ++d) {
            vm.builtin[26][d] = hw[d];
            vm.builtin[24][d] = disp[1][d];
            vm.builtin[28][d] = hw[d] * local[d] + (last ? local[d] - 1u : 0u);
        }
        memset(out, 0xff, sizeof out);
        vm_run(&vm);
        if (out[9] == UINT32_MAX) { /* only a guarded kernel drops threads past the grid */
            assert(!(kernel & K_BARRIER) && c->threads && last);
            continue;
        }
        assert(out[9] == 5u);
        const uint32_t *g = out, *num = out + 3, *gid = out + 6;
        for (uint32_t d = 0u; d < 3u; ++d) {
            assert(g[d] < groups[d]);
            assert(gid[d] == g[d] * local[d] + (last ? local[d] - 1u : 0u));
            if (want_fold) assert(num[d] == groups[d]);
            if (!(kernel & K_BARRIER) && c->threads) assert(gid[d] < c->grid[d]);
        }
        if (!last) ++hits[(g[2] * groups[1] + g[1]) * groups[0] + g[0]];
    }
    uint32_t bad = 0u;
    for (uint32_t i = 0u; i < total; ++i) bad += hits[i] != 1u;
    vm_close(&vm);
    free(hits); free(w); free(in);
    return bad;
}

static void test_dispatches(void) {
    static const uint32_t local[3] = { 4u, 2u, 1u };
    static const case_t cases[] = {
        { 0, 0, { 3u, 5u, 7u }, { 3u, 5u, 7u } },
        { 0, 1, { 1u, 65535u, 1u }, { 1u, 65535u, 1u } },
        { 0, 0, { 70000u, 1u, 1u }, { 70000u, 1u, 1u } },
        { 1, 1, { 9u, 7u, 3u }, { 3u, 4u, 3u } },
        { 0, 0, { 1u, 65537u, 1u }, { 65537u, 1u, 1u } },
        { 0, 1, { 3u, 70000u, 1u }, { 210000u, 1u, 1u } },
        { 0, 1, { 2u, 1u, 70000u }, { 140000u, 1u, 1u } },
        { 1, 0, { 7u, 140001u, 1u }, { 140002u, 1u, 1u } },
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        assert(run_kernel(&cases[i], local, 0, 1) == 0u);
        assert(run_kernel(&cases[i], local, K_BARRIER, 1) == 0u);
        /* Without the fold only the over-range cases lose threadgroups. */
        assert((run_kernel(&cases[i], local, 0, 0) != 0u) == (i >= 4u));
    }
}

/* Totals past the 32-bit X count, and kernels that cannot fold, keep the encoded counts. */
static void test_unfolded_slots(void) {
    static const uint32_t local[3] = { 1u, 1u, 1u };
    const case_t huge[] = {
        { 0, 0, { 65536u, 65536u, 1u }, { 0u } },
        { 0, 0, { 2u, 70000u, 70000u }, { 0u } },
    };
    uint32_t disp[2][3], slot[RDNA4_ICB_V4_SLOT_STRIDE / 4u];
    for (size_t i = 0u; i < 2u; ++i) {
        expand(&huge[i], local, RDNA4_ICB_COMPUTE_BUCKET_FOLD_GROUPS, disp, slot);
        assert(memcmp(disp[1], huge[i].grid, sizeof disp[1]) == 0);
        assert(slot[64u + RDNA4_ICB_V4_META_FOLD_GROUPS] == 0u);
    }
    const case_t edge = { 0, 0, { 65535u, 65537u, 1u }, { 0u } };
    expand(&edge, local, RDNA4_ICB_COMPUTE_BUCKET_FOLD_GROUPS, disp, slot);
    assert(disp[1][0] == UINT32_MAX && disp[1][1] == 1u && disp[1][2] == 1u);

    for (int kernel = K_CHAIN; kernel <= (K_CHAIN | K_BARRIER); kernel += K_BARRIER) {
        uint32_t *in = NULL, *plain = NULL, *w = NULL;
        size_t in_n = 0u, plain_n = 0u, n = 0u;
        char why[256] = "";
        int folds = 1;
        build_kernel(kernel, &in, &in_n);
        assert(rdna4s_icb_v4_compute_lower(in, in_n, &plain, &plain_n, NULL, why, sizeof why) == 0);
        assert(rdna4s_icb_v4_compute_lower(in, in_n, &w, &n, &folds, why, sizeof why) == 0);
        assert(folds == 0 && n == plain_n && memcmp(w, plain, n * 4u) == 0);
        free(in); free(plain); free(w);
    }
}

/* A kernel that declares neither WorkgroupId nor GlobalInvocationId still sees Metal's grid size. */
static void test_missing_builtins(void) {
    for (int kernel = K_NO_WG; kernel <= (K_NO_WG | K_BARRIER); kernel += K_BARRIER) {
        uint32_t *in = NULL, *w = NULL, out[OUT_DWORDS] = { 0u };
        uint32_t meta[RDNA4_ICB_V4_META_BYTES / 4u] = { 1u, 70000u, 2u, 0u, 1u, 70000u, 2u, 0u, 1u, 1u, 1u, 0u };
        size_t in_n = 0u, n = 0u;
        char why[256] = "";
        int folds = 0;
        build_kernel(kernel, &in, &in_n);
        assert(rdna4s_icb_v4_compute_lower(in, in_n, &w, &n, &folds, why, sizeof why) == 0 && folds == 1);
        maybe_spirv_val(w, n, "missing");
        vm_t vm;
        vm_open(&vm, w, n);
        vm.bind[0][0] = (mem_t){ out, OUT_DWORDS };
        vm.bind[1][1] = (mem_t){ meta, RDNA4_ICB_V4_META_BYTES / 4u };
        vm.builtin[26][0] = vm.builtin[28][0] = 139999u;
        vm_run(&vm);
        assert(out[3] == 1u && out[4] == 70000u && out[5] == 2u && out[9] == 5u);
        vm_close(&vm);
        free(in); free(w);
    }
}

int main(void) {
    test_dispatches();
    test_unfolded_slots();
    test_missing_builtins();
    printf("test-icb-fold: ALL PASS\n");
    return 0;
}
#endif
