/*
 * gm_shader_cache.c - Implementation of SPIR-V reflection, Tier-2 memcache,
 * Seatbelt-safe atomic disk cache, WindowServer hot-swap state machine, and
 * persistent worker-pool + 64-slot coalescer coordinator.
 */
#include "gm_shader_cache.h"
#include "../garnet_m2vrt_bind.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/xattr.h>
#endif

/* ---- SPIR-V Binary Parser & Reflector ---- */

static int gm_spv_ensure_struct_arrays(gm_spv_id_t *slot, uint32_t n) {
    if (n == 0u) return 0;
    if (!slot->mem) {
        slot->mem = (uint32_t *)calloc(n, sizeof(uint32_t));
        slot->moff = (uint32_t *)malloc(n * sizeof(uint32_t));
        slot->mstride = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!slot->mem || !slot->moff || !slot->mstride) return -1;
        for (uint32_t i = 0u; i < n; ++i) {
            slot->moff[i] = 0xffffffffu;
            slot->mstride[i] = 0xffffffffu;
        }
    }
    return 0;
}

/* Preserve the logical alpha for blending, alpha-to-coverage, and subpassLoad
 * input-attachment reads on R8-backed A8Unorm color attachments. */
bool gm_spv_alpha_to_red(const uint32_t *words, size_t *count, uint32_t attachment_mask, uint32_t **patched) {
    gm_spv_mod_t mod;
    *patched = NULL;
    if (gm_spv_parse(words, *count, &mod, NULL, 0) != 0) return false;
    struct { uint32_t var, type; } outputs[16];
    size_t n = 0;
    bool ok = mod.has_ep && mod.ep_model == 4;
    for (uint32_t id = 1; ok && id < mod.bound; id++) {
        const gm_spv_id_t *var = &mod.id[id];
        if (var->op != 59 || var->sc != 3 || var->loc < 0 || var->loc >= 8 ||
            !(attachment_mask & (1u << var->loc))) continue;
        const uint32_t type = var->elem < mod.bound ? mod.id[var->elem].elem : mod.bound;
        ok = type < mod.bound && mod.id[type].op == 23 && mod.id[type].n == 4 && n < 16;
        if (ok) {
            outputs[n].var = id;
            outputs[n++].type = type;
        }
    }

    const uint32_t orig_bound = mod.bound;
    uint8_t *alpha_ids = NULL;
    bool has_input_var = false;
    if (ok && attachment_mask != 0u && orig_bound > 1u) {
        alpha_ids = (uint8_t *)calloc(orig_bound, 1u);
        if (!alpha_ids) {
            gm_spv_free(&mod);
            return false;
        }
        for (size_t pos = 5; pos < *count; pos += words[pos] >> 16) {
            const unsigned op = words[pos] & 0xffffu, width = words[pos] >> 16;
            if (op != 71u || width < 4u || words[pos + 2] != 43u) continue; /* OpDecorate InputAttachmentIndex */
            const uint32_t var_id = words[pos + 1];
            const uint32_t att_idx = words[pos + 3];
            if (var_id >= orig_bound || att_idx >= 8u || !(attachment_mask & (1u << att_idx))) continue;
            const gm_spv_id_t *var = &mod.id[var_id];
            if (var->op != 59u || var->sc != 0u || var->elem >= orig_bound) continue;
            const gm_spv_id_t *ptr = &mod.id[var->elem];
            if (ptr->op != 32u || ptr->elem >= orig_bound) continue;
            const gm_spv_id_t *img = &mod.id[ptr->elem];
            if (img->op == 25u && img->dim == 6u) { /* OpTypeImage Dim=SubpassData */
                alpha_ids[var_id] |= 1u;
                has_input_var = true;
            }
        }
    }

    uint32_t zero_types[16];
    uint32_t zero_ids[16];
    size_t n_zero_types = 0;
    size_t n_reads = 0;
    bool has_func = false;
    if (ok && has_input_var) {
        for (size_t pos = 5; ok && pos < *count; pos += words[pos] >> 16) {
            const unsigned op = words[pos] & 0xffffu, width = words[pos] >> 16;
            if (op == 54u) has_func = true;
            if (op == 61u && width >= 4u) { /* OpLoad */
                const uint32_t rid = words[pos + 2], ptr = words[pos + 3];
                if (rid < orig_bound && ptr < orig_bound && (alpha_ids[ptr] & 1u)) {
                    alpha_ids[rid] |= 2u;
                }
            } else if (op == 83u && width >= 4u) { /* OpCopyObject */
                const uint32_t rid = words[pos + 2], src = words[pos + 3];
                if (rid < orig_bound && src < orig_bound && (alpha_ids[src] & 2u)) {
                    alpha_ids[rid] |= 2u;
                }
            } else if (op == 98u && width >= 5u) { /* OpImageRead */
                const uint32_t rtype = words[pos + 1], img_id = words[pos + 3];
                if (img_id < orig_bound && (alpha_ids[img_id] & 2u)) {
                    if (rtype >= orig_bound || mod.id[rtype].op != 23u || mod.id[rtype].n != 4u) {
                        ok = false;
                        break;
                    }
                    bool found = false;
                    for (size_t k = 0; k < n_zero_types; k++) {
                        if (zero_types[k] == rtype) { found = true; break; }
                    }
                    if (!found) {
                        if (n_zero_types >= 16u) { ok = false; break; }
                        zero_types[n_zero_types++] = rtype;
                    }
                    n_reads++;
                }
            }
        }
        if (n_reads > 0u && !has_func) ok = false;
    }

    const uint32_t entry = mod.ep_id;
    uint32_t next = mod.bound;
    gm_spv_free(&mod);
    if (!ok || (!n && !n_reads)) {
        free(alpha_ids);
        return ok;
    }

    bool in_entry = false;
    size_t returns = 0;
    if (n > 0u) {
        for (size_t pos = 5; pos < *count; pos += words[pos] >> 16) {
            const unsigned op = words[pos] & 0xffffu;
            if (op == 54) in_entry = (words[pos] >> 16) >= 5 && words[pos + 2] == entry;
            if (op == 253 && in_entry) returns++;
        }
    }
    if (!returns && !n_reads) {
        free(alpha_ids);
        return true;
    }
    if (n > 0u &&
        (returns > (GM_SPV_MAX_ID_BOUND - next) / (2u * n) ||
         returns > (SIZE_MAX / sizeof(uint32_t) - *count) / (16u * n))) {
        free(alpha_ids);
        return false;
    }
    const size_t export_ids = (n > 0u && returns > 0u) ? (returns * 2u * n) : 0u;
    const size_t export_words = (n > 0u && returns > 0u) ? (returns * 16u * n) : 0u;
    if (n_reads > GM_SPV_MAX_ID_BOUND - next - export_ids ||
        n_zero_types > GM_SPV_MAX_ID_BOUND - next - export_ids - n_reads ||
        n_reads > (SIZE_MAX / sizeof(uint32_t) - *count - export_words) / 9u ||
        n_zero_types > (SIZE_MAX / sizeof(uint32_t) - *count - export_words - n_reads * 9u) / 3u) {
        free(alpha_ids);
        return false;
    }
    const size_t extra_words = export_words + n_reads * 9u + n_zero_types * 3u;
    uint32_t *out = malloc((*count + extra_words) * sizeof(*out));
    if (!out) {
        free(alpha_ids);
        return false;
    }
    for (size_t k = 0; k < n_zero_types; k++) {
        zero_ids[k] = next++;
    }
    memcpy(out, words, 5 * sizeof(*out));
    size_t used = 5;
    bool emitted_zeros = false;
    in_entry = false;
    for (size_t pos = 5; pos < *count; pos += words[pos] >> 16) {
        const unsigned op = words[pos] & 0xffffu, width = words[pos] >> 16;
        if (op == 54) {
            if (!emitted_zeros && n_zero_types > 0u) {
                for (size_t k = 0; k < n_zero_types; k++) {
                    const uint32_t z_words[] = { (3u << 16) | 46u, zero_types[k], zero_ids[k] };
                    memcpy(out + used, z_words, sizeof(z_words));
                    used += 3u;
                }
                emitted_zeros = true;
            }
            in_entry = width >= 5 && words[pos + 2] == entry;
        }
        if (op == 98u && width >= 5u && alpha_ids &&
            words[pos + 3] < orig_bound && (alpha_ids[words[pos + 3]] & 2u)) {
            const uint32_t rtype = words[pos + 1];
            const uint32_t orig_rid = words[pos + 2];
            uint32_t z_id = 0u;
            for (size_t k = 0; k < n_zero_types; k++) {
                if (zero_types[k] == rtype) { z_id = zero_ids[k]; break; }
            }
            const uint32_t raw_id = next++;
            memcpy(out + used, words + pos, width * sizeof(*out));
            out[used + 2] = raw_id;
            used += width;
            /* R8 input attachment reads (r, 0, 0, 1); swizzle to A8Unorm (0, 0, 0, r). */
            const uint32_t shuf_words[] = {
                (9u << 16) | 79u, rtype, orig_rid, z_id, raw_id, 0u, 1u, 2u, 4u,
            };
            memcpy(out + used, shuf_words, sizeof(shuf_words));
            used += 9u;
            continue;
        }
        if (op == 253 && in_entry && n > 0u) {
            for (size_t i = 0; i < n; i++) {
                const uint32_t var = outputs[i].var, type = outputs[i].type;
                const uint32_t value = next++, swizzled = next++;
                const uint32_t export_words_i[] = {
                    (4u << 16) | 61, type, value, var,                     /* OpLoad */
                    (9u << 16) | 79, type, swizzled, value, value, 3, 1, 2, 3, /* OpVectorShuffle */
                    (3u << 16) | 62, var, swizzled,                        /* OpStore */
                };
                memcpy(out + used, export_words_i, sizeof(export_words_i));
                used += sizeof(export_words_i) / sizeof(*out);
            }
        }
        memcpy(out + used, words + pos, width * sizeof(*out));
        used += width;
    }
    free(alpha_ids);
    out[3] = next;
    *patched = out;
    *count = used;
    return true;
}

/* The ABI indexes all storage images through one descriptor array. Its parallel
 * format table follows the same index, including indirect handles and mip runs. */
