/*
 * Shared pure-C MetalFX & Frame Generation configuration parser and resolver.
 *
 * Reads ~/Library/Application Support/Garnet/{fx-config.json,app-profiles.json}
 * with sandbox preflight (rdna4_sb_can_read) and O_NOFOLLOW regular-file checks.
 * Precedence: WindowServer skip > env vars > per-app override > global default > auto.
 */
#ifndef GARNET_FX_CONFIG_PURE_H
#define GARNET_FX_CONFIG_PURE_H

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __APPLE__
extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
#endif

enum {
    GARNET_FX_CONFIG_MAX_BYTES   = 64u * 1024u,
    GARNET_FX_PROFILES_MAX_BYTES = 4u * 1024u * 1024u,
    GARNET_FX_PLUGIN_ID_MAX      = 128u,
    GARNET_FX_JSON_MAX_DEPTH     = 24u,
};

typedef enum garnet_fx_upscaler_backend {
    GARNET_FX_UPSCALER_AUTO  = 0,
    GARNET_FX_UPSCALER_FSR3  = 1,
    GARNET_FX_UPSCALER_APPLE = 2,
    GARNET_FX_UPSCALER_OFF   = 3,
} garnet_fx_upscaler_backend_t;

typedef enum garnet_fx_framegen_backend {
    GARNET_FX_FRAMEGEN_AUTO   = 0,
    GARNET_FX_FRAMEGEN_FSR3   = 1,
    GARNET_FX_FRAMEGEN_MLFG   = 2,
    GARNET_FX_FRAMEGEN_PLUGIN = 3,
    GARNET_FX_FRAMEGEN_OFF    = 4,
} garnet_fx_framegen_backend_t;

typedef enum garnet_fx_config_source {
    GARNET_FX_SRC_DEFAULT       = 0,
    GARNET_FX_SRC_GLOBAL_JSON   = 1,
    GARNET_FX_SRC_APP_OVERRIDE  = 2,
    GARNET_FX_SRC_ENV           = 3,
    GARNET_FX_SRC_WINDOWSERVER  = 4,
} garnet_fx_config_source_t;

typedef struct garnet_fx_env_inputs {
    const char *metalfx_backend;   /* GARNET_METALFX_BACKEND */
    const char *metalfx_upscaler;  /* GARNET_METALFX_UPSCALER */
    const char *metalfx_framegen;  /* GARNET_METALFX_FRAMEGEN */
    const char *plugin_id;         /* GARNET_FX_PLUGIN_ID */
    const char *mlfg_enable;       /* GARNET_MLFG_ENABLE */
} garnet_fx_env_inputs_t;

typedef struct garnet_fx_resolved_config {
    garnet_fx_upscaler_backend_t upscaler;
    garnet_fx_framegen_backend_t framegen;
    garnet_fx_config_source_t upscaler_source;
    garnet_fx_config_source_t framegen_source;
    bool legacy_fsr4_requested;
    bool matched_app_override;
    bool disk_skipped_sandbox;
    bool disk_skipped_ws;
    char plugin_id[GARNET_FX_PLUGIN_ID_MAX];
} garnet_fx_resolved_config_t;

typedef bool (*garnet_fx_sb_check_fn)(void *ctx, const char *path);

/* Silent Seatbelt probe (SANDBOX_CHECK_NO_REPORT = 1) to avoid sandbox log spam. */
static inline bool rdna4_sb_can_read(const char *path) {
    if (!path || !path[0]) return false;
#ifdef __APPLE__
    return sandbox_check(getpid(), "file-read-data", 1 /* SANDBOX_CHECK_NO_REPORT */, path) == 0;
#else
    return true;
#endif
}

static inline bool rdna4_sb_can_map_executable(const char *path) {
    if (!path || !path[0]) return false;
#ifdef __APPLE__
    return sandbox_check(getpid(), "file-map-executable", 1 /* SANDBOX_CHECK_NO_REPORT */, path) == 0;
#else
    return true;
#endif
}

static inline bool garnet_fx_cfg_streq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static inline bool garnet_fx_cfg_is_false(const char *s) {
    if (!s || !s[0]) return false;
    return garnet_fx_cfg_streq_ci(s, "0") ||
           garnet_fx_cfg_streq_ci(s, "off") ||
           garnet_fx_cfg_streq_ci(s, "false") ||
           garnet_fx_cfg_streq_ci(s, "no") ||
           garnet_fx_cfg_streq_ci(s, "none");
}

