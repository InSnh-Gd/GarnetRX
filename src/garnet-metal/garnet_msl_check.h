/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet_msl_check.h - limits the shader compiler service does not enforce itself.
 */
#ifndef GARNET_MSL_CHECK_H
#define GARNET_MSL_CHECK_H

#include <ctype.h>
#include <stdbool.h>
#include <string.h>

/* Metal limit: raster_order_group(N) supports 8 groups (0..7).
 * Apple's AIR frontend accepts >= 8 at source compile time, so reject out-of-range
 * group indices up front while skipping comments and string literals. */
static inline bool gm_msl_has_invalid_rog_index(const char *s) {
    if (!s) return false;
    static const char kTok[] = "raster_order_group";
    const size_t kTokLen = sizeof(kTok) - 1u;
    for (const char *p = s; *p; ) {
        if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n') ++p;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) ++p;
            if (*p) p += 2;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (*p && *p != q) {
                if (*p == '\\' && p[1]) p += 2;
                else ++p;
            }
            if (*p) ++p;
            continue;
        }
        if (*p == 'r' && strncmp(p, kTok, kTokLen) == 0) {
            const bool leftOk = (p == s) || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
            const char *q = p + kTokLen;
            const bool rightOk = !(isalnum((unsigned char)*q) || *q == '_');
            if (leftOk && rightOk) {
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
                if (*q == '(') {
                    ++q;
                    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
                    if (isdigit((unsigned char)*q)) {
                        unsigned long val = 0ul;
                        while (isdigit((unsigned char)*q)) {
                            if (val < 1000ul) val = val * 10ul + (unsigned long)(*q - '0');
                            ++q;
                        }
                        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
                        if (*q == ')' && val >= 8ul) return true;
                    }
                }
            }
            p += kTokLen;
            continue;
        }
        ++p;
    }
    return false;
}

#endif