bool gm_spv_storage_alpha(const uint32_t *words, size_t *count, uint32_t **patched) {
    *patched = NULL;
    if (*count < 5 || *count > GM_XLATE_MAX_SPV / 4 || words[0] != GM_SPV_MAGIC) return false;
    size_t entries = 0, accesses = 0, annotations = 0, functions = 0;
    for (size_t pos = 5; pos < *count;) {
        uint32_t op = words[pos] & 0xffff, wc = words[pos] >> 16;
        if (!wc || wc > *count - pos) return false;
        if (op == 15) entries++;
        if (op == 98 || op == 99) accesses++;
        if (!annotations && op >= 19 && op <= 39) annotations = pos;
        if (!functions && op == 54) functions = pos;
        pos += wc;
    }
    if (!accesses) return true;
    gm_spv_mod_t m;
    if (!annotations || !functions || gm_spv_parse(words, *count, &m, NULL, 0)) return false;
    uint32_t uint_type = 0, bool_type = 0, bool_vec = 0, vec_type = 0;
    bool heap = false;
    for (uint32_t id = 1; id < m.bound; id++) {
        const gm_spv_id_t *v = &m.id[id];
        if (v->op == 21 && v->width == 32 && !v->signedness) uint_type = id;
        if (v->op == 20) bool_type = id;
        if (v->op == 23 && v->n == 4 && v->elem < m.bound && m.id[v->elem].op == 20) bool_vec = id;
        if (v->op == 23 && v->n == 4 && v->elem < m.bound && m.id[v->elem].op == 22 &&
            m.id[v->elem].width == 32) vec_type = id;
        if (v->op == 59 && v->set == 1 && v->binding == RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES) heap = true;
    }
    if (!heap || !vec_type) { gm_spv_free(&m); return true; }
    uint32_t next = m.bound;
    size_t cap = *count + entries + 64 + accesses * 40;
    uint32_t *out = NULL, *index = NULL;
    bool ok = false;
    if (!uint_type || next > GM_SPV_MAX_ID_BOUND - 16 || accesses > (GM_SPV_MAX_ID_BOUND - next - 16) / 8) goto done;
    out = malloc(cap * sizeof(*out));
    index = calloc(next, sizeof(*index));
    if (!out || !index) goto done;
    bool add_bool = !bool_type;
    if (add_bool) bool_type = next++;
    bool add_bool_vec = !bool_vec && words[1] < 0x10400;
    if (add_bool_vec) bool_vec = next++;
    uint32_t array = next++, block = next++, block_ptr = next++, word_ptr = next++, table = next++;
    uint32_t zero = next++, zeros = next++;
    size_t used = 5, changed = 0;
    memcpy(out, words, 5 * sizeof(*out));
#define EMIT(op, ...) do { const uint32_t args[] = {__VA_ARGS__}; \
    out[used++] = (uint32_t)((1 + sizeof(args)/sizeof(*args)) << 16) | (op); \
    memcpy(out + used, args, sizeof(args)); used += sizeof(args)/sizeof(*args); } while (0)
    for (size_t pos = 5; pos < *count;) {
        const uint32_t *i = words + pos;
        uint32_t wc = i[0] >> 16, op = i[0] & 0xffff;
        if (pos == annotations) {
            EMIT(71, array, 6, 4);                    /* ArrayStride */
            EMIT(72, block, 0, 35, 0);                /* Offset */
            EMIT(72, block, 0, 24);                   /* NonWritable */
            EMIT(71, block, 2);                       /* Block */
            EMIT(71, table, 34, 1);                   /* DescriptorSet */
            EMIT(71, table, 33, GM_A8_FORMAT_BINDING);
        }
        if (pos == functions) {
            if (add_bool) EMIT(20, bool_type);
            if (add_bool_vec) EMIT(23, bool_vec, bool_type, 4);
            EMIT(29, array, uint_type);               /* OpTypeRuntimeArray */
            EMIT(30, block, array);
            EMIT(32, block_ptr, 12, block);           /* StorageBuffer */
            EMIT(32, word_ptr, 12, uint_type);
            EMIT(59, block_ptr, table, 12);
            EMIT(43, uint_type, zero, 0);
            EMIT(46, vec_type, zeros);                /* OpConstantNull */
        }
        if (op == 15 && words[1] >= 0x10400) {
            if (wc == UINT16_MAX) goto done;
            memcpy(out + used, i, wc * sizeof(*out));
            out[used] += 1u << 16;
            used += wc;
            out[used++] = table;
        } else {
            if ((op == 65 || op == 66) && wc == 5 && i[2] < m.bound && i[3] < m.bound && i[4] < m.bound &&
                m.id[i[3]].set == 1 && m.id[i[3]].binding == RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES)
                index[i[2]] = i[4];
            if (op == 61 && wc >= 4 && i[1] < m.bound && i[2] < m.bound && i[3] < m.bound) {
                const gm_spv_id_t *image = &m.id[i[1]];
                if (image->op == 25 && image->sampled == 2 && image->elem == m.id[vec_type].elem)
                    index[i[2]] = index[i[3]];
            }
            if (op == 83 && wc == 4 && i[2] < m.bound && i[3] < m.bound) index[i[2]] = index[i[3]];
            bool read = op == 98;
            uint32_t image = read && wc >= 5 ? i[3] : op == 99 && wc >= 4 ? i[1] : 0;
            if (image && image < m.bound && index[image]) {
                uint32_t ptr = next++, flag = next++, cond = next++, converted = next++;
                EMIT(65, word_ptr, ptr, table, zero, index[image]);
                EMIT(61, uint_type, flag, ptr);
                EMIT(171, bool_type, cond, flag, zero); /* OpINotEqual */
                uint32_t raw = read ? next++ : i[3];
                if (read) {
                    if (i[1] != vec_type) goto done;
                    memcpy(out + used, i, wc * sizeof(*out));
                    out[used + 2] = raw;
                    used += wc;
                    EMIT(79, vec_type, converted, zeros, raw, 0, 0, 0, 4);
                } else {
                    EMIT(79, vec_type, converted, raw, raw, 3, 1, 2, 3);
                }
                uint32_t value = read ? i[2] : next++;
                /* SPIR-V before 1.4 requires a vector condition for a vector result. */
                if (words[1] < 0x10400) {
                    uint32_t pred = next++;
                    EMIT(80, bool_vec, pred, cond, cond, cond, cond);
                    cond = pred;
                }
                EMIT(169, vec_type, value, cond, converted, raw);
                if (!read) {
                    memcpy(out + used, i, wc * sizeof(*out));
                    out[used + 3] = value;
                    used += wc;
                }
                changed++;
            } else {
                memcpy(out + used, i, wc * sizeof(*out));
                used += wc;
            }
        }
        pos += wc;
    }
#undef EMIT
    if (changed) {
        out[3] = next;
        *count = used;
        *patched = out;
        out = NULL;
    }
    ok = true;
done:
    free(index);
    free(out);
    gm_spv_free(&m);
    return ok;
}

void gm_spv_free(gm_spv_mod_t *mod) {
    if (!mod) return;
    if (mod->id) {
        for (uint32_t i = 0u; i < mod->bound; ++i) {
            free(mod->id[i].mem);
            free(mod->id[i].moff);
            free(mod->id[i].mstride);
            free(mod->id[i].mnonwritable);
        }
        free(mod->id);
    }
    memset(mod, 0, sizeof(*mod));
}

int gm_spv_parse(const uint32_t *words, size_t count, gm_spv_mod_t *mod,
                 char *why, size_t why_cap) {
    if (mod) memset(mod, 0, sizeof(*mod));
    if (why && why_cap) why[0] = '\0';
    if (!words || !mod || count < 5u) {
        if (why && why_cap) snprintf(why, why_cap, "truncated SPIR-V header");
        return -1;
    }
    if (words[0] != GM_SPV_MAGIC) {
        if (why && why_cap) snprintf(why, why_cap, "bad SPIR-V magic");
        return -1;
    }
    uint32_t bound = words[3];
    if (bound == 0u || bound > GM_SPV_MAX_ID_BOUND) {
        if (why && why_cap) snprintf(why, why_cap, "SPIR-V id bound out of range");
        return -1;
    }

    mod->id = (gm_spv_id_t *)calloc(bound, sizeof(gm_spv_id_t));
    if (!mod->id) {
        if (why && why_cap) snprintf(why, why_cap, "out of memory");
        return -1;
    }
    mod->bound = bound;
    for (uint32_t i = 0u; i < bound; ++i) {
        mod->id[i].builtin = -1;
        mod->id[i].loc = -1;
        mod->id[i].set = -1;
        mod->id[i].binding = -1;
    }

    /* Two-pass decode: Pass 0 collects OpTypeStruct member counts & types/vars/caps;
     * Pass 1 attaches decorations (which precede types in SPIR-V!). */
    for (size_t pos = 5u; pos < count;) {
        uint32_t wc = words[pos] >> 16u;
        uint32_t op = words[pos] & 0xffffu;
        if (wc == 0u || pos + wc > count) {
            if (why && why_cap) snprintf(why, why_cap, "malformed SPIR-V instruction");
            gm_spv_free(mod);
            return -1;
        }
        const uint32_t *ins = words + pos;
        pos += wc;

        switch (op) {
        case 14u: /* OpMemoryModel, Logical addressing */
            mod->logical_addressing = wc == 3u && ins[1] == 0u;
            break;
        case 17u: /* OpCapability */
            if (wc >= 2u) {
                uint32_t cap = ins[1];
                if (cap == 45u) mod->cap_flags |= GM_SPV_IMAGE_GATHER_EXTENDED;
                else if (cap == 5301u) mod->cap_flags |= GM_SPV_RUNTIME_ARRAY;
                else if (cap == 5302u) mod->cap_flags |= GM_SPV_NONUNIFORM_BUFFERS;
                else if (cap == 5303u) mod->cap_flags |= GM_SPV_NONUNIFORM_SAMPLED;
                else if (cap == 5304u) mod->cap_flags |= GM_SPV_NONUNIFORM_STORAGE;
                else if (cap == 5305u) mod->cap_flags |= GM_SPV_NONUNIFORM_UNIFORM_TEXEL;
                else if (cap == 5306u) mod->cap_flags |= GM_SPV_NONUNIFORM_STORAGE_TEXEL;
                else if (cap == 5307u || cap == 5308u || cap == 5309u) mod->cap_flags |= GM_SPV_NONUNIFORM_OTHER;
                else if (cap >= 61u && cap <= 69u) mod->uses_subgroup = 1; /* GroupNonUniform* */
                else if (cap == 4471u || cap == 5192u || cap == 5364u) mod->uses_mlas = 1;
            }
            break;
        case 10u: /* OpExtension */
            if (wc >= 2u) {
                const char *ext = (const char *)&ins[1];
                if (memchr(ext, '\0', (wc - 1u) * sizeof(*ins)) &&
                    (strstr(ext, "multi_level_acceleration_structure") != NULL ||
                     strstr(ext, "AMDX_shader_enqueue") != NULL))
                    mod->uses_mlas = 1;
            }
            break;
        case 15u: /* OpEntryPoint */
            if (wc >= 4u && !mod->has_ep) {
                mod->has_ep = 1;
                mod->ep_model = ins[1];
                mod->ep_id = ins[2];
                const char *nm = (const char *)&ins[3];
                size_t max_chars = (wc - 3u) * 4u;
                size_t len = 0u;
                while (len < max_chars && len + 1u < sizeof(mod->ep_name) && nm[len] != '\0')
                    len++;
                memcpy(mod->ep_name, nm, len);
                mod->ep_name[len] = '\0';
            }
            break;
        case 20u: /* OpTypeBool */
            if (wc >= 2u && ins[1] < bound) mod->id[ins[1]].op = op;
            break;
        case 21u: /* OpTypeInt */
            if (wc >= 4u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].width = ins[2];
                mod->id[ins[1]].signedness = ins[3];
            }
            break;
        case 22u: /* OpTypeFloat */
            if (wc >= 3u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].width = ins[2];
            }
            break;
        case 23u: /* OpTypeVector */
        case 24u: /* OpTypeMatrix */
            if (wc >= 4u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].elem = ins[2];
                mod->id[ins[1]].n = ins[3];
            }
            break;
        case 25u: /* OpTypeImage */
            if (wc >= 8u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].elem = ins[2];
                mod->id[ins[1]].dim = ins[3];
                mod->id[ins[1]].arrayed = ins[5];
                mod->id[ins[1]].ms = ins[6];
                mod->id[ins[1]].sampled = ins[7];
            }
            break;
        case 26u: /* OpTypeSampler */
            if (wc >= 2u && ins[1] < bound) mod->id[ins[1]].op = op;
            break;
        case 27u: /* OpTypeSampledImage */
            if (wc >= 3u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].elem = ins[2];
            }
            break;
        case 28u: /* OpTypeArray */
            if (wc >= 4u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].elem = ins[2];
                mod->id[ins[1]].n = ins[3];
            }
            break;
        case 29u: /* OpTypeRuntimeArray */
            if (wc >= 3u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].elem = ins[2];
            }
            break;
        case 30u: /* OpTypeStruct */
            if (wc >= 2u && ins[1] < bound) {
                uint32_t nm = wc - 2u;
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].n = nm;
                if (nm > 0u) {
                    if (gm_spv_ensure_struct_arrays(&mod->id[ins[1]], nm) != 0) {
                        gm_spv_free(mod);
                        return -1;
                    }
                    for (uint32_t k = 0u; k < nm; ++k)
                        mod->id[ins[1]].mem[k] = ins[2u + k];
                }
            }
            break;
        case 32u: /* OpTypePointer */
            if (wc >= 4u && ins[1] < bound) {
                mod->id[ins[1]].op = op;
                mod->id[ins[1]].sc = ins[2];
                mod->id[ins[1]].elem = ins[3];
            }
            break;
        case 43u: /* OpConstant */
            if (wc >= 4u && ins[2] < bound) {
                mod->id[ins[2]].op = op;
                mod->id[ins[2]].elem = ins[1];
                mod->id[ins[2]].cval = ins[3];
            }
            break;
        case 59u: /* OpVariable */
            if (wc >= 4u && ins[2] < bound) {
                mod->id[ins[2]].op = op;
                mod->id[ins[2]].elem = ins[1];
                mod->id[ins[2]].sc = ins[3];
            }
            break;
        case 5341u: /* OpTypeAccelerationStructureKHR */
            if (wc >= 2u && ins[1] < bound) mod->id[ins[1]].op = op;
            break;
        default:
            break;
        }
    }

    /* Second pass: apply OpDecorate and OpMemberDecorate cleanly. */
    for (size_t pos = 5u; pos < count;) {
        uint32_t wc = words[pos] >> 16u;
        uint32_t op = words[pos] & 0xffffu;
        const uint32_t *ins = words + pos;
        pos += wc;

        if (op == 71u && wc >= 3u && ins[1] < bound) {
            gm_spv_id_t *t = &mod->id[ins[1]];
            uint32_t dec = ins[2];
            if (dec == 2u) t->block = 1u; /* Block */
            else if (dec == 3u) t->block = 2u; /* BufferBlock */
            else if (dec == 6u && wc >= 4u) t->stride = ins[3]; /* ArrayStride */
            else if (dec == 11u && wc >= 4u) t->builtin = (int32_t)ins[3]; /* BuiltIn */
            else if (dec == 24u) t->nonwritable = 1u;
            else if (dec == 25u) t->nonreadable = 1u;
            else if (dec == 30u && wc >= 4u) t->loc = (int32_t)ins[3]; /* Location */
            else if (dec == 33u && wc >= 4u) t->binding = (int32_t)ins[3]; /* Binding */
            else if (dec == 34u && wc >= 4u) t->set = (int32_t)ins[3]; /* DescriptorSet */
            else if (dec == 5300u) t->nonuniform = 1u; /* NonUniform */
        } else if (op == 72u && wc >= 4u && ins[1] < bound) {
            gm_spv_id_t *t = &mod->id[ins[1]];
            uint32_t m_idx = ins[2];
            uint32_t dec = ins[3];
            if (m_idx < t->n && t->moff && t->mstride) {
                if (dec == 35u && wc >= 5u) t->moff[m_idx] = ins[4]; /* Offset */
                else if (dec == 7u && wc >= 5u) t->mstride[m_idx] = ins[4]; /* MatrixStride */
                else if (dec == 24u && wc == 4u) { /* NonWritable */
                    if (!t->mnonwritable) t->mnonwritable = calloc(t->n, 1u);
                    if (t->mnonwritable) t->mnonwritable[m_idx] = 1u;
                }
            }
        }
    }
    return 0;
}