static inline bool garnet_fx_cfg_is_true(const char *s) {
    if (!s || !s[0]) return false;
    return garnet_fx_cfg_streq_ci(s, "1") ||
           garnet_fx_cfg_streq_ci(s, "on") ||
           garnet_fx_cfg_streq_ci(s, "true") ||
           garnet_fx_cfg_streq_ci(s, "yes");
}

static inline bool garnet_fx_cfg_is_windowserver(const char *bundle_id, const char *exec_name) {
    if (bundle_id && garnet_fx_cfg_streq_ci(bundle_id, "com.apple.WindowServer"))
        return true;
    if (exec_name && exec_name[0]) {
        const char *base = strrchr(exec_name, '/');
        base = base ? (base + 1) : exec_name;
        if (garnet_fx_cfg_streq_ci(base, "WindowServer"))
            return true;
    }
    return false;
}

static inline bool garnet_fx_plugin_id_valid(const char *id) {
    if (!id || !id[0]) return false;
    size_t n = 0u;
    for (const unsigned char *p = (const unsigned char *)id; *p; ++p) {
        if (++n >= GARNET_FX_PLUGIN_ID_MAX) return false;
        if (!(isalnum(*p) || *p == '.' || *p == '_' || *p == '-')) return false;
    }
    if (id[0] == '.' || strstr(id, "..") != NULL) return false;
    return true;
}

static inline bool garnet_fx_parse_upscaler_str(const char *s, garnet_fx_upscaler_backend_t *out) {
    if (!s || !s[0] || !out) return false;
    if (garnet_fx_cfg_streq_ci(s, "auto")) { *out = GARNET_FX_UPSCALER_AUTO; return true; }
    if (garnet_fx_cfg_streq_ci(s, "fsr3") || garnet_fx_cfg_streq_ci(s, "fsr31") ||
        garnet_fx_cfg_streq_ci(s, "fsr")) { *out = GARNET_FX_UPSCALER_FSR3; return true; }
    if (garnet_fx_cfg_streq_ci(s, "apple")) { *out = GARNET_FX_UPSCALER_APPLE; return true; }
    if (garnet_fx_cfg_is_false(s)) { *out = GARNET_FX_UPSCALER_OFF; return true; }
    return false;
}

static inline bool garnet_fx_parse_framegen_str(const char *s, garnet_fx_framegen_backend_t *out) {
    if (!s || !s[0] || !out) return false;
    if (garnet_fx_cfg_streq_ci(s, "auto") || garnet_fx_cfg_is_true(s)) {
        *out = GARNET_FX_FRAMEGEN_AUTO;
        return true;
    }
    if (garnet_fx_cfg_streq_ci(s, "fsr3") || garnet_fx_cfg_streq_ci(s, "fsr31")) {
        *out = GARNET_FX_FRAMEGEN_FSR3;
        return true;
    }
    if (garnet_fx_cfg_streq_ci(s, "mlfg") || garnet_fx_cfg_streq_ci(s, "wmma")) {
        *out = GARNET_FX_FRAMEGEN_MLFG;
        return true;
    }
    if (garnet_fx_cfg_streq_ci(s, "plugin") || garnet_fx_cfg_streq_ci(s, "external")) {
        *out = GARNET_FX_FRAMEGEN_PLUGIN;
        return true;
    }
    if (garnet_fx_cfg_is_false(s)) {
        *out = GARNET_FX_FRAMEGEN_OFF;
        return true;
    }
    return false;
}

/* --- Minimal strict JSON scanner (no malloc, bounded depth) --- */

typedef struct {
    const char *p;
    const char *end;
    unsigned depth;
} garnet_fx_json_t;

static inline void garnet_fx_json_ws(garnet_fx_json_t *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n'))
        ++j->p;
}

static inline bool garnet_fx_json_read_string(garnet_fx_json_t *j, char *out, size_t cap) {
    garnet_fx_json_ws(j);
    if (j->p >= j->end || *j->p != '"') return false;
    ++j->p;
    size_t len = 0u;
    while (j->p < j->end) {
        char c = *j->p++;
        if (c == '"') {
            if (out && cap > 0u) out[len < cap ? len : cap - 1u] = '\0';
            return true;
        }
        if (c == '\\') {
            if (j->p >= j->end) return false;
            char esc = *j->p++;
            switch (esc) {
            case '"':  c = '"';  break;
            case '\\': c = '\\'; break;
            case '/':  c = '/';  break;
            case 'b':  c = '\b'; break;
            case 'f':  c = '\f'; break;
            case 'n':  c = '\n'; break;
            case 'r':  c = '\r'; break;
            case 't':  c = '\t'; break;
            case 'u':
                if ((size_t)(j->end - j->p) < 4u) return false;
                j->p += 4u;
                c = '?';
                break;
            default:
                return false;
            }
        } else if ((unsigned char)c < 0x20u) {
            return false;
        }
        if (out && cap > 1u && len + 1u < cap) {
            out[len++] = c;
        }
    }
    return false;
}

