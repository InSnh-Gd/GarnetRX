#ifndef GARNET_DEMO_COMMON_H
#define GARNET_DEMO_COMMON_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static inline double gdemo_now_ms(void) {
    struct timespec ts;
#ifdef CLOCK_MONOTONIC
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    timespec_get(&ts, TIME_UTC);
#endif
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static inline uint64_t gdemo_xorshift64(uint64_t *state) {
    uint64_t x = *state ? *state : UINT64_C(0x9e3779b97f4a7c15);
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static inline float gdemo_rand01(uint64_t *state) {
    return (float)((gdemo_xorshift64(state) >> 40) & 0xffffffu) * (1.0f / 16777216.0f);
}

static inline float gdemo_clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint8_t gdemo_f32_to_u8(float v) {
    float c = gdemo_clampf(v, 0.0f, 1.0f);
    return (uint8_t)(c * 255.0f + 0.5f);
}

static inline bool gdemo_write_ppm(const char *path, uint32_t w, uint32_t h, const uint8_t *rgb) {
    if (!path || !rgb || w == 0 || h == 0) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fprintf(f, "P6\n%u %u\n255\n", w, h) > 0;
    const size_t nbytes = (size_t)w * (size_t)h * 3u;
    if (ok && fwrite(rgb, 1, nbytes, f) != nbytes) ok = false;
    if (fclose(f) != 0) ok = false;
    return ok;
}

static inline bool gdemo_ppm_next_token(FILE *f, char *buf, size_t cap) {
    int c;
    for (;;) {
        c = fgetc(f);
        if (c == EOF) return false;
        if (c == '#') {
            while ((c = fgetc(f)) != EOF && c != '\n') {}
            continue;
        }
        if (!isspace(c)) break;
    }
    size_t len = 0;
    while (c != EOF && !isspace(c)) {
        if (c == '#') {
            while ((c = fgetc(f)) != EOF && c != '\n') {}
            break;
        }
        if (len + 1 >= cap) return false;
        buf[len++] = (char)c;
        c = fgetc(f);
    }
    buf[len] = '\0';
    return len > 0;
}

// Loads binary P6 or ASCII P3 PPM into freshly malloc'd RGB8 buffer.
static inline uint8_t *gdemo_read_ppm(const char *path, uint32_t *out_w, uint32_t *out_h) {
    if (!path || !out_w || !out_h) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    char magic[16], tok[32];
    if (!gdemo_ppm_next_token(f, magic, sizeof(magic))) { fclose(f); return NULL; }
    bool is_p6 = strcmp(magic, "P6") == 0;
    bool is_p3 = strcmp(magic, "P3") == 0;
    if (!is_p6 && !is_p3) { fclose(f); return NULL; }

    unsigned long w = 0, h = 0, maxv = 0;
    if (!gdemo_ppm_next_token(f, tok, sizeof(tok))) { fclose(f); return NULL; }
    w = strtoul(tok, NULL, 10);
    if (!gdemo_ppm_next_token(f, tok, sizeof(tok))) { fclose(f); return NULL; }
    h = strtoul(tok, NULL, 10);
    if (!gdemo_ppm_next_token(f, tok, sizeof(tok))) { fclose(f); return NULL; }
    maxv = strtoul(tok, NULL, 10);

    // Reject malformed dimensions (>16K per side) or invalid maxval at file boundary.
    if (w == 0 || h == 0 || w > 16384ul || h > 16384ul || maxv == 0 || maxv > 65535ul) {
        fclose(f);
        return NULL;
    }
    size_t npix = (size_t)w * (size_t)h;
    if (npix > SIZE_MAX / 3u) { fclose(f); return NULL; }
    uint8_t *rgb = (uint8_t *)malloc(npix * 3u);
    if (!rgb) { fclose(f); return NULL; }

    bool ok = true;
    if (is_p6) {
        if (maxv > 255ul) {
            ok = false;
        } else if (fread(rgb, 1, npix * 3u, f) != npix * 3u) {
            ok = false;
        } else if (maxv != 255ul) {
            for (size_t i = 0; i < npix * 3u; ++i)
                rgb[i] = (uint8_t)((rgb[i] * 255u + maxv / 2u) / maxv);
        }
    } else {
        for (size_t i = 0; i < npix * 3u; ++i) {
            if (!gdemo_ppm_next_token(f, tok, sizeof(tok))) { ok = false; break; }
            unsigned long v = strtoul(tok, NULL, 10);
            if (v > maxv) v = maxv;
            rgb[i] = (uint8_t)((v * 255ul + maxv / 2ul) / maxv);
        }
    }
    fclose(f);
    if (!ok) {
        free(rgb);
        return NULL;
    }
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    return rgb;
}

typedef struct {
    double mse;
    double psnr_db;
} GDemoQuality;

static inline GDemoQuality gdemo_quality_f32(const float *ref, const float *got, size_t n) {
    GDemoQuality q = { 0.0, 99.0 };
    if (!ref || !got || n == 0) return q;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double d = (double)ref[i] - (double)got[i];
        sum += d * d;
    }
    q.mse = sum / (double)n;
    q.psnr_db = (q.mse <= 1e-12) ? 99.0 : (10.0 * log10(1.0 / q.mse));
    return q;
}