int gm_spv_reflect(const gm_spv_mod_t *mod, uint32_t stage_slot, gm_spv_refl_t *out) {
    (void)stage_slot;
    if (!mod || !out) return -1;
    memset(out, 0, sizeof(*out));
    out->cap_flags = mod->cap_flags;
    out->uses_subgroup = mod->uses_subgroup;
    out->uses_mlas = mod->uses_mlas;

    for (uint32_t id = 1u; id < mod->bound; ++id) {
        const gm_spv_id_t *v = &mod->id[id];
        if (v->op != 59u) continue; /* OpVariable only */

        /* Fragment outputs (StorageClass Output = 3, Location >= 0, not BuiltIn). */
        if (v->sc == 3u && v->loc >= 0 && v->loc < 32 && v->builtin < 0) {
            out->outmask |= (1u << (uint32_t)v->loc);
            if ((uint32_t)v->loc + 1u > out->nout)
                out->nout = (uint32_t)v->loc + 1u;
            continue;
        }
        /* PushConstant block size estimate. */
        if (v->sc == 9u && v->elem < mod->bound) {
            const gm_spv_id_t *pt = &mod->id[v->elem];
            if (pt->op == 32u && pt->elem < mod->bound) {
                const gm_spv_id_t *st = &mod->id[pt->elem];
                if (st->op == 30u && st->n > 0u && st->moff) {
                    uint32_t last = st->moff[st->n - 1u];
                    if (last != 0xffffffffu && last + 16u > out->push_size)
                        out->push_size = last + 16u;
                }
            }
            continue;
        }
        if (v->set < 0 || v->binding < 0) continue;
        if ((uint32_t)v->set >= GM_SPV_MAXSET || (uint32_t)v->binding >= GM_SPV_MAXBIND) continue;
        if (v->elem >= mod->bound) continue;
        const gm_spv_id_t *ptr = &mod->id[v->elem];
        if (ptr->op != 32u || ptr->elem >= mod->bound) continue;

        uint32_t tid = ptr->elem;
        uint32_t arr_count = 1u;
        uint8_t is_runtime = 0u;
        if (mod->id[tid].op == 28u) {
            if (mod->id[tid].n < mod->bound && mod->id[mod->id[tid].n].op == 43u)
                arr_count = mod->id[mod->id[tid].n].cval;
            tid = mod->id[tid].elem;
        } else if (mod->id[tid].op == 29u) {
            is_runtime = 1u;
            arr_count = 0u;
            tid = mod->id[tid].elem;
        }
        if (tid >= mod->bound) continue;
        const gm_spv_id_t *t = &mod->id[tid];

        VkDescriptorType dtype = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (t->op == 26u) {
            dtype = VK_DESCRIPTOR_TYPE_SAMPLER;
        } else if (t->op == 27u) {
            dtype = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        } else if (t->op == 25u) {
            if (t->dim == 5u) { /* DimBuffer */
                dtype = (t->sampled == 2u) ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER
                                           : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            } else if (t->dim == 6u) { /* DimSubpassData */
                dtype = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
            } else {
                dtype = (t->sampled == 2u) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                           : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            }
        } else if (t->op == 5341u) {
            dtype = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        } else if (t->op == 30u) {
            if (v->sc == 12u || t->block == 2u) dtype = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            else dtype = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        }

        gm_spv_bind_t *b = &out->bind[v->set][v->binding];
        bool readonly = v->nonwritable != 0u;
        if (dtype == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || dtype == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            const bool uniform = v->sc == 2u && t->block == 1u;
            const bool storage = (v->sc == 12u && t->block == 1u) || (v->sc == 2u && t->block == 2u);
            if (!readonly && storage && t->mnonwritable) {
                readonly = true;
                for (uint32_t m = 0u; m < t->n; ++m) readonly &= t->mnonwritable[m] != 0u;
            }
            readonly = ptr->sc == v->sc && t->op == 30u && (uniform || (storage && readonly));
        }
        // Aliased descriptors must agree before the binding proves read-only.
        b->writable = !readonly || (b->used && (b->writable || b->type != dtype || b->count != arr_count));
        b->used = 1u;
        b->runtime = is_runtime;
        b->count = arr_count;
        b->type = dtype;
        b->nonuniform = v->nonuniform;
    }
    return 0;
}

uint32_t gm_spv_readonly_compute_slots(const uint32_t *words, size_t bytes,
                                      const rdna4x_v4_bind_plan_t *plan) {
    const rdna4x_v4_stage_plan_t *stage = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    if (!stage || stage->argument_table_size || plan->uses_bindless_heap || bytes % sizeof(*words)) return 0u;

    gm_spv_mod_t mod;
    if (gm_spv_parse(words, bytes / sizeof(*words), &mod, NULL, 0u) != 0) return 0u;
    // Physical addresses can reach a buffer without going through its descriptor.
    gm_spv_refl_t *refl = mod.logical_addressing ? malloc(sizeof(*refl)) : NULL;
    uint32_t readonly = 0u, unknown = 0u;
    if (refl && gm_spv_reflect(&mod, 0u, refl) == 0) {
        for (uint32_t i = 0u; i < plan->nset0; ++i) {
            const rdna4x_v4_set0_binding_t *entry = &plan->set0[i];
            if (entry->source_kind != RDNA4X_V4_SET0_SRC_BUFFER || entry->slot_index >= 31u) continue;
            const gm_spv_bind_t *binding = entry->binding < GM_SPV_MAXBIND
                ? &refl->bind[0][entry->binding] : NULL;
            const uint32_t bit = 1u << entry->slot_index;
            if (entry->slot_stage == RDNA4X_V4_STAGE_KERNEL && entry->count == 1u &&
                binding && binding->used && !binding->runtime && binding->count == 1u && !binding->writable &&
                binding->type == entry->vk_type &&
                (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                 binding->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)) {
                readonly |= bit;
            } else {
                unknown |= bit;
            }
        }
    }
    free(refl);
    gm_spv_free(&mod);
    return readonly & ~unknown;
}

/* ---- Tier-2 In-Memory Shader Cache ---- */

struct gm_mc_parsed_v4 {
    rdna4x_v4_bind_plan_t bind_plan;
    bool                  needs_json_dict;
    bool                  has_ro_slots;
    uint32_t              ro_slots;
};

void gm_xlate_memcache_init(gm_xlate_memcache_t *mc, size_t cap_bytes) {
    if (!mc) return;
    memset(mc, 0, sizeof(*mc));
    mc->cap_bytes = cap_bytes ? cap_bytes : GM_XLATE_MEMCACHE_CAP;
    gm_fast_mutex_init(&mc->mu, GM_LOCK_RANK_CACHE, "xlate_memcache_mu");
}

void gm_xlate_memcache_destroy(gm_xlate_memcache_t *mc) {
    if (!mc) return;
    gm_fast_mutex_lock(&mc->mu);
    gm_mc_node_t *cur = mc->head;
    while (cur) {
        gm_mc_node_t *nxt = cur->next;
        free(cur->spv);
        free(cur->meta);
        free(cur->parsed_v4);
        free(cur);
        cur = nxt;
    }
    mc->head = NULL;
    mc->used_bytes = 0u;
    gm_fast_mutex_unlock(&mc->mu);
    gm_fast_mutex_destroy(&mc->mu);
}

static void gm_mc_evict_lru_locked(gm_xlate_memcache_t *mc, size_t need) {
    while (mc->head && mc->used_bytes + need > mc->cap_bytes) {
        gm_mc_node_t **victim_pp = &mc->head;
        uint64_t oldest = mc->head->lru;
        for (gm_mc_node_t **pp = &mc->head; *pp; pp = &(*pp)->next) {
            if ((*pp)->lru < oldest) {
                oldest = (*pp)->lru;
                victim_pp = pp;
            }
        }
        gm_mc_node_t *v = *victim_pp;
        *victim_pp = v->next;
        size_t sz = v->spv_len + v->meta_len;
        mc->used_bytes = (mc->used_bytes >= sz) ? (mc->used_bytes - sz) : 0u;
        free(v->spv);
        free(v->meta);
        free(v->parsed_v4);
        free(v);
    }
}

int gm_xlate_memcache_put(gm_xlate_memcache_t *mc, const char *sha,
                          const uint8_t *spv, size_t spv_len,
                          const uint8_t *meta, size_t meta_len) {
    if (!mc || !gm_xlate_sha_valid(sha) || !spv || spv_len == 0u ||
        spv_len > GM_XLATE_MAX_SPV || meta_len > GM_XLATE_MAX_META)
        return -EINVAL;
    size_t total = spv_len + meta_len;
    if (total > mc->cap_bytes) return -EFBIG;

    uint8_t *spv_copy = (uint8_t *)malloc(spv_len);
    uint8_t *meta_copy = meta_len ? (uint8_t *)malloc(meta_len) : NULL;
    if (!spv_copy || (meta_len && !meta_copy)) {
        free(spv_copy);
        free(meta_copy);
        return -ENOMEM;
    }
    memcpy(spv_copy, spv, spv_len);
    if (meta_len && meta) memcpy(meta_copy, meta, meta_len);

    gm_fast_mutex_lock(&mc->mu);
    for (gm_mc_node_t *n = mc->head; n; n = n->next) {
        if (strcmp(n->sha, sha) == 0) {
            size_t old_sz = n->spv_len + n->meta_len;
            mc->used_bytes = (mc->used_bytes >= old_sz) ? (mc->used_bytes - old_sz) : 0u;
            free(n->spv);
            free(n->meta);
            free(n->parsed_v4);
            n->parsed_v4 = NULL;
            n->spv = spv_copy;
            n->spv_len = spv_len;
            n->meta = meta_copy;
            n->meta_len = meta_len;
            n->lru = ++mc->seq;
            mc->used_bytes += total;
            gm_fast_mutex_unlock(&mc->mu);
            return 0;
        }
    }
    gm_mc_evict_lru_locked(mc, total);
    gm_mc_node_t *node = (gm_mc_node_t *)calloc(1u, sizeof(*node));
    if (!node) {
        free(spv_copy);
        free(meta_copy);
        gm_fast_mutex_unlock(&mc->mu);
        return -ENOMEM;
    }
    memcpy(node->sha, sha, 65u);
    node->spv = spv_copy;
    node->spv_len = spv_len;
    node->meta = meta_copy;
    node->meta_len = meta_len;
    node->lru = ++mc->seq;
    node->next = mc->head;
    mc->head = node;
    mc->used_bytes += total;
    gm_fast_mutex_unlock(&mc->mu);
    return 0;
}