static inline bool garnet_fx_json_skip_value(garnet_fx_json_t *j);

static inline bool garnet_fx_json_skip_object(garnet_fx_json_t *j) {
    garnet_fx_json_ws(j);
    if (j->p >= j->end || *j->p != '{') return false;
    if (++j->depth > GARNET_FX_JSON_MAX_DEPTH) return false;
    ++j->p;
    garnet_fx_json_ws(j);
    if (j->p < j->end && *j->p == '}') {
        ++j->p;
        --j->depth;
        return true;
    }
    for (;;) {
        if (!garnet_fx_json_read_string(j, NULL, 0u)) return false;
        garnet_fx_json_ws(j);
        if (j->p >= j->end || *j->p != ':') return false;
        ++j->p;
        if (!garnet_fx_json_skip_value(j)) return false;
        garnet_fx_json_ws(j);
        if (j->p >= j->end) return false;
        if (*j->p == '}') { ++j->p; --j->depth; return true; }
        if (*j->p != ',') return false;
        ++j->p;
    }
}

static inline bool garnet_fx_json_skip_array(garnet_fx_json_t *j) {
    garnet_fx_json_ws(j);
    if (j->p >= j->end || *j->p != '[') return false;
    if (++j->depth > GARNET_FX_JSON_MAX_DEPTH) return false;
    ++j->p;
    garnet_fx_json_ws(j);
    if (j->p < j->end && *j->p == ']') {
        ++j->p;
        --j->depth;
        return true;
    }
    for (;;) {
        if (!garnet_fx_json_skip_value(j)) return false;
        garnet_fx_json_ws(j);
        if (j->p >= j->end) return false;
        if (*j->p == ']') { ++j->p; --j->depth; return true; }
        if (*j->p != ',') return false;
        ++j->p;
    }
}

static inline bool garnet_fx_json_skip_value(garnet_fx_json_t *j) {
    garnet_fx_json_ws(j);
    if (j->p >= j->end) return false;
    char c = *j->p;
    if (c == '"') return garnet_fx_json_read_string(j, NULL, 0u);
    if (c == '{') return garnet_fx_json_skip_object(j);
    if (c == '[') return garnet_fx_json_skip_array(j);
    if ((size_t)(j->end - j->p) >= 4u && memcmp(j->p, "true", 4u) == 0) { j->p += 4u; return true; }
    if ((size_t)(j->end - j->p) >= 5u && memcmp(j->p, "false", 5u) == 0) { j->p += 5u; return true; }
    if ((size_t)(j->end - j->p) >= 4u && memcmp(j->p, "null", 4u) == 0) { j->p += 4u; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) {
        if (*j->p == '-') ++j->p;
        if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return false;
        while (j->p < j->end && isdigit((unsigned char)*j->p)) ++j->p;
        if (j->p < j->end && *j->p == '.') {
            ++j->p;
            if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return false;
            while (j->p < j->end && isdigit((unsigned char)*j->p)) ++j->p;
        }
        if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
            ++j->p;
            if (j->p < j->end && (*j->p == '+' || *j->p == '-')) ++j->p;
            if (j->p >= j->end || !isdigit((unsigned char)*j->p)) return false;
            while (j->p < j->end && isdigit((unsigned char)*j->p)) ++j->p;
        }
        return true;
    }
    return false;
}

typedef struct {
    bool has_upscaler;
    bool has_framegen;
    bool has_plugin_id;
    garnet_fx_upscaler_backend_t upscaler;
    garnet_fx_framegen_backend_t framegen;
    char plugin_id[GARNET_FX_PLUGIN_ID_MAX];
} garnet_fx_json_override_t;