static inline GDemoQuality gdemo_quality_u8(const uint8_t *ref, const uint8_t *got, size_t n) {
    GDemoQuality q = { 0.0, 99.0 };
    if (!ref || !got || n == 0) return q;
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        double d = ((double)ref[i] - (double)got[i]) * (1.0 / 255.0);
        sum += d * d;
    }
    q.mse = sum / (double)n;
    q.psnr_db = (q.mse <= 1e-12) ? 99.0 : (10.0 * log10(1.0 / q.mse));
    return q;
}

typedef struct { float x, y, z; } GDemoVec3;
typedef struct { float m[16]; } GDemoMat4; // column-major

static inline GDemoVec3 gdemo_v3(float x, float y, float z) { GDemoVec3 v = { x, y, z }; return v; }
static inline GDemoVec3 gdemo_v3_add(GDemoVec3 a, GDemoVec3 b) { return gdemo_v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline GDemoVec3 gdemo_v3_sub(GDemoVec3 a, GDemoVec3 b) { return gdemo_v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline GDemoVec3 gdemo_v3_scale(GDemoVec3 a, float s) { return gdemo_v3(a.x * s, a.y * s, a.z * s); }
static inline float gdemo_v3_dot(GDemoVec3 a, GDemoVec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline GDemoVec3 gdemo_v3_cross(GDemoVec3 a, GDemoVec3 b) {
    return gdemo_v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline GDemoVec3 gdemo_v3_norm(GDemoVec3 a) {
    float l = sqrtf(gdemo_v3_dot(a, a));
    return (l > 1e-8f) ? gdemo_v3_scale(a, 1.0f / l) : gdemo_v3(0.0f, 1.0f, 0.0f);
}

static inline GDemoMat4 gdemo_mat4_mul(GDemoMat4 a, GDemoMat4 b) {
    GDemoMat4 r;
    memset(&r, 0, sizeof(r));
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row)
            for (int k = 0; k < 4; ++k)
                r.m[c * 4 + row] += a.m[k * 4 + row] * b.m[c * 4 + k];
    return r;
}

// Right-handed perspective mapping depth to [0, 1] (Vulkan & Metal NDC).
static inline GDemoMat4 gdemo_mat4_perspective(float fov_rad, float aspect, float zn, float zf) {
    GDemoMat4 r;
    memset(&r, 0, sizeof(r));
    float f = 1.0f / tanf(fov_rad * 0.5f);
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = zf / (zn - zf);
    r.m[11] = -1.0f;
    r.m[14] = (zf * zn) / (zn - zf);
    return r;
}

static inline GDemoMat4 gdemo_mat4_lookat(GDemoVec3 eye, GDemoVec3 target, GDemoVec3 up) {
    GDemoVec3 f = gdemo_v3_norm(gdemo_v3_sub(target, eye));
    GDemoVec3 s = gdemo_v3_norm(gdemo_v3_cross(f, up));
    GDemoVec3 u = gdemo_v3_cross(s, f);
    GDemoMat4 r;
    memset(&r, 0, sizeof(r));
    r.m[0] = s.x;  r.m[4] = s.y;  r.m[8]  = s.z;  r.m[12] = -gdemo_v3_dot(s, eye);
    r.m[1] = u.x;  r.m[5] = u.y;  r.m[9]  = u.z;  r.m[13] = -gdemo_v3_dot(u, eye);
    r.m[2] = -f.x; r.m[6] = -f.y; r.m[10] = -f.z; r.m[14] =  gdemo_v3_dot(f, eye);
    r.m[15] = 1.0f;
    return r;
}

static inline bool gdemo_arg_has(int argc, char **argv, const char *flag) {
    for (int i = 1; i < argc; ++i)
        if (strcmp(argv[i], flag) == 0) return true;
    return false;
}

static inline const char *gdemo_arg_str(int argc, char **argv, const char *flag, const char *def) {
    for (int i = 1; i + 1 < argc; ++i)
        if (strcmp(argv[i], flag) == 0) return argv[i + 1];
    return def;
}

static inline uint32_t gdemo_arg_u32(int argc, char **argv, const char *flag, uint32_t def) {
    const char *s = gdemo_arg_str(argc, argv, flag, NULL);
    return s ? (uint32_t)strtoul(s, NULL, 10) : def;
}

#define GDEMO_VK_MAX_CANDIDATES 16u
#define GDEMO_VK_PATH_MAX       512u

static inline void gdemo_vk_push_unique(
    char out[][GDEMO_VK_PATH_MAX], size_t max_out, size_t *count, const char *path) {
    if (!path || path[0] == '\0' || *count >= max_out) return;
    for (size_t i = 0u; i < *count; ++i) {
        if (strcmp(out[i], path) == 0) return;
    }
    int n = snprintf(out[*count], GDEMO_VK_PATH_MAX, "%s", path);
    if (n > 0 && (size_t)n < GDEMO_VK_PATH_MAX) (*count)++;
}

static inline bool gdemo_vk_parse_icd_json(const char *json_path, char *out, size_t cap) {
    FILE *fp = fopen(json_path, "rb");
    if (!fp) return false;
    char buf[4096];
    size_t nr = fread(buf, 1u, sizeof(buf) - 1u, fp);
    fclose(fp);
    buf[nr] = '\0';
    const char *key = strstr(buf, "\"library_path\"");
    if (!key) return false;
    const char *p = key + strlen("\"library_path\"");
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return false;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return false;
    p++;
    char raw[GDEMO_VK_PATH_MAX];
    size_t rlen = 0u;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1] != '\0') p++;
        if (rlen + 1u >= sizeof(raw)) return false;
        raw[rlen++] = *p++;
    }
    if (*p != '"' || rlen == 0u) return false;
    raw[rlen] = '\0';
    if (raw[0] == '/') {
        int n = snprintf(out, cap, "%s", raw);
        return n > 0 && (size_t)n < cap;
    }
    const char *rel = (raw[0] == '.' && raw[1] == '/') ? (raw + 2) : raw;
    const char *slash = strrchr(json_path, '/');
    int n = slash ? snprintf(out, cap, "%.*s/%s", (int)(slash - json_path), json_path, rel)
                  : snprintf(out, cap, "%s", rel);
    return n > 0 && (size_t)n < cap;
}