int gm_xlate_memcache_get(gm_xlate_memcache_t *mc, const char *sha,
                          uint8_t **out_spv, size_t *out_spv_len,
                          uint8_t **out_meta, size_t *out_meta_len,
                          char *err, size_t err_cap) {
    if (out_spv) *out_spv = NULL;
    if (out_spv_len) *out_spv_len = 0u;
    if (out_meta) *out_meta = NULL;
    if (out_meta_len) *out_meta_len = 0u;
    if (err && err_cap) err[0] = '\0';
    if (!mc || !gm_xlate_sha_valid(sha)) return 0;

    gm_fast_mutex_lock(&mc->mu);
    for (gm_mc_node_t *n = mc->head; n; n = n->next) {
        if (strcmp(n->sha, sha) == 0) {
            n->lru = ++mc->seq;
            uint8_t *sc = out_spv ? (uint8_t *)malloc(n->spv_len) : NULL;
            uint8_t *mc_b = (out_meta && n->meta_len) ? (uint8_t *)malloc(n->meta_len + 1u) : NULL;
            if ((out_spv && !sc) || (out_meta && n->meta_len && !mc_b)) {
                free(sc);
                free(mc_b);
                gm_fast_mutex_unlock(&mc->mu);
                return -ENOMEM;
            }
            if (sc) memcpy(sc, n->spv, n->spv_len);
            if (mc_b && n->meta_len) {
                memcpy(mc_b, n->meta, n->meta_len);
                mc_b[n->meta_len] = '\0';
            }
            if (out_spv) *out_spv = sc;
            if (out_spv_len) *out_spv_len = n->spv_len;
            if (out_meta) *out_meta = mc_b;
            if (out_meta_len) *out_meta_len = n->meta_len;
            gm_fast_mutex_unlock(&mc->mu);
            return 1;
        }
    }
    gm_fast_mutex_unlock(&mc->mu);
    return 0;
}

bool gm_xlate_memcache_contains(gm_xlate_memcache_t *mc, const char *sha) {
    if (!mc || !gm_xlate_sha_valid(sha)) return false;
    gm_fast_mutex_lock(&mc->mu);
    bool found = false;
    for (gm_mc_node_t *n = mc->head; n; n = n->next) {
        if (strcmp(n->sha, sha) == 0) {
            n->lru = ++mc->seq;
            found = true;
            break;
        }
    }
    gm_fast_mutex_unlock(&mc->mu);
    return found;
}

bool gm_xlate_memcache_get_v4_parsed(gm_xlate_memcache_t *mc, const char *sha,
                                     rdna4x_v4_bind_plan_t *out_plan,
                                     bool *out_needs_json_dict,
                                     bool *out_has_ro_slots,
                                     uint32_t *out_ro_slots) {
    if (!mc || !gm_xlate_sha_valid(sha)) return false;
    gm_fast_mutex_lock(&mc->mu);
    bool hit = false;
    for (gm_mc_node_t *n = mc->head; n; n = n->next) {
        if (strcmp(n->sha, sha) == 0) {
            n->lru = ++mc->seq;
            if (n->parsed_v4) {
                if (out_plan) *out_plan = n->parsed_v4->bind_plan;
                if (out_needs_json_dict) *out_needs_json_dict = n->parsed_v4->needs_json_dict;
                if (out_has_ro_slots) *out_has_ro_slots = n->parsed_v4->has_ro_slots;
                if (out_ro_slots) *out_ro_slots = n->parsed_v4->ro_slots;
                hit = true;
            }
            break;
        }
    }
    gm_fast_mutex_unlock(&mc->mu);
    return hit;
}

void gm_xlate_memcache_put_v4_parsed(gm_xlate_memcache_t *mc, const char *sha,
                                     const rdna4x_v4_bind_plan_t *plan,
                                     bool needs_json_dict,
                                     bool has_ro_slots,
                                     uint32_t ro_slots) {
    if (!mc || !plan || !gm_xlate_sha_valid(sha)) return;
    gm_mc_parsed_v4_t *pv = (gm_mc_parsed_v4_t *)calloc(1u, sizeof(*pv));
    if (!pv) return;
    pv->bind_plan = *plan;
    pv->bind_plan.ro_slots = ro_slots;
    pv->needs_json_dict = needs_json_dict;
    pv->has_ro_slots = has_ro_slots;
    pv->ro_slots = ro_slots;

    gm_fast_mutex_lock(&mc->mu);
    for (gm_mc_node_t *n = mc->head; n; n = n->next) {
        if (strcmp(n->sha, sha) == 0) {
            free(n->parsed_v4);
            n->parsed_v4 = pv;
            n->lru = ++mc->seq;
            pv = NULL;
            break;
        }
    }
    gm_fast_mutex_unlock(&mc->mu);
    free(pv);
}

int gm_xlate_memcache_get_or_parse_v4(gm_xlate_memcache_t *mc, const char *sha,
                                      rdna4x_v4_bind_plan_t *out_plan,
                                      bool *out_needs_json_dict,
                                      uint32_t *out_ro_slots,
                                      bool *out_cache_hit,
                                      char *err, size_t err_cap) {
    if (out_cache_hit) *out_cache_hit = false;
    if (err && err_cap) err[0] = '\0';
    if (!mc || !out_plan || !gm_xlate_sha_valid(sha)) return -EINVAL;

    bool has_ro = false;
    bool needs_json = false;
    uint32_t ro_slots = 0u;
    if (gm_xlate_memcache_get_v4_parsed(mc, sha, out_plan, &needs_json, &has_ro, &ro_slots)) {
        if (has_ro) {
            if (out_needs_json_dict) *out_needs_json_dict = needs_json;
            if (out_ro_slots) *out_ro_slots = ro_slots;
            if (out_cache_hit) *out_cache_hit = true;
            return 0;
        }
    }

    uint8_t *spv = NULL, *meta = NULL;
    size_t spv_len = 0u, meta_len = 0u;
    int gr = gm_xlate_memcache_get(mc, sha, &spv, &spv_len, &meta, &meta_len, err, err_cap);
    if (gr != 1) {
        free(spv);
        free(meta);
        return (gr < 0) ? gr : -ENOENT;
    }
    if (!meta || meta_len == 0u) {
        free(spv);
        free(meta);
        if (err && err_cap) snprintf(err, err_cap, "missing metadata JSON");
        return -EINVAL;
    }
    if (rdna4x_v4_bind_plan_parse((const char *)meta, meta_len, out_plan, err, err_cap) != 0) {
        free(spv);
        free(meta);
        return -EINVAL;
    }
    needs_json = (out_plan->uses_bindless_heap != 0u) ||
                 (rdna4x_v4_meta_needs_json_dict((const char *)meta, meta_len) != 0);
    ro_slots = (spv && spv_len >= 20u && (spv_len & 3u) == 0u)
        ? gm_spv_readonly_compute_slots((const uint32_t *)spv, spv_len, out_plan) : 0u;
    out_plan->ro_slots = ro_slots;
    free(spv);
    free(meta);

    gm_xlate_memcache_put_v4_parsed(mc, sha, out_plan, needs_json, true, ro_slots);
    if (out_needs_json_dict) *out_needs_json_dict = needs_json;
    if (out_ro_slots) *out_ro_slots = ro_slots;
    return 0;
}

/* ---- Disk Cache Helpers ---- */

bool gm_xlate_sha_valid(const char *sha) {
    if (!sha) return false;
    for (int i = 0; i < 64; ++i) {
        if (!isxdigit((unsigned char)sha[i])) return false;
    }
    return sha[64] == '\0';
}

bool gm_xlate_key_valid(const char *key) {
    if (!key) return false;
    size_t n = strlen(key);
    if (n != 16u && n != 64u) return false;
    for (size_t i = 0u; i < n; ++i) {
        if (!isxdigit((unsigned char)key[i])) return false;
    }
    return true;
}

void gm_xlate_dir_key(char out[65], const char *xl_uuid_hex, const char *os_ver,
                      const uint8_t profile_fp[32]) {
    const char *parts[] = { GM_XLATE_V4_KEY_TAG, xl_uuid_hex ? xl_uuid_hex : "", os_ver ? os_ver : "" };
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    for (size_t i = 0u; i < 3u; ++i)
        gm_sha256_update(&ctx, parts[i], strlen(parts[i]) + 1u);
    gm_sha256_update(&ctx, profile_fp, 32u);
    uint8_t digest[32];
    gm_sha256_final(&ctx, digest);
    gm_hex_encode(digest, sizeof(digest), out);
}

static int gm_mkdir_p(const char *path, mode_t mode) {
    char tmp[GM_XLATE_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(tmp)) return -ENAMETOOLONG;
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -errno;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -errno;
    struct stat st;
    if (lstat(tmp, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode))
        return -ENOTDIR;
    return 0;
}

int gm_xlate_write_atomic_ex(const char *path, const void *data, size_t len,
                             int (*fsync_fn)(void *ctx, int fd), void *fsync_ctx) {
    if (!path || !path[0] || (!data && len > 0u)) return -EINVAL;
    char tmp[GM_XLATE_PATH_MAX + 64u];
    static _Atomic uint32_t seq = 0u;
    uint32_t s = atomic_fetch_add_explicit(&seq, 1u, memory_order_relaxed);
    int wn = snprintf(tmp, sizeof(tmp), "%s.tmp.%u.%u", path, (unsigned)getpid(), s);
    if (wn <= 0 || (size_t)wn >= sizeof(tmp)) return -ENAMETOOLONG;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -errno;
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, (const uint8_t *)data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno ? errno : EIO;
            close(fd);
            (void)unlink(tmp);
            return -e;
        }
        if (n == 0) {
            close(fd);
            (void)unlink(tmp);
            return -EIO;
        }
        off += (size_t)n;
    }

    /* Flush data before atomic rename; treat Seatbelt fsync denials as non-fatal
     * while failing closed on real I/O or out-of-space errors. */
    int fs_rc;
    do {
        errno = 0;
        fs_rc = fsync_fn ? fsync_fn(fsync_ctx, fd) : fsync(fd);
    } while (fs_rc != 0 && errno == EINTR);
    if (fs_rc != 0) {
        int e = errno ? errno : EIO;
        if (e != EPERM && e != EACCES && e != ENOTSUP && e != EOPNOTSUPP && e != EINVAL) {
            close(fd);
            (void)unlink(tmp);
            return -e;
        }
    }

    if (close(fd) != 0) {
        int e = errno ? errno : EIO;
        (void)unlink(tmp);
        return -e;
    }
    if (rename(tmp, path) != 0) {
        int e = errno ? errno : EIO;
        (void)unlink(tmp);
        return -e;
    }
    return 0;
}

int gm_xlate_write_atomic(const char *path, const void *data, size_t len) {
    return gm_xlate_write_atomic_ex(path, data, len, NULL, NULL);
}

int gm_xlate_store_cache_entry(const char *dir, gm_xlate_memcache_t *mc,
                               const char *sha,
                               const uint8_t *spv, size_t spv_len,
                               const uint8_t *meta, size_t meta_len,
                               int (*fsync_fn)(void *ctx, int fd), void *fsync_ctx,
                               bool *fell_back_to_mem_out) {
    if (fell_back_to_mem_out) *fell_back_to_mem_out = false;
    if (!gm_xlate_sha_valid(sha) || !spv || spv_len < 20u) return -EINVAL;

    if (!dir || !dir[0] || strcmp(dir, GM_XLATE_MEMCACHE_DIR) == 0) {
        if (!mc) return -EACCES;
        int mr = gm_xlate_memcache_put(mc, sha, spv, spv_len, meta, meta_len);
        if (mr == 0 && fell_back_to_mem_out) *fell_back_to_mem_out = true;
        return mr;
    }

    char spv_path[GM_XLATE_PATH_MAX], meta_path[GM_XLATE_PATH_MAX];
    if (snprintf(spv_path, sizeof(spv_path), "%s/%s.spv", dir, sha) >= (int)sizeof(spv_path) ||
        snprintf(meta_path, sizeof(meta_path), "%s/%s.meta.json", dir, sha) >= (int)sizeof(meta_path)) {
        return -ENAMETOOLONG;
    }

    int disk_rc = gm_mkdir_p(dir, 0700);
    if (disk_rc == 0 && meta && meta_len > 0u) {
        disk_rc = gm_xlate_write_atomic_ex(meta_path, meta, meta_len, fsync_fn, fsync_ctx);
    }
    if (disk_rc == 0) {
        disk_rc = gm_xlate_write_atomic_ex(spv_path, spv, spv_len, fsync_fn, fsync_ctx);
    }
    if (disk_rc == 0) {
        if (mc) (void)gm_xlate_memcache_put(mc, sha, spv, spv_len, meta, meta_len);
        return 0;
    }

    if (mc) {
        int mr = gm_xlate_memcache_put(mc, sha, spv, spv_len, meta, meta_len);
        if (mr == 0) {
            if (fell_back_to_mem_out) *fell_back_to_mem_out = true;
            return 0;
        }
    }
    return disk_rc;
}