static inline bool garnet_fx_json_parse_override_obj(garnet_fx_json_t *j, garnet_fx_json_override_t *ov) {
    memset(ov, 0, sizeof(*ov));
    garnet_fx_json_ws(j);
    if (j->p >= j->end || *j->p != '{') return false;
    if (++j->depth > GARNET_FX_JSON_MAX_DEPTH) return false;
    ++j->p;
    garnet_fx_json_ws(j);
    if (j->p < j->end && *j->p == '}') {
        ++j->p;
        --j->depth;
        return true;
    }
    char key[64];
    char val[256];
    for (;;) {
        if (!garnet_fx_json_read_string(j, key, sizeof(key))) return false;
        garnet_fx_json_ws(j);
        if (j->p >= j->end || *j->p != ':') return false;
        ++j->p;
        garnet_fx_json_ws(j);
        if (j->p < j->end && *j->p == '"') {
            if (!garnet_fx_json_read_string(j, val, sizeof(val))) return false;
            if (strcmp(key, "upscaler") == 0 || strcmp(key, "fxUpscaler") == 0) {
                garnet_fx_upscaler_backend_t u;
                if (garnet_fx_parse_upscaler_str(val, &u)) {
                    ov->has_upscaler = true;
                    ov->upscaler = u;
                }
            } else if (strcmp(key, "framegen") == 0 || strcmp(key, "fxFramegen") == 0) {
                garnet_fx_framegen_backend_t f;
                if (garnet_fx_parse_framegen_str(val, &f)) {
                    ov->has_framegen = true;
                    ov->framegen = f;
                }
            } else if (strcmp(key, "pluginId") == 0 || strcmp(key, "fxPluginId") == 0) {
                if (val[0] == '\0') {
                    ov->has_plugin_id = true;
                    ov->plugin_id[0] = '\0';
                } else if (garnet_fx_plugin_id_valid(val)) {
                    ov->has_plugin_id = true;
                    snprintf(ov->plugin_id, sizeof(ov->plugin_id), "%s", val);
                }
            }
        } else {
            if (!garnet_fx_json_skip_value(j)) return false;
        }
        garnet_fx_json_ws(j);
        if (j->p >= j->end) return false;
        if (*j->p == '}') { ++j->p; --j->depth; return true; }
        if (*j->p != ',') return false;
        ++j->p;
    }
}

static inline bool garnet_fx_app_key_matches(const char *key, const char *bundle_id, const char *exec_name) {
    if (!key || !key[0]) return false;
    if (bundle_id && bundle_id[0] && garnet_fx_cfg_streq_ci(key, bundle_id))
        return true;
    if (exec_name && exec_name[0]) {
        const char *base = strrchr(exec_name, '/');
        base = base ? (base + 1) : exec_name;
        if (garnet_fx_cfg_streq_ci(key, base) || garnet_fx_cfg_streq_ci(key, exec_name))
            return true;
    }
    return false;
}

static inline bool garnet_fx_parse_fx_config_json(
    const char *json, size_t len,
    const char *bundle_id, const char *exec_name,
    garnet_fx_json_override_t *global_out,
    garnet_fx_json_override_t *app_out,
    bool *app_matched_out
) {
    memset(global_out, 0, sizeof(*global_out));
    memset(app_out, 0, sizeof(*app_out));
    *app_matched_out = false;
    if (!json || len == 0u) return false;

    garnet_fx_json_t j = { json, json + len, 0u };
    garnet_fx_json_ws(&j);
    if (j.p >= j.end || *j.p != '{') return false;
    ++j.p;
    garnet_fx_json_ws(&j);
    if (j.p < j.end && *j.p == '}') return true;

    char key[64];
    char val[256];
    for (;;) {
        if (!garnet_fx_json_read_string(&j, key, sizeof(key))) return false;
        garnet_fx_json_ws(&j);
        if (j.p >= j.end || *j.p != ':') return false;
        ++j.p;
        garnet_fx_json_ws(&j);

        if (strcmp(key, "appOverrides") == 0 && j.p < j.end && *j.p == '{') {
            ++j.p;
            garnet_fx_json_ws(&j);
            if (j.p < j.end && *j.p == '}') {
                ++j.p;
            } else {
                char app_key[256];
                for (;;) {
                    if (!garnet_fx_json_read_string(&j, app_key, sizeof(app_key))) return false;
                    garnet_fx_json_ws(&j);
                    if (j.p >= j.end || *j.p != ':') return false;
                    ++j.p;
                    if (garnet_fx_app_key_matches(app_key, bundle_id, exec_name)) {
                        garnet_fx_json_override_t ov;
                        if (!garnet_fx_json_parse_override_obj(&j, &ov)) return false;
                        *app_out = ov;
                        *app_matched_out = true;
                    } else {
                        if (!garnet_fx_json_skip_value(&j)) return false;
                    }
                    garnet_fx_json_ws(&j);
                    if (j.p >= j.end) return false;
                    if (*j.p == '}') { ++j.p; break; }
                    if (*j.p != ',') return false;
                    ++j.p;
                }
            }
        } else if (j.p < j.end && *j.p == '"') {
            if (!garnet_fx_json_read_string(&j, val, sizeof(val))) return false;
            if (strcmp(key, "upscaler") == 0) {
                garnet_fx_upscaler_backend_t u;
                if (garnet_fx_parse_upscaler_str(val, &u)) {
                    global_out->has_upscaler = true;
                    global_out->upscaler = u;
                }
            } else if (strcmp(key, "framegen") == 0) {
                garnet_fx_framegen_backend_t f;
                if (garnet_fx_parse_framegen_str(val, &f)) {
                    global_out->has_framegen = true;
                    global_out->framegen = f;
                }
            } else if (strcmp(key, "pluginId") == 0) {
                if (val[0] == '\0') {
                    global_out->has_plugin_id = true;
                    global_out->plugin_id[0] = '\0';
                } else if (garnet_fx_plugin_id_valid(val)) {
                    global_out->has_plugin_id = true;
                    snprintf(global_out->plugin_id, sizeof(global_out->plugin_id), "%s", val);
                }
            }
        } else {
            if (!garnet_fx_json_skip_value(&j)) return false;
        }

        garnet_fx_json_ws(&j);
        if (j.p >= j.end) return false;
        if (*j.p == '}') return true;
        if (*j.p != ',') return false;
        ++j.p;
    }
}