static inline size_t gdemo_vk_collect_loader_candidates(
    bool is_apple,
    const char *garnet_vk_loader_env,
    const char *vk_icd_filenames_env,
    char out[][GDEMO_VK_PATH_MAX],
    size_t max_out) {
    size_t count = 0u;
    if (!out || max_out == 0u) return 0u;

    gdemo_vk_push_unique(out, max_out, &count, garnet_vk_loader_env);

    if (vk_icd_filenames_env && vk_icd_filenames_env[0] != '\0') {
        const char *p = vk_icd_filenames_env;
        while (*p) {
            const char *sep = strchr(p, ':');
            size_t len = sep ? (size_t)(sep - p) : strlen(p);
            if (len > 0u && len < GDEMO_VK_PATH_MAX) {
                char entry[GDEMO_VK_PATH_MAX];
                memcpy(entry, p, len);
                entry[len] = '\0';
                char resolved[GDEMO_VK_PATH_MAX];
                if (gdemo_vk_parse_icd_json(entry, resolved, sizeof(resolved))) {
                    gdemo_vk_push_unique(out, max_out, &count, resolved);
                } else {
                    gdemo_vk_push_unique(out, max_out, &count, entry);
                }
            }
            if (!sep) break;
            p = sep + 1;
        }
    }

    if (is_apple) {
        gdemo_vk_push_unique(
            out, max_out, &count,
            "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib");
        gdemo_vk_push_unique(
            out, max_out, &count,
            "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib");
        gdemo_vk_push_unique(out, max_out, &count, "/Library/Vulkan/lib/libvulkan.1.dylib");
        gdemo_vk_push_unique(out, max_out, &count, "libvulkan.1.dylib");
        gdemo_vk_push_unique(out, max_out, &count, "/usr/local/lib/libvulkan.1.dylib");
    } else {
        gdemo_vk_push_unique(out, max_out, &count, "libvulkan.so.1");
        gdemo_vk_push_unique(out, max_out, &count, "libvulkan.so");
    }
    return count;
}

#endif