static bool gm_dir_writable(const char *dir) {
    if (gm_mkdir_p(dir, 0700) != 0) return false;
    char probe[GM_XLATE_PATH_MAX + 48u];
    int n = snprintf(probe, sizeof(probe), "%s/.probe.%u", dir, (unsigned)getpid());
    if (n <= 0 || (size_t)n >= sizeof(probe)) return false;
    int fd = open(probe, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    close(fd);
    (void)unlink(probe);
    return true;
}

int gm_xlate_select_disk_cache(const char *user_cache_dir, const char *tmp_dir,
                               const char *sub_dir, const char *key,
                               char *out_dir, size_t out_cap) {
    if (!out_dir || out_cap == 0u || !gm_xlate_key_valid(key)) return 0;
    const char *sub = (sub_dir && sub_dir[0]) ? sub_dir : GM_XLATE_V4_CACHE_SUB;

    if (user_cache_dir && user_cache_dir[0]) {
        int n = snprintf(out_dir, out_cap, "%s/%s/%s", user_cache_dir, sub, key);
        if (n > 0 && (size_t)n < out_cap && gm_dir_writable(out_dir))
            return 1;
    }
    if (tmp_dir && tmp_dir[0]) {
        int n = snprintf(out_dir, out_cap, "%s/TemporaryItems/%s/%s", tmp_dir, sub, key);
        if (n > 0 && (size_t)n < out_cap && gm_dir_writable(out_dir))
            return 2;
    }
    snprintf(out_dir, out_cap, "%s", GM_XLATE_MEMCACHE_DIR);
    return 0;
}

typedef struct {
    char   name[256];
    size_t size;
    time_t mtime;
} gm_trim_file_t;

static int gm_trim_cmp_oldest(const void *a, const void *b) {
    const gm_trim_file_t *fa = (const gm_trim_file_t *)a;
    const gm_trim_file_t *fb = (const gm_trim_file_t *)b;
    if (fa->mtime < fb->mtime) return -1;
    if (fa->mtime > fb->mtime) return 1;
    return strcmp(fa->name, fb->name);
}

uint32_t gm_xlate_trim_dir(const char *dir, size_t max_bytes, uint64_t max_age_sec) {
    if (!dir || !dir[0] || strcmp(dir, GM_XLATE_MEMCACHE_DIR) == 0) return 0u;
    DIR *dp = opendir(dir);
    if (!dp) return 0u;

    gm_trim_file_t *files = NULL;
    size_t count = 0u, cap = 0u, total_bytes = 0u;
    time_t now_s = time(NULL);
    uint32_t removed = 0u;

    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[GM_XLATE_PATH_MAX + 300u];
        int n = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (n <= 0 || (size_t)n >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (max_age_sec > 0ull && now_s > st.st_mtime &&
            (uint64_t)(now_s - st.st_mtime) > max_age_sec) {
            if (unlink(full) == 0) removed++;
            continue;
        }
        if (count == cap) {
            size_t nc = cap ? cap * 2u : 64u;
            gm_trim_file_t *nf = (gm_trim_file_t *)realloc(files, nc * sizeof(*nf));
            if (!nf) break;
            files = nf;
            cap = nc;
        }
        snprintf(files[count].name, sizeof(files[count].name), "%s", de->d_name);
        files[count].size = (size_t)st.st_size;
        files[count].mtime = st.st_mtime;
        total_bytes += (size_t)st.st_size;
        count++;
    }
    closedir(dp);

    if (max_bytes > 0u && total_bytes > max_bytes && count > 0u) {
        qsort(files, count, sizeof(*files), gm_trim_cmp_oldest);
        for (size_t i = 0u; i < count && total_bytes > max_bytes; ++i) {
            char full[GM_XLATE_PATH_MAX + 300u];
            if (snprintf(full, sizeof(full), "%s/%s", dir, files[i].name) < (int)sizeof(full)) {
                if (unlink(full) == 0) {
                    total_bytes = (total_bytes >= files[i].size) ? (total_bytes - files[i].size) : 0u;
                    removed++;
                }
            }
        }
    }
    free(files);
    return removed;
}

bool gm_xlate_meta_needs_full_json(const char *meta, size_t len) {
    if (!meta || len == 0u) return false;
    /* Fast substring check skips heavy JSON dictionary materialization in steady state. */
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return true;
    memcpy(copy, meta, len);
    copy[len] = '\0';
    bool need = strstr(copy, "\"visible_function_tables\"") != NULL ||
                strstr(copy, "\"intersection_function_tables\"") != NULL ||
                strstr(copy, "\"ray_tracing\"") != NULL ||
                strstr(copy, "\"linked_symbols\"") != NULL;
    free(copy);
    return need;
}

bool gm_xlate_meta_is_v4_compatible(const char *meta, size_t len, bool allow_wmma) {
    if (!meta || len < 2u) return false;
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return false;
    memcpy(copy, meta, len);
    copy[len] = '\0';
    bool ok = false;
    if (strstr(copy, "\"abi_version\":4") != NULL || strstr(copy, "\"abi_version\": 4") != NULL) {
        ok = true;
    } else if (allow_wmma && strstr(copy, "\"wmma\"") != NULL) {
        ok = true;
    }
    free(copy);
    return ok;
}

/* ---- WindowServer Hot-Swap Fallback State Machine ---- */

void gm_hs_init(gm_hotswap_entry_t *e, uintptr_t fallback_handle, uint64_t now_ns) {
    if (!e) return;
    memset(e, 0, sizeof(*e));
    e->st = GM_HS_FALLBACK;
    e->created_ns = now_ns;
    e->last_poll_ns = now_ns;
    e->poll_interval_ns = UINT64_C(250000000);  /* 250 ms */
    e->min_age_ns       = UINT64_C(100000000);  /* 100 ms */
    e->meta_grace_ns    = UINT64_C(2000000000); /* 2.0 s */
    atomic_init(&e->refcnt, 0u);
    atomic_init(&e->active_handle, fallback_handle);
    e->old_handle = fallback_handle;
}

bool gm_hs_tick(gm_hotswap_entry_t *e, uint64_t now_ns, bool spv_ready, bool meta_ready) {
    if (!e || e->st != GM_HS_FALLBACK) return false;
    if (now_ns < e->created_ns || (now_ns - e->created_ns) < e->min_age_ns) return false;
    if (now_ns >= e->last_poll_ns && (now_ns - e->last_poll_ns) < e->poll_interval_ns) return false;
    e->last_poll_ns = now_ns;

    if (!spv_ready) return false;
    if (!meta_ready && (now_ns - e->created_ns) < e->meta_grace_ns) return false;
    if (e->attempts >= GM_HS_MAX_ATTEMPTS) {
        e->st = GM_HS_GAVEUP;
        return false;
    }
    e->attempts++;
    e->st = GM_HS_BUILDING;
    return true;
}

bool gm_hs_build_done(gm_hotswap_entry_t *e, bool ok, uintptr_t real_handle, uint64_t now_ns) {
    if (!e || e->st != GM_HS_BUILDING) return false;
    e->last_poll_ns = now_ns;
    if (ok && real_handle != 0u) {
        e->old_handle = atomic_exchange_explicit(&e->active_handle, real_handle, memory_order_acq_rel);
        e->st = GM_HS_SWAPPED;
        return true;
    }
    if (e->attempts >= GM_HS_MAX_ATTEMPTS) e->st = GM_HS_GAVEUP;
    else e->st = GM_HS_FALLBACK;
    return false;
}

uintptr_t gm_hs_acquire(gm_hotswap_entry_t *e) {
    if (!e) return 0u;
    atomic_fetch_add_explicit(&e->refcnt, 1u, memory_order_acq_rel);
    return atomic_load_explicit(&e->active_handle, memory_order_acquire);
}

bool gm_hs_release(gm_hotswap_entry_t *e, uintptr_t *retired_old_out) {
    if (retired_old_out) *retired_old_out = 0u;
    if (!e) return false;
    uint32_t prev = atomic_fetch_sub_explicit(&e->refcnt, 1u, memory_order_acq_rel);
    if (prev == 1u && e->st == GM_HS_SWAPPED && !e->old_retired && e->old_handle != 0u) {
        e->old_retired = true;
        if (retired_old_out) *retired_old_out = e->old_handle;
        return true;
    }
    return false;
}

/* ---- Bounded Single-Parse In-Process AIR Module Pool ---- */

int gm_xlate_modpool_init(gm_xlate_modpool_t *mp, uint32_t capacity) {
    if (!mp) return -EINVAL;
    memset(mp, 0, sizeof(*mp));
    if (capacity == 0u) capacity = GM_XLATE_MODPOOL_DEFAULT_CAP;
    mp->slots = (gm_xlate_mod_slot_t *)calloc(capacity, sizeof(*mp->slots));
    if (!mp->slots) return -ENOMEM;
    mp->cap = capacity;
    gm_mutex_init(&mp->mu, GM_LOCK_RANK_CACHE, "xlate_modpool_mu");
    if (pthread_cond_init(&mp->cv, NULL) != 0) {
        gm_mutex_destroy(&mp->mu);
        free(mp->slots);
        mp->slots = NULL;
        mp->cap = 0u;
        return -ENOMEM;
    }
    mp->initialized = true;
    return 0;
}

void gm_xlate_modpool_destroy(gm_xlate_modpool_t *mp) {
    if (!mp || !mp->initialized) return;
    gm_mutex_lock(&mp->mu);
    gm_xlate_mod_slot_t *slots = mp->slots;
    uint32_t cap = mp->cap;
    mp->slots = NULL;
    mp->cap = 0u;
    mp->initialized = false;
    gm_mutex_unlock(&mp->mu);

    for (uint32_t i = 0u; i < cap; ++i) {
        if (slots[i].state == GM_MOD_SLOT_READY && slots[i].handle && slots[i].destroy_fn) {
            slots[i].destroy_fn(slots[i].handle, slots[i].destroy_ctx);
        }
    }
    free(slots);
    pthread_cond_destroy(&mp->cv);
    gm_mutex_destroy(&mp->mu);
}

int gm_xlate_modpool_acquire(gm_xlate_modpool_t *mp,
                             const char *sha64,
                             const uint8_t *air, size_t air_len,
                             gm_xlate_mod_create_fn create_fn,
                             gm_xlate_mod_destroy_fn destroy_fn,
                             void *user_ctx,
                             gm_xlate_mod_lease_t *out_lease,
                             char *err, size_t err_cap) {
    if (out_lease) memset(out_lease, 0, sizeof(*out_lease));
    if (err && err_cap) err[0] = '\0';
    if (!mp || !mp->initialized || !gm_xlate_sha_valid(sha64) ||
        !air || air_len == 0u || !create_fn || !destroy_fn || !out_lease) {
        return -EINVAL;
    }

    gm_mutex_lock(&mp->mu);
    for (;;) {
        uint32_t free_idx = UINT32_MAX;
        uint32_t victim_idx = UINT32_MAX;
        uint64_t victim_lru = UINT64_MAX;

        for (uint32_t i = 0u; i < mp->cap; ++i) {
            gm_xlate_mod_slot_t *s = &mp->slots[i];
            if (s->state == GM_MOD_SLOT_READY && strcmp(s->sha, sha64) == 0) {
                s->refcnt++;
                s->lru = ++mp->lru_seq;
                atomic_fetch_add_explicit(&mp->hits, 1ull, memory_order_relaxed);
                out_lease->handle = s->handle;
                out_lease->slot = i;
                out_lease->pooled = true;
                out_lease->destroy_fn = s->destroy_fn;
                out_lease->destroy_ctx = s->destroy_ctx;
                gm_mutex_unlock(&mp->mu);
                return 0;
            }
            if (s->state == GM_MOD_SLOT_LOADING && strcmp(s->sha, sha64) == 0) {
                s->waiters++;
                while (s->state == GM_MOD_SLOT_LOADING)
                    pthread_cond_wait(&mp->cv, &mp->mu.mu);
                s->waiters--;
                if (s->state == GM_MOD_SLOT_READY) {
                    s->refcnt++;
                    s->lru = ++mp->lru_seq;
                    atomic_fetch_add_explicit(&mp->coalesced, 1ull, memory_order_relaxed);
                    out_lease->handle = s->handle;
                    out_lease->slot = i;
                    out_lease->pooled = true;
                    out_lease->destroy_fn = s->destroy_fn;
                    out_lease->destroy_ctx = s->destroy_ctx;
                    gm_mutex_unlock(&mp->mu);
                    return 0;
                }
                int fail_rc = s->load_rc ? s->load_rc : -EIO;
                if (err && err_cap && s->load_err[0]) {
                    snprintf(err, err_cap, "%s", s->load_err);
                }
                gm_mutex_unlock(&mp->mu);
                return fail_rc;
            }
            if (s->state == GM_MOD_SLOT_EMPTY && s->waiters == 0u) {
                if (free_idx == UINT32_MAX) free_idx = i;
            } else if (s->state == GM_MOD_SLOT_READY && s->refcnt == 0u && s->waiters == 0u) {
                if (s->lru < victim_lru) {
                    victim_lru = s->lru;
                    victim_idx = i;
                }
            }
        }

        uint32_t chosen = (free_idx != UINT32_MAX) ? free_idx : victim_idx;
        if (chosen == UINT32_MAX) {
            /* All pool slots are currently pinned or loading: fall back to an unpooled
             * transient handle so callers never block or fail under extreme fan-out. */
            gm_mutex_unlock(&mp->mu);
            void *transient = NULL;
            int rc = create_fn(air, air_len, &transient, err, err_cap, user_ctx);
            if (rc != 0 || !transient) return rc ? rc : -EIO;
            atomic_fetch_add_explicit(&mp->misses, 1ull, memory_order_relaxed);
            out_lease->handle = transient;
            out_lease->slot = UINT32_MAX;
            out_lease->pooled = false;
            out_lease->destroy_fn = destroy_fn;
            out_lease->destroy_ctx = user_ctx;
            return 0;
        }

        gm_xlate_mod_slot_t *s = &mp->slots[chosen];
        void *evict_handle = NULL;
        gm_xlate_mod_destroy_fn evict_destroy = NULL;
        void *evict_ctx = NULL;
        if (s->state == GM_MOD_SLOT_READY) {
            evict_handle = s->handle;
            evict_destroy = s->destroy_fn;
            evict_ctx = s->destroy_ctx;
            atomic_fetch_add_explicit(&mp->evictions, 1ull, memory_order_relaxed);
        }

        s->state = GM_MOD_SLOT_LOADING;
        memcpy(s->sha, sha64, 65u);
        s->handle = NULL;
        s->destroy_fn = NULL;
        s->destroy_ctx = NULL;
        s->refcnt = 0u;
        s->load_rc = 0;
        s->load_err[0] = '\0';
        gm_mutex_unlock(&mp->mu);

        if (evict_handle && evict_destroy) {
            evict_destroy(evict_handle, evict_ctx);
        }

        void *created = NULL;
        char local_err[256] = { 0 };
        int rc = create_fn(air, air_len, &created, local_err, sizeof(local_err), user_ctx);

        gm_mutex_lock(&mp->mu);
        if (rc == 0 && created != NULL) {
            s->handle = created;
            s->destroy_fn = destroy_fn;
            s->destroy_ctx = user_ctx;
            s->refcnt = 1u;
            s->lru = ++mp->lru_seq;
            s->state = GM_MOD_SLOT_READY;
            atomic_fetch_add_explicit(&mp->misses, 1ull, memory_order_relaxed);
            out_lease->handle = created;
            out_lease->slot = chosen;
            out_lease->pooled = true;
            out_lease->destroy_fn = destroy_fn;
            out_lease->destroy_ctx = user_ctx;
            pthread_cond_broadcast(&mp->cv);
            gm_mutex_unlock(&mp->mu);
            return 0;
        }
        int fail_rc = rc ? rc : -EIO;
        s->load_rc = fail_rc;
        snprintf(s->load_err, sizeof(s->load_err), "%s", local_err);
        s->state = GM_MOD_SLOT_EMPTY;
        if (err && err_cap && local_err[0]) {
            snprintf(err, err_cap, "%s", local_err);
        }
        pthread_cond_broadcast(&mp->cv);
        gm_mutex_unlock(&mp->mu);
        return fail_rc;
    }
}

void gm_xlate_modpool_release(gm_xlate_modpool_t *mp, gm_xlate_mod_lease_t *lease) {
    if (!lease || !lease->handle) return;
    if (!lease->pooled || !mp || !mp->initialized) {
        if (lease->destroy_fn) lease->destroy_fn(lease->handle, lease->destroy_ctx);
        memset(lease, 0, sizeof(*lease));
        return;
    }
    gm_mutex_lock(&mp->mu);
    if (lease->slot < mp->cap) {
        gm_xlate_mod_slot_t *s = &mp->slots[lease->slot];
        if (s->handle == lease->handle && s->refcnt > 0u) {
            s->refcnt--;
        }
    }
    gm_mutex_unlock(&mp->mu);
    memset(lease, 0, sizeof(*lease));
}

/* ---- Coordinator Lifecycle ---- */

int gm_shader_xlate_ctx_init(gm_shader_xlate_ctx_t *ctx, long ncpu, size_t stack_bytes,
                             const char *disk_dir, const char *bundle_seed_dir,
                             bool hide_bundle_spv) {
    if (!ctx) return -EINVAL;
    memset(ctx, 0, sizeof(*ctx));
    garnet_xlate_inflight_init(&ctx->inflight);
    gm_xlate_memcache_init(&ctx->memcache, GM_XLATE_MEMCACHE_CAP);
    (void)gm_xlate_modpool_init(&ctx->modpool, GM_XLATE_MODPOOL_DEFAULT_CAP);
    ctx->hide_bundle_spv = hide_bundle_spv;
    if (disk_dir) snprintf(ctx->disk_dir, sizeof(ctx->disk_dir), "%s", disk_dir);
    if (bundle_seed_dir) snprintf(ctx->bundle_seed_dir, sizeof(ctx->bundle_seed_dir), "%s", bundle_seed_dir);
    uint32_t workers = garnet_xlate_pool_worker_count(ncpu);
    if (garnet_xlate_pool_init(&ctx->pool, workers, stack_bytes) != 0)
        return -ENOMEM;
    ctx->pool_ready = true;
    return 0;
}

void gm_shader_xlate_ctx_destroy(gm_shader_xlate_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->pool_ready) {
        garnet_xlate_pool_shutdown(&ctx->pool);
        ctx->pool_ready = false;
    }
    gm_xlate_modpool_destroy(&ctx->modpool);
    garnet_xlate_inflight_destroy(&ctx->inflight);
    gm_xlate_memcache_destroy(&ctx->memcache);
}