/* Optional per-app FX override lookup inside app-profiles.json ("profiles": [...]). */
static inline bool garnet_fx_parse_app_profiles_json(
    const char *json, size_t len,
    const char *bundle_id, const char *exec_name,
    garnet_fx_json_override_t *app_out
) {
    memset(app_out, 0, sizeof(*app_out));
    if (!json || len == 0u || ((!bundle_id || !bundle_id[0]) && (!exec_name || !exec_name[0])))
        return false;

    garnet_fx_json_t j = { json, json + len, 0u };
    garnet_fx_json_ws(&j);
    if (j.p >= j.end || *j.p != '{') return false;
    ++j.p;
    garnet_fx_json_ws(&j);
    if (j.p < j.end && *j.p == '}') return false;

    char key[64];
    for (;;) {
        if (!garnet_fx_json_read_string(&j, key, sizeof(key))) return false;
        garnet_fx_json_ws(&j);
        if (j.p >= j.end || *j.p != ':') return false;
        ++j.p;
        garnet_fx_json_ws(&j);

        if (strcmp(key, "profiles") == 0 && j.p < j.end && *j.p == '[') {
            ++j.p;
            garnet_fx_json_ws(&j);
            if (j.p < j.end && *j.p == ']') {
                ++j.p;
            } else {
                for (;;) {
                    garnet_fx_json_ws(&j);
                    if (j.p < j.end && *j.p == '{') {
                        ++j.p;
                        garnet_fx_json_ws(&j);
                        char pkey[64], pval[256];
                        bool matched = false;
                        garnet_fx_json_override_t cur;
                        memset(&cur, 0, sizeof(cur));
                        if (j.p < j.end && *j.p == '}') {
                            ++j.p;
                        } else {
                            for (;;) {
                                if (!garnet_fx_json_read_string(&j, pkey, sizeof(pkey))) return false;
                                garnet_fx_json_ws(&j);
                                if (j.p >= j.end || *j.p != ':') return false;
                                ++j.p;
                                garnet_fx_json_ws(&j);
                                if (j.p < j.end && *j.p == '"') {
                                    if (!garnet_fx_json_read_string(&j, pval, sizeof(pval))) return false;
                                    if (strcmp(pkey, "bundleIdentifier") == 0 ||
                                        strcmp(pkey, "executableName") == 0 ||
                                        strcmp(pkey, "id") == 0) {
                                        if (garnet_fx_app_key_matches(pval, bundle_id, exec_name))
                                            matched = true;
                                    } else if (strcmp(pkey, "fxUpscaler") == 0) {
                                        garnet_fx_upscaler_backend_t u;
                                        if (garnet_fx_parse_upscaler_str(pval, &u)) {
                                            cur.has_upscaler = true;
                                            cur.upscaler = u;
                                        }
                                    } else if (strcmp(pkey, "fxFramegen") == 0) {
                                        garnet_fx_framegen_backend_t f;
                                        if (garnet_fx_parse_framegen_str(pval, &f)) {
                                            cur.has_framegen = true;
                                            cur.framegen = f;
                                        }
                                    } else if (strcmp(pkey, "fxPluginId") == 0 && garnet_fx_plugin_id_valid(pval)) {
                                        cur.has_plugin_id = true;
                                        snprintf(cur.plugin_id, sizeof(cur.plugin_id), "%s", pval);
                                    }
                                } else {
                                    if (!garnet_fx_json_skip_value(&j)) return false;
                                }
                                garnet_fx_json_ws(&j);
                                if (j.p >= j.end) return false;
                                if (*j.p == '}') { ++j.p; break; }
                                if (*j.p != ',') return false;
                                ++j.p;
                            }
                        }
                        if (matched && (cur.has_upscaler || cur.has_framegen || cur.has_plugin_id)) {
                            *app_out = cur;
                            return true;
                        }
                    } else {
                        if (!garnet_fx_json_skip_value(&j)) return false;
                    }
                    garnet_fx_json_ws(&j);
                    if (j.p >= j.end) return false;
                    if (*j.p == ']') { ++j.p; break; }
                    if (*j.p != ',') return false;
                    ++j.p;
                }
            }
        } else {
            if (!garnet_fx_json_skip_value(&j)) return false;
        }
        garnet_fx_json_ws(&j);
        if (j.p >= j.end) return false;
        if (*j.p == '}') return false;
        if (*j.p != ',') return false;
        ++j.p;
    }
}