/* ---- Persistent 3-Tier Disk Cache, UUID-Aware Pruning & Timely Eviction ---- */

static bool gm_cache_mkdir_p_nosym(const char *path, mode_t mode) {
    if (!path || path[0] != '/') return false;
    char tmp[GM_XLATE_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(tmp)) return false;
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            struct stat st;
            if (lstat(tmp, &st) == 0) {
                if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
            } else if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return false;
            }
            tmp[i] = '/';
        }
    }
    struct stat st;
    if (lstat(tmp, &st) == 0) {
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
        return access(tmp, W_OK | X_OK) == 0;
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return false;
    if (lstat(tmp, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return false;
    return access(tmp, W_OK | X_OK) == 0;
}

static void gm_cache_rm_tree_nosym(const char *path) {
    struct stat st;
    if (!path || lstat(path, &st) != 0) return;
    if (S_ISLNK(st.st_mode)) return; /* Never follow or traverse symlinks. */
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    DIR *dp = opendir(path);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char child[GM_XLATE_PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >= (int)sizeof(child))
            continue;
        struct stat cst;
        if (lstat(child, &cst) != 0 || S_ISLNK(cst.st_mode)) continue;
        if (S_ISDIR(cst.st_mode)) gm_cache_rm_tree_nosym(child);
        else (void)unlink(child);
    }
    closedir(dp);
    (void)rmdir(path);
}

uint64_t gm_cache_effective_budget(bool is_ws, uint64_t free_bytes,
                                   bool *disk_writes_ok, bool *drop_n1_grace) {
    bool writes = true;
    bool drop_n1 = false;
    uint64_t budget = is_ws ? GM_CACHE_BUDGET_WS_BYTES : GM_CACHE_BUDGET_APP_BYTES;
    if (free_bytes < GM_CACHE_PRESSURE_CRIT_FREE) {
        writes = false;
        drop_n1 = true;
        budget = is_ws ? GM_CACHE_CLAMP_WS_BYTES : GM_CACHE_CLAMP_APP_BYTES;
    } else if (free_bytes < GM_CACHE_PRESSURE_LOW_FREE) {
        drop_n1 = true;
        budget = is_ws ? GM_CACHE_CLAMP_WS_BYTES : GM_CACHE_CLAMP_APP_BYTES;
    }
    if (disk_writes_ok) *disk_writes_ok = writes;
    if (drop_n1_grace) *drop_n1_grace = drop_n1;
    return budget;
}

int gm_cache_mark_dir_hygiene_ex(const char *dir, bool allow_xattr) {
    if (!dir || dir[0] != '/') return -EINVAL;
    struct stat st;
    if (lstat(dir, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) return -ENOTDIR;
    char marker[GM_XLATE_PATH_MAX];
    if (snprintf(marker, sizeof(marker), "%s/.metadata_never_index", dir) >= (int)sizeof(marker))
        return -ENAMETOOLONG;
    int fd = open(marker, O_WRONLY | O_CREAT | O_NOFOLLOW, 0600);
    if (fd >= 0) close(fd);
#ifdef __APPLE__
    if (allow_xattr) {
        static const uint8_t kTmExcludePlist[] =
            "bplist00_\x10\x11" "com.apple.backupd\x08\x00\x00\x00\x00\x00\x00\x01\x01"
            "\x00\x00\x00\x00\x00\x00\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
            "\x00\x00\x00\x00\x00\x1c";
        (void)setxattr(dir, "com.apple.metadata:com_apple_backup_excludeItem",
                       kTmExcludePlist, sizeof(kTmExcludePlist) - 1u, 0, XATTR_NOFOLLOW);
    }
#else
    (void)allow_xattr;
#endif
    return 0;
}

int gm_cache_mark_dir_hygiene(const char *dir) {
    return gm_cache_mark_dir_hygiene_ex(dir, true);
}

int gm_cache_plan_tiers(bool is_ws, bool sandboxed, bool no_disk_cache,
                        const char *home_dir, const char *user_cache_dir,
                        const char *pcache_dir_override, const char *prog_name,
                        const char *xlate_key, const char *radv_uuid8,
                        const char *user_mesa_max_override, uint64_t free_bytes,
                        gm_cache_tier_plan_t *out) {
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    out->effective_budget_bytes = gm_cache_effective_budget(
        is_ws, free_bytes, &out->disk_writes_allowed, &out->drop_n1_grace);
    if (no_disk_cache) out->disk_writes_allowed = false;

    const char *prog = (prog_name && prog_name[0]) ? prog_name : "app";
    const char *ruuid = (radv_uuid8 && radv_uuid8[0]) ? radv_uuid8 : "default0";
    if (!sandboxed) {
        snprintf(out->pipecache_ro_seed, sizeof(out->pipecache_ro_seed),
                 "/private/var/tmp/garnet-pipecache.bin");
    }

    /* WindowServer MUST keep MESA_SHADER_CACHE_DISABLE=true (SIGBUS/ENOSPC safety). */
    if (is_ws) {
        out->mesa_cache_disable = true;
        snprintf(out->mesa_max_size, sizeof(out->mesa_max_size), "0");
    } else if (!out->disk_writes_allowed) {
        out->mesa_cache_disable = true;
        snprintf(out->mesa_max_size, sizeof(out->mesa_max_size), "0");
    } else {
        out->mesa_cache_disable = false;
        if (user_mesa_max_override && user_mesa_max_override[0]) {
            snprintf(out->mesa_max_size, sizeof(out->mesa_max_size), "%s", user_mesa_max_override);
        } else {
            snprintf(out->mesa_max_size, sizeof(out->mesa_max_size), "%s",
                     out->drop_n1_grace ? "128M" : "2G");
        }
    }

    if (!out->disk_writes_allowed) {
        out->use_memcache_only = true;
        snprintf(out->xlate_dir, sizeof(out->xlate_dir), "%s", GM_XLATE_MEMCACHE_DIR);
        return 0;
    }

    char root[GM_XLATE_PATH_MAX] = { 0 };
    bool have_root = false;
    if (is_ws) {
        /* WindowServer keeps xlate-v4 and msl-cache in _CS_DARWIN_USER_CACHE_DIR. */
        if (user_cache_dir && user_cache_dir[0] == '/') {
            if (snprintf(root, sizeof(root), "%s/org.garnet", user_cache_dir) < (int)sizeof(root) &&
                gm_cache_mkdir_p_nosym(root, 0700)) {
                have_root = true;
            }
        }
    } else if (!sandboxed) {
        /* Non-sandboxed apps share persistent $HOME/Library/Caches/org.garnet, fallback user_cache_dir. */
        if (home_dir && home_dir[0] == '/') {
            if (snprintf(root, sizeof(root), "%s/Library/Caches/org.garnet", home_dir) < (int)sizeof(root) &&
                gm_cache_mkdir_p_nosym(root, 0700)) {
                have_root = true;
            }
        }
        if (!have_root && user_cache_dir && user_cache_dir[0] == '/') {
            if (snprintf(root, sizeof(root), "%s/org.garnet", user_cache_dir) < (int)sizeof(root) &&
                gm_cache_mkdir_p_nosym(root, 0700)) {
                have_root = true;
            }
        }
    } else {
        /* Sandboxed apps stay inside per-container _CS_DARWIN_USER_CACHE_DIR/org.garnet. */
        if (user_cache_dir && user_cache_dir[0] == '/') {
            if (snprintf(root, sizeof(root), "%s/org.garnet", user_cache_dir) < (int)sizeof(root) &&
                gm_cache_mkdir_p_nosym(root, 0700)) {
                have_root = true;
            }
        }
    }

    if (!have_root) {
        out->use_memcache_only = true;
        out->disk_writes_allowed = false;
        out->mesa_cache_disable = true;
        snprintf(out->xlate_dir, sizeof(out->xlate_dir), "%s", GM_XLATE_MEMCACHE_DIR);
        return -1;
    }

    snprintf(out->cache_root, sizeof(out->cache_root), "%s", root);
    (void)gm_cache_mark_dir_hygiene_ex(out->cache_root, !sandboxed);

    snprintf(out->xlate_parent, sizeof(out->xlate_parent), "%s/xlate-v4", root);
    if (gm_xlate_key_valid(xlate_key)) {
        snprintf(out->xlate_dir, sizeof(out->xlate_dir), "%s/%s", out->xlate_parent, xlate_key);
        (void)gm_cache_mkdir_p_nosym(out->xlate_dir, 0700);
    } else {
        snprintf(out->xlate_dir, sizeof(out->xlate_dir), "%s", GM_XLATE_MEMCACHE_DIR);
    }

    snprintf(out->msl_dir, sizeof(out->msl_dir), "%s/msl-cache", root);
    (void)gm_cache_mkdir_p_nosym(out->msl_dir, 0700);

    if (pcache_dir_override && pcache_dir_override[0] == '/') {
        snprintf(out->pipecache_path, sizeof(out->pipecache_path), "%s/garnet-pipecache.%s.bin",
                 pcache_dir_override, prog);
    } else if (is_ws) {
        snprintf(out->pipecache_path, sizeof(out->pipecache_path),
                 "/private/var/tmp/garnet-pipecache.bin");
    } else {
        char pc_dir[GM_XLATE_PATH_MAX];
        snprintf(pc_dir, sizeof(pc_dir), "%s/pipecache", root);
        (void)gm_cache_mkdir_p_nosym(pc_dir, 0700);
        snprintf(out->pipecache_path, sizeof(out->pipecache_path), "%s/%s.bin", pc_dir, prog);
    }

    if (!out->mesa_cache_disable) {
        snprintf(out->radv_parent, sizeof(out->radv_parent), "%s/radv-cache", root);
        snprintf(out->radv_dir, sizeof(out->radv_dir), "%s/%s", out->radv_parent, ruuid);
        (void)gm_cache_mkdir_p_nosym(out->radv_dir, 0700);
    }
    return 0;
}

bool gm_cache_touch_on_hit(const char *path, uint64_t now_sec) {
    if (!path || path[0] != '/') return false;
    struct stat st;
    if (lstat(path, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode))
        return false;
    uint64_t mt = (st.st_mtime > 0) ? (uint64_t)st.st_mtime : 0ull;
    if (now_sec <= mt || (now_sec - mt) <= GM_CACHE_TOUCH_INTERVAL_SEC)
        return false;
    struct timespec ts[2];
    ts[0].tv_sec = (time_t)now_sec;
    ts[0].tv_nsec = 0;
    ts[1].tv_sec = (time_t)now_sec;
    ts[1].tv_nsec = 0;
    return utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW) == 0;
}

uint32_t gm_cache_touch_render_pair(const char *dir, const char *sha, uint64_t now_sec) {
    if (!dir || !gm_xlate_sha_valid(sha)) return 0u;
    static const char *const kExts[] = { ".spv", ".meta.json", ".v.spv", ".f.spv", ".v.meta.json", ".f.meta.json" };
    uint32_t touched = 0u;
    for (size_t i = 0u; i < sizeof(kExts) / sizeof(kExts[0]); ++i) {
        char p[GM_XLATE_PATH_MAX];
        if (snprintf(p, sizeof(p), "%s/%s%s", dir, sha, kExts[i]) < (int)sizeof(p)) {
            if (gm_cache_touch_on_hit(p, now_sec)) touched++;
        }
    }
    return touched;
}

int gm_cache_write_keymeta(const char *key_dir, const char *xl_uuid, const char *os_ver) {
    if (!key_dir || !xl_uuid || !os_ver) return -EINVAL;
    char p[GM_XLATE_PATH_MAX];
    if (snprintf(p, sizeof(p), "%s/.keymeta", key_dir) >= (int)sizeof(p)) return -ENAMETOOLONG;
    char body[256];
    int n = snprintf(body, sizeof(body), "xl_uuid=%s\nos_ver=%s\n", xl_uuid, os_ver);
    if (n <= 0 || (size_t)n >= sizeof(body)) return -EINVAL;
    return gm_xlate_write_atomic(p, body, (size_t)n);
}

static bool gm_cache_read_keymeta(const char *key_dir, char *xl_out, size_t xl_cap,
                                  char *os_out, size_t os_cap) {
    if (!key_dir || !xl_out || !os_out) return false;
    xl_out[0] = '\0';
    os_out[0] = '\0';
    char p[GM_XLATE_PATH_MAX];
    if (snprintf(p, sizeof(p), "%s/.keymeta", key_dir) >= (int)sizeof(p)) return false;
    int fd = open(p, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    char buf[256];
    ssize_t n = read(fd, buf, sizeof(buf) - 1u);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strncmp(line, "xl_uuid=", 8u) == 0) snprintf(xl_out, xl_cap, "%s", line + 8u);
        else if (strncmp(line, "os_ver=", 7u) == 0) snprintf(os_out, os_cap, "%s", line + 7u);
        line = nl ? (nl + 1) : NULL;
    }
    return xl_out[0] != '\0';
}

typedef struct {
    char     path[GM_XLATE_PATH_MAX];
    char     gen_id[160];
    uint64_t mtime;
} gm_stale_dir_t;

static int gm_stale_dir_cmp_desc(const void *a, const void *b) {
    const gm_stale_dir_t *da = (const gm_stale_dir_t *)a;
    const gm_stale_dir_t *db = (const gm_stale_dir_t *)b;
    if (da->mtime > db->mtime) return -1;
    if (da->mtime < db->mtime) return 1;
    return strcmp(da->path, db->path);
}

uint32_t gm_cache_prune_stale_keys(const char *xlate_parent_dir, const char *active_key,
                                   const char *active_xl_uuid, const char *active_os_ver,
                                   uint64_t now_sec, uint64_t free_bytes) {
    if (!xlate_parent_dir || !active_key || !active_xl_uuid || !active_os_ver) return 0u;
    DIR *dp = opendir(xlate_parent_dir);
    if (!dp) return 0u;

    bool drop_n1 = false;
    (void)gm_cache_effective_budget(false, free_bytes, NULL, &drop_n1);

    gm_stale_dir_t *cands = NULL;
    size_t ncands = 0u, cap = 0u;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (strcmp(de->d_name, active_key) == 0) continue;
        char sub[GM_XLATE_PATH_MAX];
        if (snprintf(sub, sizeof(sub), "%s/%s", xlate_parent_dir, de->d_name) >= (int)sizeof(sub))
            continue;
        struct stat st;
        if (lstat(sub, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) continue;

        char xl[96], ov[64];
        bool has_meta = gm_cache_read_keymeta(sub, xl, sizeof(xl), ov, sizeof(ov));
        /* NEVER purge sibling profileFp dirs sharing the same (xl_uuid, os_ver)! */
        if (has_meta && strcmp(xl, active_xl_uuid) == 0 && strcmp(ov, active_os_ver) == 0)
            continue;

        if (ncands == cap) {
            size_t ncap = cap ? cap * 2u : 16u;
            gm_stale_dir_t *nc = (gm_stale_dir_t *)realloc(cands, ncap * sizeof(*cands));
            if (!nc) break;
            cands = nc;
            cap = ncap;
        }
        snprintf(cands[ncands].path, sizeof(cands[ncands].path), "%s", sub);
        if (has_meta) snprintf(cands[ncands].gen_id, sizeof(cands[ncands].gen_id), "%s|%s", xl, ov);
        else snprintf(cands[ncands].gen_id, sizeof(cands[ncands].gen_id), "legacy|%s", de->d_name);
        cands[ncands].mtime = (st.st_mtime > 0) ? (uint64_t)st.st_mtime : 0ull;
        ncands++;
    }
    closedir(dp);

    if (ncands > 1u) qsort(cands, ncands, sizeof(*cands), gm_stale_dir_cmp_desc);

    /* Retain newest N-1 previous (xl_uuid, os_ver) generation for 7d unless < 4 GiB free. */
    char kept_gen[160] = { 0 };
    uint32_t removed = 0u;
    for (size_t i = 0u; i < ncands; ++i) {
        bool within_grace = (!drop_n1) && (now_sec >= cands[i].mtime) &&
                            ((now_sec - cands[i].mtime) <= GM_CACHE_N1_GRACE_SEC);
        if (within_grace && kept_gen[0] == '\0') {
            snprintf(kept_gen, sizeof(kept_gen), "%s", cands[i].gen_id);
            continue;
        }
        if (within_grace && kept_gen[0] != '\0' && strcmp(kept_gen, cands[i].gen_id) == 0) {
            continue; /* Same N-1 generation sibling profileFp dir stays within 7d grace. */
        }
        gm_cache_rm_tree_nosym(cands[i].path);
        removed++;
    }
    free(cands);
    return removed;
}

uint32_t gm_cache_prune_radv_dirs(const char *radv_parent_dir, const char *active_radv_uuid8,
                                  uint64_t now_sec, uint64_t free_bytes) {
    if (!radv_parent_dir || !active_radv_uuid8 || !active_radv_uuid8[0]) return 0u;
    DIR *dp = opendir(radv_parent_dir);
    if (!dp) return 0u;

    bool drop_n1 = false;
    (void)gm_cache_effective_budget(false, free_bytes, NULL, &drop_n1);

    gm_stale_dir_t *cands = NULL;
    size_t ncands = 0u, cap = 0u;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        /* NEVER touch active radv-cache/<active_radv_uuid8> directory! */
        if (strcmp(de->d_name, active_radv_uuid8) == 0) continue;
        char sub[GM_XLATE_PATH_MAX];
        if (snprintf(sub, sizeof(sub), "%s/%s", radv_parent_dir, de->d_name) >= (int)sizeof(sub))
            continue;
        struct stat st;
        if (lstat(sub, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) continue;
        if (ncands == cap) {
            size_t ncap = cap ? cap * 2u : 8u;
            gm_stale_dir_t *nc = (gm_stale_dir_t *)realloc(cands, ncap * sizeof(*cands));
            if (!nc) break;
            cands = nc;
            cap = ncap;
        }
        snprintf(cands[ncands].path, sizeof(cands[ncands].path), "%s", sub);
        cands[ncands].gen_id[0] = '\0';
        cands[ncands].mtime = (st.st_mtime > 0) ? (uint64_t)st.st_mtime : 0ull;
        ncands++;
    }
    closedir(dp);

    if (ncands > 1u) qsort(cands, ncands, sizeof(*cands), gm_stale_dir_cmp_desc);

    uint32_t removed = 0u;
    for (size_t i = 0u; i < ncands; ++i) {
        bool keep_n1 = (i == 0u) && (!drop_n1) && (now_sec >= cands[i].mtime) &&
                       ((now_sec - cands[i].mtime) <= GM_CACHE_N1_GRACE_SEC);
        if (keep_n1) continue;
        gm_cache_rm_tree_nosym(cands[i].path);
        removed++;
    }
    free(cands);
    return removed;
}

typedef struct {
    char     path[GM_XLATE_PATH_MAX];
    uint64_t size;
    uint64_t mtime;
    bool     is_tmp;
} gm_tier_file_t;

static int gm_tier_file_cmp_asc(const void *a, const void *b) {
    const gm_tier_file_t *fa = (const gm_tier_file_t *)a;
    const gm_tier_file_t *fb = (const gm_tier_file_t *)b;
    if (fa->mtime < fb->mtime) return -1;
    if (fa->mtime > fb->mtime) return 1;
    return strcmp(fa->path, fb->path);
}

static void gm_cache_collect_files(const char *dir, const char *skip_prefix,
                                   gm_tier_file_t **arr, size_t *n, size_t *cap) {
    if (skip_prefix && skip_prefix[0]) {
        size_t sl = strlen(skip_prefix);
        if (strncmp(dir, skip_prefix, sl) == 0 && (dir[sl] == '\0' || dir[sl] == '/'))
            return;
    }
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        if (strcmp(de->d_name, ".trim.lock") == 0 ||
            strcmp(de->d_name, ".metadata_never_index") == 0 ||
            strcmp(de->d_name, ".keymeta") == 0)
            continue;
        char child[GM_XLATE_PATH_MAX];
        if (snprintf(child, sizeof(child), "%s/%s", dir, de->d_name) >= (int)sizeof(child))
            continue;
        struct stat st;
        if (lstat(child, &st) != 0 || S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            gm_cache_collect_files(child, skip_prefix, arr, n, cap);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        if (*n == *cap) {
            size_t ncap = *cap ? (*cap * 2u) : 64u;
            gm_tier_file_t *na = (gm_tier_file_t *)realloc(*arr, ncap * sizeof(**arr));
            if (!na) break;
            *arr = na;
            *cap = ncap;
        }
        gm_tier_file_t *e = &(*arr)[(*n)++];
        snprintf(e->path, sizeof(e->path), "%s", child);
        e->size = (st.st_size > 0) ? (uint64_t)st.st_size : 0ull;
        e->mtime = (st.st_mtime > 0) ? (uint64_t)st.st_mtime : 0ull;
        e->is_tmp = (strstr(de->d_name, ".tmp") != NULL);
    }
    closedir(dp);
}