/* Pure resolver over in-memory JSON buffers and environment variables (zero I/O). */
static inline garnet_fx_resolved_config_t garnet_fx_config_resolve_pure(
    bool is_ws,
    const char *bundle_id,
    const char *exec_name,
    const garnet_fx_env_inputs_t *env,
    const char *fx_config_json, size_t fx_config_len,
    const char *app_profiles_json, size_t app_profiles_len
) {
    garnet_fx_resolved_config_t out;
    memset(&out, 0, sizeof(out));
    out.upscaler = GARNET_FX_UPSCALER_AUTO;
    out.framegen = GARNET_FX_FRAMEGEN_AUTO;
    out.upscaler_source = GARNET_FX_SRC_DEFAULT;
    out.framegen_source = GARNET_FX_SRC_DEFAULT;

    if (is_ws || garnet_fx_cfg_is_windowserver(bundle_id, exec_name)) {
        out.upscaler = GARNET_FX_UPSCALER_OFF;
        out.framegen = GARNET_FX_FRAMEGEN_OFF;
        out.upscaler_source = GARNET_FX_SRC_WINDOWSERVER;
        out.framegen_source = GARNET_FX_SRC_WINDOWSERVER;
        out.disk_skipped_ws = true;
        return out;
    }

    /* 1. Global defaults and per-app overrides from fx-config.json. */
    garnet_fx_json_override_t global_ov, app_ov;
    bool app_matched = false;
    if (fx_config_json && fx_config_len > 0u &&
        garnet_fx_parse_fx_config_json(fx_config_json, fx_config_len, bundle_id, exec_name,
                                       &global_ov, &app_ov, &app_matched)) {
        if (global_ov.has_upscaler) {
            out.upscaler = global_ov.upscaler;
            out.upscaler_source = GARNET_FX_SRC_GLOBAL_JSON;
        }
        if (global_ov.has_framegen) {
            out.framegen = global_ov.framegen;
            out.framegen_source = GARNET_FX_SRC_GLOBAL_JSON;
        }
        if (global_ov.has_plugin_id) {
            snprintf(out.plugin_id, sizeof(out.plugin_id), "%s", global_ov.plugin_id);
        }
        if (app_matched) {
            out.matched_app_override = true;
            if (app_ov.has_upscaler) {
                out.upscaler = app_ov.upscaler;
                out.upscaler_source = GARNET_FX_SRC_APP_OVERRIDE;
            }
            if (app_ov.has_framegen) {
                out.framegen = app_ov.framegen;
                out.framegen_source = GARNET_FX_SRC_APP_OVERRIDE;
            }
            if (app_ov.has_plugin_id) {
                snprintf(out.plugin_id, sizeof(out.plugin_id), "%s", app_ov.plugin_id);
            }
        }
    }

    /* 2. Optional per-app fallback from app-profiles.json if fx-config.json had no app override. */
    if (!app_matched && app_profiles_json && app_profiles_len > 0u) {
        garnet_fx_json_override_t prof_ov;
        if (garnet_fx_parse_app_profiles_json(app_profiles_json, app_profiles_len,
                                              bundle_id, exec_name, &prof_ov)) {
            out.matched_app_override = true;
            if (prof_ov.has_upscaler) {
                out.upscaler = prof_ov.upscaler;
                out.upscaler_source = GARNET_FX_SRC_APP_OVERRIDE;
            }
            if (prof_ov.has_framegen) {
                out.framegen = prof_ov.framegen;
                out.framegen_source = GARNET_FX_SRC_APP_OVERRIDE;
            }
            if (prof_ov.has_plugin_id) {
                snprintf(out.plugin_id, sizeof(out.plugin_id), "%s", prof_ov.plugin_id);
            }
        }
    }

    /* 3. Environment variables always win over JSON files. */
    if (env) {
        if (env->metalfx_backend && env->metalfx_backend[0]) {
            const char *b = env->metalfx_backend;
            if (garnet_fx_cfg_is_false(b)) {
                out.upscaler = GARNET_FX_UPSCALER_OFF;
                out.framegen = GARNET_FX_FRAMEGEN_OFF;
                out.upscaler_source = GARNET_FX_SRC_ENV;
                out.framegen_source = GARNET_FX_SRC_ENV;
            } else if (garnet_fx_cfg_streq_ci(b, "apple")) {
                out.upscaler = GARNET_FX_UPSCALER_APPLE;
                out.framegen = GARNET_FX_FRAMEGEN_OFF;
                out.upscaler_source = GARNET_FX_SRC_ENV;
                out.framegen_source = GARNET_FX_SRC_ENV;
            } else if (garnet_fx_cfg_streq_ci(b, "fsr3")) {
                out.upscaler = GARNET_FX_UPSCALER_FSR3;
                out.framegen = GARNET_FX_FRAMEGEN_FSR3;
                out.upscaler_source = GARNET_FX_SRC_ENV;
                out.framegen_source = GARNET_FX_SRC_ENV;
            } else if (garnet_fx_cfg_streq_ci(b, "mlfg")) {
                out.upscaler = GARNET_FX_UPSCALER_AUTO;
                out.framegen = GARNET_FX_FRAMEGEN_MLFG;
                out.upscaler_source = GARNET_FX_SRC_ENV;
                out.framegen_source = GARNET_FX_SRC_ENV;
            } else if (garnet_fx_cfg_streq_ci(b, "plugin") || garnet_fx_cfg_streq_ci(b, "external")) {
                out.framegen = GARNET_FX_FRAMEGEN_PLUGIN;
                out.framegen_source = GARNET_FX_SRC_ENV;
            } else if (garnet_fx_cfg_streq_ci(b, "fsr4")) {
                out.upscaler = GARNET_FX_UPSCALER_AUTO;
                out.framegen = GARNET_FX_FRAMEGEN_AUTO;
                out.legacy_fsr4_requested = true;
                out.upscaler_source = GARNET_FX_SRC_ENV;
                out.framegen_source = GARNET_FX_SRC_ENV;
            } else if (garnet_fx_cfg_streq_ci(b, "auto")) {
                out.upscaler = GARNET_FX_UPSCALER_AUTO;
                out.framegen = GARNET_FX_FRAMEGEN_AUTO;
                out.upscaler_source = GARNET_FX_SRC_ENV;
                out.framegen_source = GARNET_FX_SRC_ENV;
            }
        }
        if (env->metalfx_upscaler && env->metalfx_upscaler[0]) {
            garnet_fx_upscaler_backend_t u;
            if (garnet_fx_parse_upscaler_str(env->metalfx_upscaler, &u)) {
                out.upscaler = u;
                out.upscaler_source = GARNET_FX_SRC_ENV;
            }
        }
        if (env->metalfx_framegen && env->metalfx_framegen[0]) {
            garnet_fx_framegen_backend_t f;
            if (garnet_fx_parse_framegen_str(env->metalfx_framegen, &f)) {
                out.framegen = f;
                out.framegen_source = GARNET_FX_SRC_ENV;
            }
        }
        if (env->plugin_id && env->plugin_id[0] && garnet_fx_plugin_id_valid(env->plugin_id)) {
            snprintf(out.plugin_id, sizeof(out.plugin_id), "%s", env->plugin_id);
            if (out.framegen == GARNET_FX_FRAMEGEN_AUTO) {
                out.framegen = GARNET_FX_FRAMEGEN_PLUGIN;
                out.framegen_source = GARNET_FX_SRC_ENV;
            }
        }
    }

    return out;
}

/* Safe O_NOFOLLOW regular-file reader used only during cold process init. */
static inline bool garnet_fx_read_regular_file_nofollow(
    const char *full_path, size_t max_bytes,
    garnet_fx_sb_check_fn sb_can_read, void *sb_ctx,
    bool *sandbox_denied_out,
    char **out_buf, size_t *out_len
) {
    *out_buf = NULL;
    *out_len = 0u;
    if (sandbox_denied_out) *sandbox_denied_out = false;
    if (!full_path || full_path[0] != '/') return false;

    const bool allowed = sb_can_read ? sb_can_read(sb_ctx, full_path) : rdna4_sb_can_read(full_path);
    if (!allowed) {
        if (sandbox_denied_out) *sandbox_denied_out = true;
        return false;
    }

    const char *slash = strrchr(full_path, '/');
    if (!slash || slash == full_path || !slash[1]) return false;

    size_t dir_len = (size_t)(slash - full_path);
    char dir_stack[1024];
    char *dir_path = dir_stack;
    if (dir_len >= sizeof(dir_stack)) {
        dir_path = (char *)malloc(dir_len + 1u);
        if (!dir_path) return false;
    }
    memcpy(dir_path, full_path, dir_len);
    dir_path[dir_len] = '\0';

    int dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_path != dir_stack) free(dir_path);
    if (dir_fd < 0) return false;

    int fd = openat(dir_fd, slash + 1, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dir_fd);
    if (fd < 0) return false;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > max_bytes) {
        close(fd);
        return false;
    }

    size_t expected = (size_t)st.st_size;
    char *buf = (char *)malloc(expected + 1u);
    if (!buf) {
        close(fd);
        return false;
    }

    size_t total = 0u;
    while (total < expected) {
        ssize_t r = read(fd, buf + total, expected - total);
        if (r > 0) {
            total += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            free(buf);
            close(fd);
            return false;
        }
    }
    close(fd);
    buf[total] = '\0';
    *out_buf = buf;
    *out_len = total;
    return true;
}