int gm_cache_trim_tier(const char *cache_root, uint64_t budget_bytes,
                       uint64_t now_sec, const char *skip_abs_prefix,
                       gm_cache_trim_stats_t *stats_out) {
    gm_cache_trim_stats_t st;
    memset(&st, 0, sizeof(st));
    if (!cache_root || cache_root[0] != '/') return -EINVAL;

    char lock_path[GM_XLATE_PATH_MAX];
    if (snprintf(lock_path, sizeof(lock_path), "%s/.trim.lock", cache_root) >= (int)sizeof(lock_path))
        return -ENAMETOOLONG;
    int lfd = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (lfd < 0) return -errno;
    if (flock(lfd, LOCK_EX | LOCK_NB) != 0) {
        st.lock_busy = true;
        close(lfd);
        if (stats_out) *stats_out = st;
        return 0;
    }

    gm_tier_file_t *files = NULL;
    size_t nfiles = 0u, cap = 0u;
    gm_cache_collect_files(cache_root, skip_abs_prefix, &files, &nfiles, &cap);

    uint64_t total = 0u;
    for (size_t i = 0u; i < nfiles; ++i) total += files[i].size;
    st.bytes_before = total;

    /* Pass 0: reap orphaned .tmp* files > 1h; Pass 1: prune entries > 60d TTL. */
    size_t remain = 0u;
    for (size_t i = 0u; i < nfiles; ++i) {
        uint64_t age = (now_sec >= files[i].mtime) ? (now_sec - files[i].mtime) : 0ull;
        if (files[i].is_tmp) {
            if (age > GM_CACHE_TMP_REAP_SEC) {
                if (unlink(files[i].path) == 0) {
                    st.reaped_tmp++;
                    total -= files[i].size;
                }
            }
            continue;
        }
        if (age < GM_CACHE_ACTIVE_SKIP_SEC) {
            st.skipped_active++;
            continue; /* Skip recently written active entries. */
        }
        if (age > GM_CACHE_TTL_SEC) {
            if (unlink(files[i].path) == 0) {
                st.ttl_evicted++;
                total -= files[i].size;
                continue;
            }
        }
        files[remain++] = files[i];
    }

    /* Pass 2: 90% -> 70% hysteresis LRU based on mtime (APFS-safe). */
    uint64_t high_water = (budget_bytes / 10u) * 9u;
    uint64_t low_water  = (budget_bytes / 10u) * 7u;
    if (budget_bytes > 0u && total > high_water && remain > 0u) {
        qsort(files, remain, sizeof(*files), gm_tier_file_cmp_asc);
        for (size_t i = 0u; i < remain && total > low_water; ++i) {
            if (unlink(files[i].path) == 0) {
                st.lru_evicted++;
                total -= files[i].size;
            }
        }
    }

    st.bytes_after = total;
    free(files);
    (void)flock(lfd, LOCK_UN);
    close(lfd);
    if (stats_out) *stats_out = st;
    return 0;
}

int gm_pipecache_loading_begin(const char *pc_path, int pid,
                               char *out_sentinel, size_t cap) {
    if (!pc_path || pid <= 0 || !out_sentinel || cap < 32u) return -EINVAL;
    if (snprintf(out_sentinel, cap, "%s.loading.%d", pc_path, pid) >= (int)cap)
        return -ENAMETOOLONG;
    int fd = open(out_sentinel, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -errno;
    close(fd);
    return 0;
}

void gm_pipecache_loading_end(const char *sentinel_path) {
    if (sentinel_path && sentinel_path[0]) (void)unlink(sentinel_path);
}

static bool gm_default_pid_alive(int pid) {
    if (pid <= 0) return false;
    if (kill((pid_t)pid, 0) == 0) return true;
    return errno != ESRCH;
}

bool gm_pipecache_reap_crashed_loading(const char *pc_path, int self_pid,
                                       bool (*pid_alive_fn)(int)) {
    if (!pc_path || pc_path[0] != '/') return false;
    const char *slash = strrchr(pc_path, '/');
    if (!slash) return false;
    char dir[GM_XLATE_PATH_MAX];
    size_t dlen = (size_t)(slash - pc_path);
    if (dlen == 0u || dlen >= sizeof(dir)) return false;
    memcpy(dir, pc_path, dlen);
    dir[dlen] = '\0';

    char prefix[256];
    if (snprintf(prefix, sizeof(prefix), "%s.loading.", slash + 1) >= (int)sizeof(prefix))
        return false;
    size_t plen = strlen(prefix);
    bool (*alive_fn)(int) = pid_alive_fn ? pid_alive_fn : gm_default_pid_alive;

    DIR *dp = opendir(dir);
    if (!dp) return false;
    bool dead_crash_found = false;
    bool live_loader_present = false;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strncmp(de->d_name, prefix, plen) != 0) continue;
        int other_pid = atoi(de->d_name + plen);
        if (other_pid <= 0 || other_pid == self_pid) continue;
        char sp[GM_XLATE_PATH_MAX];
        if (snprintf(sp, sizeof(sp), "%s/%s", dir, de->d_name) >= (int)sizeof(sp)) continue;
        if (alive_fn(other_pid)) {
            live_loader_present = true;
        } else {
            (void)unlink(sp);
            dead_crash_found = true;
        }
    }
    closedir(dp);

    /* Never unlink shared pipecache while a live concurrent process is loading it! */
    if (dead_crash_found && !live_loader_present) {
        (void)unlink(pc_path);
        return true;
    }
    return false;
}

uint64_t gm_pipecache_save_debounce_ns(size_t blob_bytes) {
    if (blob_bytes < (8u << 20))  return UINT64_C(5000000000);   /* 5 s */
    if (blob_bytes <= (32u << 20)) return UINT64_C(30000000000); /* 30 s */
    return UINT64_C(60000000000);                                /* 60 s */
}

int gm_msl_cache_device_tag(uint32_t vendor_id, uint32_t device_id, uint32_t revision_id,
                            const char *os_ver, char *out, size_t cap) {
    if (!out || cap < 32u) return -EINVAL;
    const char *ov = (os_ver && os_ver[0]) ? os_ver : "unknown";
    int n = snprintf(out, cap, "v%04x-d%04x-r%02x-%s",
                     vendor_id & 0xffffu, device_id & 0xffffu, revision_id & 0xffu, ov);
    return (n > 0 && (size_t)n < cap) ? 0 : -ENAMETOOLONG;
}

bool gm_spv_fallback_module(uint32_t exec_model, uint32_t **out_words, size_t *out_word_count) {
    if (!out_words || !out_word_count) return false;
    *out_words = NULL;
    *out_word_count = 0u;

    /* Minimal valid SPIR-V 1.0 ("main" = 0x6e69616du, 0x00000000u), zero inputs/descriptors. */
    static const uint32_t kFallbackVs[] = {
        0x07230203u, 0x00010000u, 0x00000000u, 14u, 0u,
        (2u << 16) | 17u, 1u,                                   /* OpCapability Shader */
        (3u << 16) | 14u, 0u, 1u,                               /* OpMemoryModel Logical GLSL450 */
        (6u << 16) | 15u, 0u, 4u, 0x6e69616du, 0u, 9u,          /* OpEntryPoint Vertex %4 "main" %9 */
        (4u << 16) | 71u, 9u, 11u, 0u,                          /* OpDecorate %9 BuiltIn Position */
        (2u << 16) | 19u, 2u,                                   /* %2 = OpTypeVoid */
        (3u << 16) | 33u, 3u, 2u,                               /* %3 = OpTypeFunction %2 */
        (3u << 16) | 22u, 6u, 32u,                              /* %6 = OpTypeFloat 32 */
        (4u << 16) | 23u, 7u, 6u, 4u,                           /* %7 = OpTypeVector %6 4 */
        (4u << 16) | 32u, 8u, 3u, 7u,                           /* %8 = OpTypePointer Output %7 */
        (4u << 16) | 59u, 8u, 9u, 3u,                           /* %9 = OpVariable %8 Output */
        (4u << 16) | 43u, 6u, 10u, 0x00000000u,                 /* %10 = OpConstant %6 0.0 */
        (4u << 16) | 43u, 6u, 11u, 0x3f800000u,                 /* %11 = OpConstant %6 1.0 */
        (7u << 16) | 44u, 7u, 12u, 10u, 10u, 10u, 11u,          /* %12 = OpConstantComposite %7 (0,0,0,1) */
        (5u << 16) | 54u, 2u, 4u, 0u, 3u,                       /* %4 = OpFunction %2 None %3 */
        (2u << 16) | 248u, 5u,                                  /* %5 = OpLabel */
        (3u << 16) | 62u, 9u, 12u,                              /* OpStore %9 %12 */
        (1u << 16) | 253u,                                      /* OpReturn */
        (1u << 16) | 56u,                                       /* OpFunctionEnd */
    };
    static const uint32_t kFallbackFs[] = {
        0x07230203u, 0x00010000u, 0x00000000u, 6u, 0u,
        (2u << 16) | 17u, 1u,                                   /* OpCapability Shader */
        (3u << 16) | 14u, 0u, 1u,                               /* OpMemoryModel Logical GLSL450 */
        (5u << 16) | 15u, 4u, 4u, 0x6e69616du, 0u,              /* OpEntryPoint Fragment %4 "main" */
        (3u << 16) | 16u, 4u, 7u,                               /* OpExecutionMode %4 OriginUpperLeft */
        (2u << 16) | 19u, 2u,                                   /* %2 = OpTypeVoid */
        (3u << 16) | 33u, 3u, 2u,                               /* %3 = OpTypeFunction %2 */
        (5u << 16) | 54u, 2u, 4u, 0u, 3u,                       /* %4 = OpFunction %2 None %3 */
        (2u << 16) | 248u, 5u,                                  /* %5 = OpLabel */
        (1u << 16) | 253u,                                      /* OpReturn */
        (1u << 16) | 56u,                                       /* OpFunctionEnd */
    };
    static const uint32_t kFallbackCs[] = {
        0x07230203u, 0x00010000u, 0x00000000u, 6u, 0u,
        (2u << 16) | 17u, 1u,                                   /* OpCapability Shader */
        (3u << 16) | 14u, 0u, 1u,                               /* OpMemoryModel Logical GLSL450 */
        (5u << 16) | 15u, 5u, 4u, 0x6e69616du, 0u,              /* OpEntryPoint GLCompute %4 "main" */
        (6u << 16) | 16u, 4u, 17u, 1u, 1u, 1u,                  /* OpExecutionMode %4 LocalSize 1 1 1 */
        (2u << 16) | 19u, 2u,                                   /* %2 = OpTypeVoid */
        (3u << 16) | 33u, 3u, 2u,                               /* %3 = OpTypeFunction %2 */
        (5u << 16) | 54u, 2u, 4u, 0u, 3u,                       /* %4 = OpFunction %2 None %3 */
        (2u << 16) | 248u, 5u,                                  /* %5 = OpLabel */
        (1u << 16) | 253u,                                      /* OpReturn */
        (1u << 16) | 56u,                                       /* OpFunctionEnd */
    };

    const uint32_t *src = NULL;
    size_t count = 0u;
    if (exec_model == GM_SPV_MODEL_VERTEX) {
        src = kFallbackVs;
        count = sizeof(kFallbackVs) / sizeof(kFallbackVs[0]);
    } else if (exec_model == GM_SPV_MODEL_FRAGMENT) {
        src = kFallbackFs;
        count = sizeof(kFallbackFs) / sizeof(kFallbackFs[0]);
    } else if (exec_model == GM_SPV_MODEL_GLCOMPUTE) {
        src = kFallbackCs;
        count = sizeof(kFallbackCs) / sizeof(kFallbackCs[0]);
    } else {
        return false;
    }

    uint32_t *copy = (uint32_t *)malloc(count * sizeof(uint32_t));
    if (!copy) return false;
    memcpy(copy, src, count * sizeof(uint32_t));
    *out_words = copy;
    *out_word_count = count;
    return true;
}