static inline garnet_fx_resolved_config_t garnet_fx_config_load_from_paths(
    bool is_ws,
    const char *bundle_id,
    const char *exec_name,
    const garnet_fx_env_inputs_t *env,
    const char *fx_config_path,
    const char *app_profiles_path,
    garnet_fx_sb_check_fn sb_can_read,
    void *sb_ctx
) {
    if (is_ws || garnet_fx_cfg_is_windowserver(bundle_id, exec_name)) {
        return garnet_fx_config_resolve_pure(true, bundle_id, exec_name, env, NULL, 0u, NULL, 0u);
    }

    char *fx_buf = NULL;
    size_t fx_len = 0u;
    bool sb_denied_fx = false;
    if (fx_config_path && fx_config_path[0]) {
        (void)garnet_fx_read_regular_file_nofollow(
            fx_config_path, GARNET_FX_CONFIG_MAX_BYTES, sb_can_read, sb_ctx,
            &sb_denied_fx, &fx_buf, &fx_len);
    }

    char *prof_buf = NULL;
    size_t prof_len = 0u;
    bool sb_denied_prof = false;
    if (!sb_denied_fx && app_profiles_path && app_profiles_path[0]) {
        (void)garnet_fx_read_regular_file_nofollow(
            app_profiles_path, GARNET_FX_PROFILES_MAX_BYTES, sb_can_read, sb_ctx,
            &sb_denied_prof, &prof_buf, &prof_len);
    }

    garnet_fx_resolved_config_t res = garnet_fx_config_resolve_pure(
        false, bundle_id, exec_name, env, fx_buf, fx_len, prof_buf, prof_len);
    res.disk_skipped_sandbox = sb_denied_fx || sb_denied_prof;
    free(fx_buf);
    free(prof_buf);
    return res;
}

static inline bool garnet_fx_default_user_path(const char *rel_suffix, char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || home[0] != '/' || !rel_suffix || !out || cap == 0u) return false;
    int n = snprintf(out, cap, "%s/Library/Application Support/Garnet/%s", home, rel_suffix);
    return n > 0 && (size_t)n < cap;
}

static inline garnet_fx_resolved_config_t garnet_fx_config_load_for_process(
    bool is_ws,
    const char *bundle_id,
    const char *exec_name
) {
    garnet_fx_env_inputs_t env = {
        .metalfx_backend  = getenv("GARNET_METALFX_BACKEND"),
        .metalfx_upscaler = getenv("GARNET_METALFX_UPSCALER"),
        .metalfx_framegen = getenv("GARNET_METALFX_FRAMEGEN"),
        .plugin_id        = getenv("GARNET_FX_PLUGIN_ID"),
        .mlfg_enable      = getenv("GARNET_MLFG_ENABLE"),
    };
    if (is_ws || garnet_fx_cfg_is_windowserver(bundle_id, exec_name)) {
        return garnet_fx_config_resolve_pure(true, bundle_id, exec_name, &env, NULL, 0u, NULL, 0u);
    }

    char fx_path[1024] = {0};
    char prof_path[1024] = {0};
    const char *fx_p = garnet_fx_default_user_path("fx-config.json", fx_path, sizeof(fx_path)) ? fx_path : NULL;
    const char *prof_p = garnet_fx_default_user_path("app-profiles.json", prof_path, sizeof(prof_path)) ? prof_path : NULL;
    return garnet_fx_config_load_from_paths(false, bundle_id, exec_name, &env, fx_p, prof_p, NULL, NULL);
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_FX_CONFIG_PURE_H */
